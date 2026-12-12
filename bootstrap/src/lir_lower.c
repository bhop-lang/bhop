#include "lir_lower_internal.h"
#include "cgen.h"
#include "cname.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

void lower_fail(LowerCx *cx, const char *msg)
{
    if (!cx->failed) {
        fprintf(stderr, "bhopc: native backend (M4) does not yet support: %s (in %s)\n",
                msg, cx->lf && cx->lf->name ? cx->lf->name : "<top>");
        cx->failed = true;
    }
}

static bool is_shared_wide(Compiler *c, TypeId t)
{
    TypeKind ek = type_kind(c, type_underlying(c, type_elem(c, t)));
    return ek == TY_DYN || ek == TY_FN;
}

uint32_t u32map_lookup(const U32Map *m, uint32_t key)
{
    uint32_t val = 0;
    return u32map_get(m, key, &val) ? val : 0;
}

LirType scalar_lir_type(Compiler *c, TypeId t)
{
    t = type_underlying(c, t);
    switch (type_kind(c, t)) {
    case TY_VOID: case TY_NEVER: return LT_VOID;
    case TY_BOOL: case TY_I8: case TY_U8: return LT_I8;
    case TY_I16: case TY_U16: case TY_F16: case TY_BF16: return LT_I16;
    case TY_I32: case TY_U32: case TY_CHAR: return LT_I32;
    case TY_I64: case TY_U64: case TY_ISIZE: case TY_USIZE: return LT_I64;
    case TY_F32: return LT_F32;
    case TY_F64: return LT_F64;
    case TY_PTR: case TY_BORROW: case TY_CSTR: case TY_BUF: case TY_EXTFN: return LT_PTR;
    case TY_SHARED:
        return is_shared_wide(c, t) ? LT_VOID : LT_PTR;
    case TY_OPTIONAL:
        return (type_opt_niche(c, t) && scalar_lir_type(c, type_elem(c, t)) != LT_VOID) ? LT_PTR : LT_VOID;
    case TY_ENUM: {
        DeclId did = type_get(c, t)->a;
        Decl *d = decl_get(c, did);
        if (d->base)
            return scalar_lir_type(c, d->base);
        for (uint32_t vi = 0; vi < d->count; vi++) {
            if (decl_variant(c, did, vi)->field_count > 0)
                return LT_VOID;
        }
        TypeId tag_ty = 0;
        if (type_enum_layout(c, t, &tag_ty, NULL))
            return scalar_lir_type(c, tag_ty);
        return LT_VOID;
    }
    default:
        return LT_VOID;
    }
}

bool is_signed_type(Compiler *c, TypeId t)
{
    t = type_underlying(c, t);
    switch (type_kind(c, t)) {
    case TY_I8: case TY_I16: case TY_I32: case TY_I64: case TY_I128: case TY_ISIZE:
        return true;
    default:
        return false;
    }
}

static bool is_float_lir(LirType lt) { return lt == LT_F32 || lt == LT_F64; }

uint32_t lir_type_bits(LirType ty)
{
    switch (ty) {
    case LT_I8: return 8;
    case LT_I16: return 16;
    case LT_I32: case LT_F32: return 32;
    case LT_I64: case LT_F64: case LT_PTR: return 64;
    default: return 0;
    }
}

LirVReg new_vreg(LowerCx *cx) { return ++cx->lf->nvregs; }

LirBlockId new_block(LowerCx *cx)
{
    LirBlock bb = { 0 };
    LirBlockId id = cx->lf->blocks.len;
    vec_push(&cx->c->arena, &cx->lf->blocks, bb);
    return id;
}

void emit_inst(LowerCx *cx, LirInst inst)
{
    inst.file_id = cx->cur_file_id;
    inst.line = cx->cur_line;
    inst.col = cx->cur_col;
    vec_push(&cx->c->arena, &cx->lf->blocks.items[cx->cur_bb].insts, inst);
}

static void set_debug_span(LowerCx *cx, Span sp)
{
    if (sp.file < cx->c->files.len && sp.end > sp.start) {
        uint32_t fid = u32map_lookup(&cx->dbg_file_map, sp.file + 1u);
        if (!fid) {
            const char *path = cx->c->files.items[sp.file]->path;
            vec_push(&cx->c->arena, &cx->lp->debug_files, path ? path : "<unknown>");
            fid = cx->lp->debug_files.len;
            u32map_put(&cx->c->arena, &cx->dbg_file_map, sp.file + 1u, fid);
        }
        uint32_t line = 0, col = 0;
        source_line_col(cx->c, sp.file, sp.start, &line, &col);
        cx->cur_file_id = fid;
        cx->cur_line = line;
        cx->cur_col = col;
    }
}

static uint64_t rodata_fnv1a(const uint8_t *p, size_t len, bool nul_term)
{
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    if (nul_term) { h ^= 0u; h *= 1099511628211ULL; }
    return h;
}

uint64_t add_rodata(LowerCx *cx, const void *bytes, size_t len, bool nul_term)
{
    const uint8_t *p = (const uint8_t *)bytes;
    size_t total = len + (nul_term ? 1u : 0u);
    if (total <= 4096) {
        if (cx->ro_ht_cap == 0) {
            cx->ro_ht_cap = 256;
            cx->ro_ht_off = arena_alloc(&cx->c->arena, cx->ro_ht_cap * sizeof *cx->ro_ht_off);
            cx->ro_ht_len = arena_alloc(&cx->c->arena, cx->ro_ht_cap * sizeof *cx->ro_ht_len);
            memset(cx->ro_ht_off, 0, cx->ro_ht_cap * sizeof *cx->ro_ht_off);
        } else if ((cx->ro_ht_cnt + 1u) * 2u >= cx->ro_ht_cap) {
            uint32_t ncap = cx->ro_ht_cap * 2u;
            uint32_t *noff = arena_alloc(&cx->c->arena, ncap * sizeof *noff);
            uint32_t *nlen = arena_alloc(&cx->c->arena, ncap * sizeof *nlen);
            memset(noff, 0, ncap * sizeof *noff);
            for (uint32_t i = 0; i < cx->ro_ht_cap; i++) {
                if (!cx->ro_ht_off[i]) continue;
                uint32_t eo = cx->ro_ht_off[i] - 1u;
                uint32_t el = cx->ro_ht_len[i];
                uint64_t eh = rodata_fnv1a(cx->lp->rodata.items + eo, el, false);
                uint32_t idx = (uint32_t)(eh & (ncap - 1u));
                while (noff[idx]) idx = (idx + 1u) & (ncap - 1u);
                noff[idx] = eo + 1u;
                nlen[idx] = el;
            }
            cx->ro_ht_off = noff;
            cx->ro_ht_len = nlen;
            cx->ro_ht_cap = ncap;
        }
        uint64_t h = rodata_fnv1a(p, len, nul_term);
        uint32_t idx = (uint32_t)(h & (cx->ro_ht_cap - 1u));
        while (cx->ro_ht_off[idx]) {
            uint32_t eo = cx->ro_ht_off[idx] - 1u;
            if (cx->ro_ht_len[idx] == total &&
                memcmp(cx->lp->rodata.items + eo, p, len) == 0 &&
                (!nul_term || cx->lp->rodata.items[eo + len] == 0)) {
                return eo;
            }
            idx = (idx + 1u) & (cx->ro_ht_cap - 1u);
        }
        while (cx->lp->rodata.len & 7u)
            vec_push(&cx->c->arena, &cx->lp->rodata, 0);
        uint64_t off = cx->lp->rodata.len;
        for (size_t i = 0; i < len; i++)
            vec_push(&cx->c->arena, &cx->lp->rodata, p[i]);
        if (nul_term)
            vec_push(&cx->c->arena, &cx->lp->rodata, 0);
        cx->ro_ht_off[idx] = (uint32_t)off + 1u;
        cx->ro_ht_len[idx] = (uint32_t)total;
        cx->ro_ht_cnt++;
        return off;
    }
    while (cx->lp->rodata.len & 7u)
        vec_push(&cx->c->arena, &cx->lp->rodata, 0);
    uint64_t off = cx->lp->rodata.len;
    for (size_t i = 0; i < len; i++)
        vec_push(&cx->c->arena, &cx->lp->rodata, p[i]);
    if (nul_term)
        vec_push(&cx->c->arena, &cx->lp->rodata, 0);
    return off;
}

static void add_data_align(LowerCx *cx, uint32_t align)
{
    while (cx->lp->data.len & (align - 1u))
        vec_push(&cx->c->arena, &cx->lp->data, 0);
}

static void add_data_u64(LowerCx *cx, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        vec_push(&cx->c->arena, &cx->lp->data, (uint8_t)((v >> (i * 8)) & 0xFFu));
}

static void add_data_sym(LowerCx *cx, const char *sym)
{
    add_data_align(cx, 8);
    if (sym) {
        vec_push(&cx->c->arena, &cx->lp->data_relocs, ((LirDataReloc){
            .offset = cx->lp->data.len, .symbol = sym, .is_rodata = false, .is_data = false,
        }));
    }
    add_data_u64(cx, 0);
}

const char *drop_sym_name(Compiler *c, uint32_t drop_id)
{
    char buf[64];
    snprintf(buf, sizeof buf, "kdrop_%u", drop_id);
    return arena_strndup(&c->arena, buf, strlen(buf));
}

void require_inst(LowerCx *cx, InstId id)
{
    if (id && id < cx->kp->instances.len && !cx->seen_inst[id]) {
        cx->seen_inst[id] = true;
        vec_push(&cx->c->arena, &cx->work_inst, id);
    }
}

void require_drop(LowerCx *cx, uint32_t drop_id)
{
    if (drop_id && drop_id < cx->kp->drops.len && !cx->need_drop[drop_id]) {
        cx->need_drop[drop_id] = true;
        vec_push(&cx->c->arena, &cx->work_drop, drop_id);
        const KirDropGlue *dg = &cx->kp->drops.items[drop_id];
        if (dg->inst)
            require_inst(cx, dg->inst);
    }
}

static const char *trace_symbol(LowerCx *cx, TypeId ty)
{
    uint32_t id = u32map_lookup(&cx->kp->drop_by_type, ty);
    if (!kir_trace_needed(&cx->trace_query, id)) return NULL;
    if (!cx->trace_names[id]) {
        char buf[64];
        snprintf(buf, sizeof buf, "ktrace_%u", id);
        cx->trace_names[id] = arena_strndup(&cx->c->arena, buf, strlen(buf));
        vec_push(&cx->c->arena, &cx->work_trace, id);
    }
    return cx->trace_names[id];
}

static uint32_t get_or_emit_kee_type(LowerCx *cx, TypeId vt, uint32_t drop_id)
{
    uint32_t existing = u32map_lookup(&cx->bhop_type_by_ty, vt);
    if (existing)
        return existing - 1u;
    uint64_t sz = 0, al = 1;
    type_layout(cx->c, vt, &sz, &al);
    if (drop_id)
        require_drop(cx, drop_id);
    add_data_align(cx, 8);
    uint32_t off = cx->lp->data.len;
    add_data_u64(cx, sz);                                          /* size */
    add_data_u64(cx, al);                                          /* align */
    add_data_sym(cx, drop_id ? drop_sym_name(cx->c, drop_id) : NULL); /* drop */
    add_data_sym(cx, NULL);                                        /* parts */
    add_data_sym(cx, NULL);                                        /* step */
    add_data_sym(cx, trace_symbol(cx, vt));                        /* shtrace */
    u32map_put(&cx->c->arena, &cx->bhop_type_by_ty, vt, off + 1u);
    return off;
}

const char *inst_sym_name(Compiler *c, const KirProgram *kp, InstId id)
{
    char buf[128];
    const KirInstance *in = &kp->instances.items[id];
    if (in->fn) {
        const Decl *d = decl_get(c, in->fn);
        if (d->attrs & (DA_EXPORT | DA_EXTERN)) {
            Sym symbol = d->name;
            if (d->attrs & DA_EXPORT) u32map_get(&c->prog->export_names, in->fn, &symbol);
            const char *s = sym_text(&c->names, symbol);
            return arena_strndup(&c->arena, s, strlen(s));
        }
    }
    snprintf(buf, sizeof buf, "kf_%u", id);
    return arena_strndup(&c->arena, buf, strlen(buf));
}

static uint64_t const_to_u64(const ConstValue *cv)
{
    uint64_t m = (uint64_t)cv->mag;
    return cv->neg ? (uint64_t)(-(int64_t)m) : m;
}

static bool is_half_type(Compiler *c, TypeId t)
{
    TypeKind k = type_kind(c, type_underlying(c, t));
    return k == TY_F16 || k == TY_BF16;
}

static uint16_t half_bits_f64(double v, bool is_f16)
{
    int mbits = is_f16 ? 10 : 7, ebits = is_f16 ? 5 : 8;
    int bias = (1 << (ebits - 1)) - 1;
    unsigned sign = signbit(v) ? 0x8000u : 0, expmask = ((1u << ebits) - 1) << mbits;
    if (v != v) return (uint16_t)(expmask | (1u << (mbits - 1)));
    if (isinf(v)) return (uint16_t)(sign | expmask);
    v = fabs(v);
    if (v == 0.0) return (uint16_t)sign;
    int e;
    double f = frexp(v, &e);
    int ue = e - 1;
    if (ue < 1 - bias) return (uint16_t)(sign | (unsigned)ldexp(v, bias - 1 + mbits));
    if (ue > bias) return (uint16_t)(sign | expmask);
    return (uint16_t)(sign | ((unsigned)(ue + bias) << mbits) | (unsigned)ldexp(f * 2.0 - 1.0, mbits));
}

uint64_t float_bits(double f, LirType lt)
{
    if (lt == LT_F32) {
        float f32 = (float)f;
        uint32_t b = 0;
        memcpy(&b, &f32, 4);
        return (uint64_t)b;
    }
    uint64_t b = 0;
    memcpy(&b, &f, 8);
    return b;
}

LirVReg emit_const(LowerCx *cx, LirType ty, uint64_t imm)
{
    LirVReg r = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_CONST, .ty = (uint8_t)ty, .dst = r, .imm = imm });
    return r;
}

/* A part's ownership flag can feed another flag before the guarded drop.
 * Initialize the flags declared by KIR on every ordinary or inlined entry. */
static void init_drop_flags(LowerCx *cx)
{
    for (LocalId l = 0; l < cx->kb->locals.len; l++) {
        if (!cx->kb->locals.items[l].is_flag || cx->local_slot[l] == UINT32_MAX) continue;
        LirVReg addr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = addr,
                                 .slot = cx->local_slot[l] });
        LirVReg zero = emit_const(cx, LT_I8, 0);
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = addr, .b = zero });
    }
}

LirVReg emit_add_off(LowerCx *cx, LirVReg base, uint64_t off)
{
    if (off == 0) return base;
    LirVReg c_off = emit_const(cx, LT_I64, off);
    LirVReg next = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = next, .a = base, .b = c_off });
    return next;
}

LirVReg emit_rodata_addr(LowerCx *cx, uint64_t off)
{
    LirVReg r = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_RODATA_ADDR, .ty = LT_PTR, .dst = r, .imm = off });
    return r;
}

static LirVReg emit_data_addr(LowerCx *cx, uint64_t off)
{
    LirVReg r = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_DATA_ADDR, .ty = LT_PTR, .dst = r, .imm = off });
    return r;
}

LirVReg emit_sym_addr(LowerCx *cx, const char *sym)
{
    LirVReg r = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SYM_ADDR, .ty = LT_PTR, .dst = r, .callee = sym });
    return r;
}

/* AAPCS64 passes a caller-owned copy of bhop_str indirectly. SysV places
 * the same 24-byte value in the outgoing stack argument area. */
uint8_t c_string_arg(const LowerCx *cx)
{
    return LT_PTR | (cx->target->abi == TARGET_ABI_SYSV_AMD64 ? LARG_SYSV_STACK_STR : 0);
}

void emit_call_x8(LowerCx *cx, LirType ret_ty, LirVReg dst, LirVReg x8_sret,
                         const char *callee, const LirVReg *args, const uint8_t *arg_tys, uint32_t nargs)
{
    uint32_t first = cx->lf->call_args.len;
    for (uint32_t i = 0; i < nargs; i++) {
        vec_push(&cx->c->arena, &cx->lf->call_args, args[i]);
        vec_push(&cx->c->arena, &cx->lf->call_arg_tys, arg_tys[i]);
    }
    emit_inst(cx, (LirInst){
        .op = LI_CALL, .ty = (uint8_t)ret_ty, .dst = dst, .b = x8_sret,
        .callee = callee, .first_arg = first, .nargs = nargs,
    });
}

void emit_call(LowerCx *cx, LirType ret_ty, LirVReg dst, const char *callee,
                      const LirVReg *args, const uint8_t *arg_tys, uint32_t nargs)
{
    emit_call_x8(cx, ret_ty, dst, 0, callee, args, arg_tys, nargs);
}

static void emit_call_indirect(LowerCx *cx, LirType ret_ty, LirVReg dst, LirVReg fn_ptr,
                               const LirVReg *args, const uint8_t *arg_tys, uint32_t nargs)
{
    uint32_t first = cx->lf->call_args.len;
    for (uint32_t i = 0; i < nargs; i++) {
        vec_push(&cx->c->arena, &cx->lf->call_args, args[i]);
        vec_push(&cx->c->arena, &cx->lf->call_arg_tys, arg_tys[i]);
    }
    emit_inst(cx, (LirInst){
        .op = LI_CALL_INDIRECT, .ty = (uint8_t)ret_ty, .dst = dst, .a = fn_ptr,
        .first_arg = first, .nargs = nargs,
    });
}

bool inst_tracks_caller(Compiler *c, const KirProgram *kp, InstId id)
{
    if (!id || id >= kp->instances.len) return false;
    DeclId fn = kp->instances.items[id].fn;
    if (!fn) return false;
    const Decl *d = decl_get(c, fn);
    return d->kind == DK_FN && (d->attrs & DA_TRACK_CALLER) && !(d->attrs & DA_EXTERN);
}

void emit_panic_site(LowerCx *cx, Span span, LirVReg args[3])
{
    const char *file = "<native>";
    uint32_t line = 0, col = 0;
    if (span.file < cx->c->files.len && span.end > span.start) {
        const char *path = cx->c->files.items[span.file]->path;
        if (path) file = path;
        source_line_col(cx->c, span.file, span.start, &line, &col);
    }
    LirVReg df = emit_rodata_addr(cx, add_rodata(cx, file, strlen(file), true));
    LirVReg dl = emit_const(cx, LT_I32, line);
    LirVReg dc = emit_const(cx, LT_I32, col);
    if (cx->tc_file_slot != UINT32_MAX) {
        LirVReg fa = new_vreg(cx), la = new_vreg(cx), ca = new_vreg(cx);
        LirVReg tf = new_vreg(cx), tl = new_vreg(cx), tc = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = fa, .slot = cx->tc_file_slot });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = tf, .a = fa });
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = la, .slot = cx->tc_line_slot });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = tl, .a = la });
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ca, .slot = cx->tc_col_slot });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = tc, .a = ca });
        LirVReg has = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                 .dst = has, .a = tf, .b = emit_const(cx, LT_PTR, 0) });
        LirVReg rf = new_vreg(cx), rl = new_vreg(cx), rc = new_vreg(cx);
        uint32_t f0 = cx->lf->call_args.len;
        vec_push(&cx->c->arena, &cx->lf->call_args, has);
        vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)LT_I8);
        emit_inst(cx, (LirInst){ .op = LI_SELECT, .ty = LT_PTR, .dst = rf, .a = tf, .b = df, .first_arg = f0, .nargs = 1 });
        uint32_t f1 = cx->lf->call_args.len;
        vec_push(&cx->c->arena, &cx->lf->call_args, has);
        vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)LT_I8);
        emit_inst(cx, (LirInst){ .op = LI_SELECT, .ty = LT_I32, .dst = rl, .a = tl, .b = dl, .first_arg = f1, .nargs = 1 });
        uint32_t f2 = cx->lf->call_args.len;
        vec_push(&cx->c->arena, &cx->lf->call_args, has);
        vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)LT_I8);
        emit_inst(cx, (LirInst){ .op = LI_SELECT, .ty = LT_I32, .dst = rc, .a = tc, .b = dc, .first_arg = f2, .nargs = 1 });
        args[0] = rf; args[1] = rl; args[2] = rc;
        return;
    }
    args[0] = df;
    args[1] = dl;
    args[2] = dc;
}

/* KS_TRACE records a fail/try site in the header of the destination union.
 * An erased Error also carries the id for Error.trace(). */
static void lower_error_trace(LowerCx *cx, const KirStmt *st)
{
    LirVReg dest = lower_place_addr(cx, &st->place, NULL);
    LirVReg args[4];
    emit_panic_site(cx, st->span, args);
    if (st->nops && cx->kb->operands.items[st->first_op].kind != KO_CONST) {
        const KirOperand *src = &cx->kb->operands.items[st->first_op];
        LirVReg addr = lower_place_addr(cx, &src->place, NULL);
        args[3] = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = args[3], .a = emit_add_off(cx, addr, 4) });
    } else {
        args[3] = emit_const(cx, LT_I32, 0);
    }
    uint8_t tys[] = { LT_PTR, LT_I32, LT_I32, LT_I32 };
    LirVReg id = new_vreg(cx);
    emit_call(cx, LT_I32, id, "bhop_trace_push", args, tys, 4);
    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I32, .a = emit_add_off(cx, dest, 4), .b = id });
    TypeId type = type_underlying(cx->c, st->place.type);
    if (type_underlying(cx->c, type_err(cx->c, type)) == TY_ANYERROR) {
        uint64_t payload;
        if (!type_err_layout(cx->c, type, &payload)) {
            lower_fail(cx, "error trace layout");
            return;
        }
        /* bhop_error.trace follows the 32-bit kind and the cancellation flag. */
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I32, .a = emit_add_off(cx, dest, payload + 8), .b = id });
    }
}

/* Checked float -> integer conversion matching BunnyHopper's spec and C backend:
 * panics with `conversion-out-of-range` on NaN, +-Inf, or any truncated value outside
 * the destination integer type's range (i8/i16/i32/i64/u8/u16/u32/u64). */
static LirVReg emit_select(LowerCx *cx, LirType ty, LirVReg cond, LirVReg tval, LirVReg fval);

static LirVReg emit_float_total_key(LowerCx *cx, LirVReg a, TypeId ty, LirType lt, LirType *out_klt)
{
    if (is_half_type(cx->c, ty)) {
        LirVReg a32 = new_vreg(cx), sign = new_vreg(cx), mag = new_vreg(cx), nmag = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I32, .src_ty = LT_I16, .dst = a32, .a = a });
        emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I32, .dst = sign, .a = a32, .b = emit_const(cx, LT_I32, 0x8000u) });
        LirVReg is_neg = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I32, .cond = LC_NE,
                                 .dst = is_neg, .a = sign, .b = emit_const(cx, LT_I32, 0) });
        emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I32, .dst = mag, .a = a32, .b = emit_const(cx, LT_I32, 0x7FFFu) });
        emit_inst(cx, (LirInst){ .op = LI_NOT, .ty = LT_I32, .dst = nmag, .a = mag });
        *out_klt = LT_I32;
        return emit_select(cx, LT_I32, is_neg, nmag, a32);
    }
    LirType klt = (lt == LT_F32) ? LT_I32 : LT_I64;
    uint64_t shift = (lt == LT_F32) ? 31u : 63u;
    LirVReg bits = new_vreg(cx), s = new_vreg(cx), mask = new_vreg(cx), key = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_BITCAST, .ty = (uint8_t)klt, .src_ty = (uint8_t)lt, .dst = bits, .a = a });
    emit_inst(cx, (LirInst){ .op = LI_ASHR, .ty = (uint8_t)klt, .dst = s, .a = bits, .b = emit_const(cx, klt, shift) });
    emit_inst(cx, (LirInst){ .op = LI_LSHR, .ty = (uint8_t)klt, .dst = mask, .a = s, .b = emit_const(cx, klt, 1) });
    emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = (uint8_t)klt, .dst = key, .a = bits, .b = mask });
    *out_klt = klt;
    return key;
}

static LirVReg emit_checked_ftoi_ex(LowerCx *cx, LirVReg a, LirType src_lt, TypeId dst_ty, LirType dst_lt,
                                    Span span, LirVReg *out_ok)
{
    bool sgn = is_signed_type(cx->c, dst_ty);
    uint32_t tb = lir_type_bits(dst_lt);
    LirVReg f64 = a;
    if (src_lt == LT_F32) {
        f64 = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_FEXT, .ty = LT_F64, .src_ty = LT_F32, .dst = f64, .a = a });
    }
    /* Construct exact IEEE-754 f64 power-of-two bounds without math.h:
     * - unsigned (tb in {8,16,32,64}): x > -1.0 && x < 2^tb
     * - signed   (tb in {8,16,32}):    x > -(2^(tb-1) + 1.0) && x < 2^(tb-1)
     * - signed   (tb == 64):           x >= -2^63 && x < 2^63
     * Ordered FP comparisons return false on NaN, so NaN and +-Inf always trap. */
    uint32_t hi_exp = sgn ? (tb - 1u) : tb;
    uint64_t hi_bits = (uint64_t)(1023u + hi_exp) << 52;
    double hi_val;
    memcpy(&hi_val, &hi_bits, sizeof hi_val);
    double lo_val;
    uint8_t lo_cond;
    if (sgn) {
        if (tb < 64) {
            lo_val = -(hi_val + 1.0);
            lo_cond = LC_SGT;
        } else {
            lo_val = -hi_val;
            lo_cond = LC_SGE;
        }
    } else {
        lo_val = -1.0;
        lo_cond = LC_SGT;
    }
    LirVReg c_lo = emit_const(cx, LT_F64, float_bits(lo_val, LT_F64));
    LirVReg c_hi = emit_const(cx, LT_F64, hi_bits);
    LirVReg ok_lo = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_FCMP, .ty = LT_I8, .src_ty = LT_F64, .cond = lo_cond, .dst = ok_lo, .a = f64, .b = c_lo });
    LirVReg ok_hi = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_FCMP, .ty = LT_I8, .src_ty = LT_F64, .cond = LC_SLT, .dst = ok_hi, .a = f64, .b = c_hi });
    LirVReg ok = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I8, .dst = ok, .a = ok_lo, .b = ok_hi });

    if (out_ok) {
        *out_ok = ok;
    } else {
        LirBlockId ok_bb = new_block(cx);
        LirBlockId panic_bb = new_block(cx);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_BR, .val = ok, .target = ok_bb, .other = panic_bb };

        cx->cur_bb = panic_bb;
        uint64_t kind_off = add_rodata(cx, "conversion-out-of-range", 23, true);
        uint64_t msg_off  = add_rodata(cx, "value out of range for the type", 31, true);
        LirVReg pa[5] = {
            emit_rodata_addr(cx, kind_off),
            emit_rodata_addr(cx, msg_off),
        };
        emit_panic_site(cx, span, pa + 2);
        uint8_t pt[5] = { LT_PTR, LT_PTR, LT_PTR, LT_I32, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_panic", pa, pt, 5);
        emit_inst(cx, (LirInst){ .op = LI_TRAP });
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_UNREACHABLE };

        cx->cur_bb = ok_bb;
    }
    LirVReg val = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_FTOI, .ty = (uint8_t)dst_lt, .src_ty = LT_F64,
                             .cond = sgn ? 1 : 0, .dst = val, .a = f64 });
    return val;
}

static LirVReg emit_checked_ftoi(LowerCx *cx, LirVReg a, LirType src_lt, TypeId dst_ty, LirType dst_lt, Span span)
{
    return emit_checked_ftoi_ex(cx, a, src_lt, dst_ty, dst_lt, span, NULL);
}

static void add_data_sec_ptr(LowerCx *cx, bool is_rodata, uint64_t target_off)
{
    add_data_align(cx, 8);
    vec_push(&cx->c->arena, &cx->lp->data_relocs, ((LirDataReloc){
        .offset = cx->lp->data.len, .symbol = NULL, .addend = (int64_t)target_off,
        .is_rodata = is_rodata, .is_data = !is_rodata,
    }));
    add_data_u64(cx, target_off);
}

static LirCSignature *new_c_signature(Compiler *c, unsigned nargs)
{
    size_t size = sizeof(LirCSignature) + ((size_t)nargs + 1) * sizeof(TypeId);
    LirCSignature *sig = arena_alloc(&c->arena, size);
    memset(sig, 0, size);
    return sig;
}

/* Internal calling convention shared by calls, prologues, thunks and spawn. */
AbiClass abi_classify_ret(Compiler *c, TypeId rty)
{
    uint64_t sz = 0, al = 1;
    if (!type_layout(c, rty, &sz, &al) || sz == 0)
        return (AbiClass){ .kind = ABI_VOID };
    LirType slt = scalar_lir_type(c, rty);
    if (slt != LT_VOID)
        return (AbiClass){ .kind = ABI_SCALAR, .size = sz, .align = al, .lt0 = slt };
    if (sz <= 16) {
        TypeId u = type_underlying(c, rty);
        TypeKind k = type_kind(c, u);
        if (k == TY_SLICE)
            return (AbiClass){ .kind = ABI_REG_PAIR, .size = sz, .align = al,
                               .lt0 = LT_PTR, .lt1 = LT_I64, .off0 = 0, .off1 = 8 };
        if (k == TY_OPTIONAL) {
            uint64_t voff = 0;
            if (type_opt_layout(c, u, &voff)) {
                TypeId ety = type_elem(c, u);
                uint64_t esz = 0, eal = 1;
                if (!type_layout(c, ety, &esz, &eal) || esz == 0)
                    return (AbiClass){ .kind = ABI_REG_PAIR, .size = sz, .align = al, .lt0 = LT_I8 };
                LirType plt = scalar_lir_type(c, ety);
                if (plt != LT_VOID && plt != LT_F32 && plt != LT_F64)
                    return (AbiClass){ .kind = ABI_REG_PAIR, .size = sz, .align = al,
                                       .lt0 = LT_I8, .lt1 = plt, .off0 = 0, .off1 = (uint32_t)voff };
            }
        } else if (k == TY_STRUCT || k == TY_TUPLE) {
            LirType flt[2] = { LT_VOID, LT_VOID };
            uint32_t foffs[2] = { 0, 0 };
            uint32_t nf = 0;
            bool ok_pair = true;
            for (uint32_t i = 0; ; i++) {
                uint64_t foff = 0; TypeId fty = 0;
                bool ok = (k == TY_STRUCT)
                    ? type_struct_field_offset(c, u, i, &foff, &fty)
                    : type_tuple_elem_offset(c, u, i, &foff, &fty);
                if (!ok) break;
                uint64_t fsz = 0, fal = 1;
                if (!type_layout(c, fty, &fsz, &fal) || fsz == 0) continue;
                LirType lt = scalar_lir_type(c, fty);
                if (lt == LT_VOID || lt == LT_F32 || lt == LT_F64 || nf >= 2) { ok_pair = false; break; }
                flt[nf] = lt;
                foffs[nf] = (uint32_t)foff;
                nf++;
            }
            if (ok_pair && nf > 0)
                return (AbiClass){ .kind = ABI_REG_PAIR, .size = sz, .align = al,
                                   .lt0 = flt[0], .lt1 = (nf == 2 ? flt[1] : LT_VOID),
                                   .off0 = foffs[0], .off1 = foffs[1] };
        }
    }
    return (AbiClass){ .kind = ABI_INDIRECT, .size = sz, .align = al, .lt0 = LT_PTR };
}

AbiClass abi_classify_param(Compiler *c, TypeId ty, bool by_pointer, bool by_ref)
{
    if (by_pointer || by_ref)
        return (AbiClass){ .kind = ABI_SCALAR, .size = 8, .align = 8, .lt0 = LT_PTR };
    uint64_t sz = 0, al = 1;
    if (!type_layout(c, ty, &sz, &al) || sz == 0)
        return (AbiClass){ .kind = ABI_VOID };
    LirType plt = scalar_lir_type(c, ty);
    if (plt != LT_VOID)
        return (AbiClass){ .kind = ABI_SCALAR, .size = sz, .align = al, .lt0 = plt };
    if (type_kind(c, type_underlying(c, ty)) == TY_SLICE)
        return (AbiClass){ .kind = ABI_REG_PAIR, .size = sz, .align = al,
                           .lt0 = LT_PTR, .lt1 = LT_I64, .off0 = 0, .off1 = 8 };
    return (AbiClass){ .kind = ABI_INDIRECT, .size = sz, .align = al, .lt0 = LT_PTR };
}

static Arm64Hfa arm64_hfa(Compiler *c, TypeId ty)
{
    TypeId u = type_underlying(c, ty);
    TypeKind kind = type_kind(c, u);
    if (kind == TY_F32 || kind == TY_F64) {
        uint8_t width = kind == TY_F32 ? 4 : 8;
        return (Arm64Hfa){width, 1, width};
    }
    uint64_t size, align;
    if ((kind != TY_ARRAY && kind != TY_STRUCT && kind != TY_UNION) ||
        !type_layout(c, u, &size, &align) || !size || size > 32)
        return (Arm64Hfa){0};
    Arm64Hfa h = {0};
    if (kind == TY_ARRAY) {
        h = arm64_hfa(c, type_elem(c, u));
        if (!h.count || type_get(c, u)->n > 4)
            return (Arm64Hfa){0};
        h.count *= (uint8_t)type_get(c, u)->n;
    } else {
        DeclId decl = type_decl(c, u);
        for (uint32_t i = 0; i < decl_get(c, decl)->count; ++i) {
            Arm64Hfa member = arm64_hfa(c, decl_field(c, decl, i)->type);
            if (!member.count || (h.width && member.width != h.width))
                return (Arm64Hfa){0};
            h.width = member.width;
            if (kind == TY_STRUCT) h.count += member.count;
            else if (member.count > h.count) h.count = member.count;
            if (h.count > 4) return (Arm64Hfa){0};
        }
    }
    if (h.count > 4 || h.count * h.width != size)
        return (Arm64Hfa){0};
    h.align = (uint8_t)align;
    return h;
}

static Arm64HfaSignature *arm64_hfa_signature(Compiler *c, Arm64HfaSignature **sig, unsigned nargs)
{
    if (!*sig) {
        size_t bytes = sizeof **sig + nargs * sizeof(Arm64Hfa);
        *sig = arena_alloc(&c->arena, bytes);
        memset(*sig, 0, bytes);
    }
    return *sig;
}

static AbiClass arm64_c_record(Compiler *c, TypeId ty, AbiClass fallback, bool use_simd)
{
    TypeId u = type_underlying(c, ty);
    TypeKind kind = type_kind(c, u);
    if (kind != TY_STRUCT && kind != TY_UNION)
        return fallback;
    uint64_t size, align;
    if (!type_layout(c, u, &size, &align) || !size)
        return fallback;
    Arm64Hfa h = use_simd ? arm64_hfa(c, u) : (Arm64Hfa){0};
    if (h.count)
        return (AbiClass){ .kind = ABI_INDIRECT, .size = size, .align = align, .hfa = h };
    if (size > 16)
        return (AbiClass){ .kind = ABI_INDIRECT, .size = size, .align = align };
    return (AbiClass){ .kind = ABI_REG_PAIR, .lt0 = LT_I64, .lt1 = size > 8 ? LT_I64 : LT_VOID,
                       .off1 = 8, .size = size, .align = align, .packed_words = true };
}

/* Keep a two-word C argument together when x7 is the only GPR left.
 * Linux and Windows also start 16-byte aligned composites on an even GPR. */
static bool arm64_pad_record(const TargetSpec *target, AbiClass record, const uint8_t *types,
                             uint32_t first, uint32_t count, const Arm64HfaSignature *hfas)
{
    if (!record.packed_words || record.lt1 == LT_VOID)
        return false;
    unsigned gprs = 0;
    for (uint32_t i = first; i < count; ++i) {
        uint8_t t = types[i] & LARG_TYPE_MASK;
        if ((!hfas || !hfas->args[i].count) && t != LT_VOID && t != LT_F32 && t != LT_F64)
            ++gprs;
    }
    return gprs == 7 || (gprs < 7 && (gprs & 1) && record.align >= 16 && target->align_i128_reg_pair);
}

/* A partial final word may border another live object. Marshal through a
 * padded slot so the copy to or from the source object uses its exact size. */
static LirVReg abi_word_buffer(LowerCx *cx, AbiClass abi)
{
    LirSlotId slot = cx->lf->slots.len;
    vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = abi.size > 8 ? 16 : 8, .align = 8 }));
    LirVReg addr = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = addr, .slot = slot });
    return addr;
}

void emit_abi_store_pair(LowerCx *cx, LirVReg dst_addr, LirVReg r0, LirVReg r1, AbiClass abi)
{
    LirVReg original = dst_addr;
    if (abi.packed_words && (abi.size & 7))
        dst_addr = abi_word_buffer(cx, abi);
    LirVReg a0 = abi.off0 ? emit_add_off(cx, dst_addr, abi.off0) : dst_addr;
    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)abi.lt0, .a = a0, .b = r0 });
    if (abi.lt1 != LT_VOID) {
        LirVReg a1 = abi.off1 ? emit_add_off(cx, dst_addr, abi.off1) : dst_addr;
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)abi.lt1, .a = a1, .b = r1 });
    }
    if (dst_addr != original)
        emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = original, .b = dst_addr, .imm = abi.size });
}

void emit_abi_load_pair(LowerCx *cx, LirVReg src_addr, AbiClass abi,
                               LirVReg *out_w0, LirVReg *out_w1)
{
    if (abi.packed_words && (abi.size & 7)) {
        LirVReg padded = abi_word_buffer(cx, abi);
        emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = padded, .imm = abi.size > 8 ? 16 : 8 });
        emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = padded, .b = src_addr, .imm = abi.size });
        src_addr = padded;
    }
    LirVReg a0 = abi.off0 ? emit_add_off(cx, src_addr, abi.off0) : src_addr;
    LirVReg w0 = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)abi.lt0, .dst = w0, .a = a0 });
    LirVReg w1 = 0;
    if (abi.lt1 != LT_VOID) {
        LirVReg a1 = abi.off1 ? emit_add_off(cx, src_addr, abi.off1) : src_addr;
        w1 = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)abi.lt1, .dst = w1, .a = a1 });
    }
    *out_w0 = w0;
    *out_w1 = w1;
}

LirVReg emit_abi_get_ret1(LowerCx *cx, AbiClass abi)
{
    if (abi.kind != ABI_REG_PAIR || abi.lt1 == LT_VOID) return 0;
    LirVReg r1 = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_GET_RET1, .ty = (uint8_t)abi.lt1, .dst = r1 });
    return r1;
}

static void abi_push_thunk_param(Arena *arena, LirFunc *tf, AbiClass pa,
                                 LirSlotId *pslots, uint8_t *ptys, uint32_t *np, uint32_t max_np)
{
    if (pa.kind == ABI_VOID) return;
    if (pa.kind == ABI_REG_PAIR) {
        if (*np + 2u > max_np) return;
        pslots[*np] = tf->slots.len; ptys[*np] = (uint8_t)pa.lt0;
        vec_push(arena, &tf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
        vec_push(arena, &tf->param_tys, (uint8_t)pa.lt0);
        (*np)++;
        if (pa.lt1 != LT_VOID) {
            pslots[*np] = tf->slots.len; ptys[*np] = (uint8_t)pa.lt1;
            vec_push(arena, &tf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            vec_push(arena, &tf->param_tys, (uint8_t)pa.lt1);
            (*np)++;
        }
        return;
    }
    if (*np >= max_np) return;
    uint8_t pt = (pa.kind == ABI_SCALAR) ? (uint8_t)pa.lt0 : (uint8_t)LT_PTR;
    pslots[*np] = tf->slots.len; ptys[*np] = pt;
    vec_push(arena, &tf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
    vec_push(arena, &tf->param_tys, pt);
    (*np)++;
}

static const KirBody *find_body(const KirProgram *kp, InstId inst);

/* Emits a closure trampoline `ktramp_<inst>(sret?, env, p0..pn)` that ignores `env`
 * and forwards directly to `kf_<inst>(sret?, p0..pn)`. */
static const char *get_or_emit_fn_trampoline(LowerCx *cx, InstId inst)
{
    char buf[64];
    snprintf(buf, sizeof buf, "ktramp_%u", inst);
    const char *tname = arena_strndup(&cx->c->arena, buf, strlen(buf));
    if (u32map_lookup(&cx->fn_tramp_done, inst))
        return tname;
    u32map_put(&cx->c->arena, &cx->fn_tramp_done, inst, 1);
    require_inst(cx, inst);

    const KirBody *kb = find_body(cx->kp, inst);
    if (!kb) return tname;

    LirFunc *saved_lf = cx->lf;
    LirBlockId saved_bb = cx->cur_bb;
    LirSlotId saved_tc = cx->tc_file_slot;
    cx->tc_file_slot = UINT32_MAX;
    LirFunc *tf = arena_alloc(&cx->c->arena, sizeof *tf);
    memset(tf, 0, sizeof *tf);
    tf->name = tname;
    tf->exported = false;

    AbiClass rabi = abi_classify_ret(cx->c, kb->locals.items[0].type);
    bool agg_ret = (rabi.kind == ABI_INDIRECT);
    tf->ret_ty = (rabi.kind == ABI_SCALAR) ? (uint8_t)rabi.lt0 : (uint8_t)LT_VOID;

    if (tf->ret_ty != LT_VOID)
        vec_push(&cx->c->arena, &tf->slots, ((LirSlot){ .size = (uint32_t)rabi.size, .align = (uint32_t)rabi.align, .offset = 0 }));

    LirSlotId sret_s = UINT32_MAX;
    if (agg_ret) {
        sret_s = tf->slots.len;
        vec_push(&cx->c->arena, &tf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
        vec_push(&cx->c->arena, &tf->param_tys, (uint8_t)LT_PTR);
    }
    /* Dummy env parameter slot (ignored). */
    vec_push(&cx->c->arena, &tf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
    vec_push(&cx->c->arena, &tf->param_tys, (uint8_t)LT_PTR);

    LirSlotId pslots[32];
    uint8_t ptys[32];
    uint32_t np = 0;
    for (uint32_t i = 1; i <= kb->nparams; i++) {
        const KirLocal *kl = &kb->locals.items[i];
        AbiClass pa = abi_classify_param(cx->c, kl->type, kl->by_pointer, kl->by_ref);
        abi_push_thunk_param(&cx->c->arena, tf, pa, pslots, ptys, &np, 32);
    }

    cx->lf = tf;
    cx->cur_bb = new_block(cx);
    LirVReg cargs[34];
    uint8_t ctys[34];
    uint32_t ci = 0;
    if (agg_ret) {
        LirVReg sp = new_vreg(cx), sv = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sp, .slot = sret_s });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sv, .a = sp });
        cargs[ci] = sv; ctys[ci++] = LT_PTR;
    }
    for (uint32_t i = 0; i < np; i++) {
        LirVReg sp = new_vreg(cx), sv = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sp, .slot = pslots[i] });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = ptys[i], .dst = sv, .a = sp });
        cargs[ci] = sv; ctys[ci++] = ptys[i];
    }
    if (inst_tracks_caller(cx->c, cx->kp, inst)) {
        cargs[ci] = emit_const(cx, LT_PTR, 0); ctys[ci++] = LT_PTR;
        cargs[ci] = emit_const(cx, LT_I32, 0); ctys[ci++] = LT_I32;
        cargs[ci] = emit_const(cx, LT_I32, 0); ctys[ci++] = LT_I32;
    }
    bool has_reg_ret = (rabi.kind == ABI_SCALAR || rabi.kind == ABI_REG_PAIR);
    LirVReg res = has_reg_ret ? new_vreg(cx) : 0;
    emit_call(cx, has_reg_ret ? rabi.lt0 : LT_VOID, res, inst_sym_name(cx->c, cx->kp, inst), cargs, ctys, ci);
    LirVReg res2 = emit_abi_get_ret1(cx, rabi);
    tf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_RET, .val = res, .val2 = res2 };
    vec_push(&cx->c->arena, &cx->lp->funcs, tf);
    cx->lf = saved_lf;
    cx->cur_bb = saved_bb;
    cx->tc_file_slot = saved_tc;
    return tname;
}

/* Adapt the vtable's self pointer to the concrete method's ABI. A zero-sized
 * by-value receiver takes no physical argument in the concrete method. */
static const char *get_or_emit_vt_method(LowerCx *cx, InstId inst)
{
    require_inst(cx, inst);
    const KirBody *kb = find_body(cx->kp, inst);
    if (!kb || kb->nparams == 0)
        return inst_sym_name(cx->c, cx->kp, inst);
    const KirLocal *s0 = &kb->locals.items[1];
    AbiClass s0_abi = abi_classify_param(cx->c, s0->type, s0->by_pointer, s0->by_ref);
    bool tracks = inst_tracks_caller(cx->c, cx->kp, inst);
    if (!tracks && (s0->by_pointer || s0->by_ref || s0_abi.kind == ABI_INDIRECT))
        return inst_sym_name(cx->c, cx->kp, inst);

    char buf[64];
    snprintf(buf, sizeof buf, "kvtm_%u", inst);
    const char *mname = arena_strndup(&cx->c->arena, buf, strlen(buf));
    if (u32map_lookup(&cx->vt_thunk_done, inst))
        return mname;
    u32map_put(&cx->c->arena, &cx->vt_thunk_done, inst, 1);

    LirFunc *saved_lf = cx->lf;
    LirBlockId saved_bb = cx->cur_bb;
    LirSlotId saved_tc = cx->tc_file_slot;
    cx->tc_file_slot = UINT32_MAX;
    LirFunc *tf = arena_alloc(&cx->c->arena, sizeof *tf);
    memset(tf, 0, sizeof *tf);
    tf->name = mname;
    tf->exported = false;

    AbiClass rabi = abi_classify_ret(cx->c, kb->locals.items[0].type);
    bool agg_ret = (rabi.kind == ABI_INDIRECT);
    tf->ret_ty = (rabi.kind == ABI_SCALAR) ? (uint8_t)rabi.lt0 : (uint8_t)LT_VOID;
    if (tf->ret_ty != LT_VOID)
        vec_push(&cx->c->arena, &tf->slots, ((LirSlot){ .size = (uint32_t)rabi.size, .align = (uint32_t)rabi.align, .offset = 0 }));

    LirSlotId sret_s = UINT32_MAX;
    if (agg_ret) {
        sret_s = tf->slots.len;
        vec_push(&cx->c->arena, &tf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
        vec_push(&cx->c->arena, &tf->param_tys, (uint8_t)LT_PTR);
    }
    LirSlotId self_s = tf->slots.len;
    vec_push(&cx->c->arena, &tf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
    vec_push(&cx->c->arena, &tf->param_tys, (uint8_t)LT_PTR);

    LirSlotId pslots[32];
    uint8_t ptys[32];
    uint32_t np = 0;
    for (uint32_t i = 2; i <= kb->nparams; i++) {
        const KirLocal *kl = &kb->locals.items[i];
        AbiClass pa = abi_classify_param(cx->c, kl->type, kl->by_pointer, kl->by_ref);
        abi_push_thunk_param(&cx->c->arena, tf, pa, pslots, ptys, &np, 32);
    }

    cx->lf = tf;
    cx->cur_bb = new_block(cx);
    LirVReg cargs[36];
    uint8_t ctys[36];
    uint32_t ci = 0;
    if (agg_ret) {
        LirVReg sp = new_vreg(cx), sv = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sp, .slot = sret_s });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sv, .a = sp });
        cargs[ci] = sv; ctys[ci++] = LT_PTR;
    }
    LirVReg self_slot = new_vreg(cx), self_ptr = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = self_slot, .slot = self_s });
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = self_ptr, .a = self_slot });
    if (s0->by_pointer || s0->by_ref || s0_abi.kind == ABI_INDIRECT) {
        cargs[ci] = self_ptr; ctys[ci++] = LT_PTR;
    } else if (s0_abi.kind == ABI_REG_PAIR) {
        LirVReg w0 = 0, w1 = 0;
        emit_abi_load_pair(cx, self_ptr, s0_abi, &w0, &w1);
        cargs[ci] = w0; ctys[ci++] = (uint8_t)s0_abi.lt0;
        if (s0_abi.lt1 != LT_VOID) { cargs[ci] = w1; ctys[ci++] = (uint8_t)s0_abi.lt1; }
    } else if (s0_abi.kind == ABI_SCALAR) {
        LirVReg self_val = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)s0_abi.lt0, .dst = self_val, .a = self_ptr });
        cargs[ci] = self_val; ctys[ci++] = (uint8_t)s0_abi.lt0;
    }
    for (uint32_t i = 0; i < np; i++) {
        LirVReg sp = new_vreg(cx), sv = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sp, .slot = pslots[i] });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = ptys[i], .dst = sv, .a = sp });
        cargs[ci] = sv; ctys[ci++] = ptys[i];
    }
    if (tracks) {
        cargs[ci] = emit_const(cx, LT_PTR, 0); ctys[ci++] = LT_PTR;
        cargs[ci] = emit_const(cx, LT_I32, 0); ctys[ci++] = LT_I32;
        cargs[ci] = emit_const(cx, LT_I32, 0); ctys[ci++] = LT_I32;
    }
    bool has_reg_ret = (rabi.kind == ABI_SCALAR || rabi.kind == ABI_REG_PAIR);
    LirVReg res = has_reg_ret ? new_vreg(cx) : 0;
    emit_call(cx, has_reg_ret ? rabi.lt0 : LT_VOID, res, inst_sym_name(cx->c, cx->kp, inst), cargs, ctys, ci);
    LirVReg res2 = emit_abi_get_ret1(cx, rabi);
    tf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_RET, .val = res, .val2 = res2 };
    vec_push(&cx->c->arena, &cx->lp->funcs, tf);
    cx->lf = saved_lf;
    cx->cur_bb = saved_bb;
    cx->tc_file_slot = saved_tc;
    return mname;
}

const char *get_or_emit_type_fmt(LowerCx *cx, TypeId ty);

static void emit_fmt_scalar_or_agg(LowerCx *cx, TypeId u, LirVReg self_p, LirVReg fmt_p,
                                   const char *elem_fn)
{
    TypeKind k = type_kind(cx->c, u);
    if (type_is_integer(u)) {
        bool sig = (k == TY_I8 || k == TY_I16 || k == TY_I32 || k == TY_I64 || k == TY_ISIZE || k == TY_I128);
        LirVReg lo = 0, hi = 0;
        if (k == TY_I128 || k == TY_U128) {
            lo = new_vreg(cx); hi = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = lo, .a = self_p });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = hi, .a = emit_add_off(cx, self_p, 8) });
        } else {
            LirType slt = scalar_lir_type(cx->c, u);
            LirVReg raw = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)slt, .dst = raw, .a = self_p });
            lo = raw;
            if (slt != LT_I64) {
                lo = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = sig ? LI_SEXT : LI_ZEXT, .ty = LT_I64, .src_ty = (uint8_t)slt, .dst = lo, .a = raw });
            }
            if (sig) {
                hi = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ASHR, .ty = LT_I64, .dst = hi, .a = lo, .b = emit_const(cx, LT_I64, 63) });
            } else {
                hi = emit_const(cx, LT_I64, 0);
            }
        }
        LirVReg ca[3] = { fmt_p, lo, hi };
        uint8_t ct[3] = { LT_PTR, (uint8_t)(LT_I64 | LARG_ALIGN16), LT_I64 };
        emit_call(cx, LT_VOID, 0, sig ? "bhop_fmt_i128" : "bhop_fmt_u128", ca, ct, 3);
    } else if (k == TY_F16 || k == TY_BF16 || k == TY_F32 || k == TY_F64) {
        LirVReg fv = new_vreg(cx);
        int fk = 3;
        if (k == TY_F16 || k == TY_BF16) {
            LirVReg raw = new_vreg(cx), f32 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I16, .dst = raw, .a = self_p });
            emit_inst(cx, (LirInst){ .op = k == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = f32, .a = raw });
            emit_inst(cx, (LirInst){ .op = LI_FEXT, .ty = LT_F64, .src_ty = LT_F32, .dst = fv, .a = f32 });
            fk = k == TY_F16 ? 0 : 1;
        } else if (k == TY_F32) {
            LirVReg f32 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_F32, .dst = f32, .a = self_p });
            emit_inst(cx, (LirInst){ .op = LI_FEXT, .ty = LT_F64, .src_ty = LT_F32, .dst = fv, .a = f32 });
            fk = 2;
        } else {
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_F64, .dst = fv, .a = self_p });
        }
        LirVReg ca[3] = { fmt_p, fv, emit_const(cx, LT_I32, (uint64_t)fk) };
        uint8_t ct[3] = { LT_PTR, LT_F64, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_fmt_float", ca, ct, 3);
    } else if (k == TY_BOOL) {
        LirVReg bv = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = bv, .a = self_p });
        LirVReg ca[2] = { fmt_p, bv };
        uint8_t ct[2] = { LT_PTR, LT_I8 };
        emit_call(cx, LT_VOID, 0, "bhop_fmt_bool", ca, ct, 2);
    } else if (k == TY_CHAR) {
        LirVReg cv = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = cv, .a = self_p });
        LirVReg ca[2] = { fmt_p, cv };
        uint8_t ct[2] = { LT_PTR, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_fmt_char", ca, ct, 2);
    } else if (k == TY_STR) {
        LirVReg ca[2] = { fmt_p, self_p };
        uint8_t ct[2] = { LT_PTR, c_string_arg(cx) };
        emit_call(cx, LT_VOID, 0, "bhop_fmt_str", ca, ct, 2);
    } else if (k == TY_ANYERROR) {
        LirVReg ca[2] = { fmt_p, self_p };
        uint8_t ct[2] = { LT_PTR, LT_PTR };
        emit_call(cx, LT_VOID, 0, "bhop_fmt_error", ca, ct, 2);
    } else if (k == TY_COMPLEX) {
        TypeId et = type_underlying(cx->c, type_elem(cx->c, u));
        TypeKind ek = type_kind(cx->c, et);
        uint64_t esz = 0, eal = 1;
        type_layout(cx->c, et, &esz, &eal);
        LirVReg parts[2];
        int fk = 3;
        for (int pi = 0; pi < 2; pi++) {
            LirVReg pp = pi ? emit_add_off(cx, self_p, esz) : self_p;
            parts[pi] = new_vreg(cx);
            if (ek == TY_F16 || ek == TY_BF16) {
                LirVReg raw = new_vreg(cx), f32 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I16, .dst = raw, .a = pp });
                emit_inst(cx, (LirInst){ .op = ek == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = f32, .a = raw });
                emit_inst(cx, (LirInst){ .op = LI_FEXT, .ty = LT_F64, .src_ty = LT_F32, .dst = parts[pi], .a = f32 });
                fk = ek == TY_F16 ? 0 : 1;
            } else if (ek == TY_F32) {
                LirVReg f32 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_F32, .dst = f32, .a = pp });
                emit_inst(cx, (LirInst){ .op = LI_FEXT, .ty = LT_F64, .src_ty = LT_F32, .dst = parts[pi], .a = f32 });
                fk = 2;
            } else {
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_F64, .dst = parts[pi], .a = pp });
            }
        }
        LirVReg ca[4] = { fmt_p, parts[0], parts[1], emit_const(cx, LT_I32, (uint64_t)fk) };
        uint8_t ct[4] = { LT_PTR, LT_F64, LT_F64, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_fmt_complex", ca, ct, 4);
    } else if (k == TY_VECTOR || k == TY_MATRIX || k == TY_ARRAY) {
        uint64_t n = (k == TY_MATRIX) ? (type_get(cx->c, u)->n >> 8) : type_get(cx->c, u)->n;
        TypeId et = (k == TY_MATRIX)
            ? type_vector(cx->c, type_elem(cx->c, u), type_get(cx->c, u)->n & 0xFFu)
            : type_elem(cx->c, u);
        uint64_t esz = 0, eal = 1;
        type_layout(cx->c, et, &esz, &eal);
        const char *efn = elem_fn ? elem_fn : get_or_emit_type_fmt(cx, et);
        uint64_t lb_off = add_rodata(cx, "[", 1, false);
        uint64_t sep_off = add_rodata(cx, ", ", 2, false);
        uint64_t rb_off = add_rodata(cx, "]", 1, false);
        LirVReg ba[3] = { fmt_p, emit_rodata_addr(cx, lb_off), emit_const(cx, LT_I64, 1) };
        uint8_t bt[3] = { LT_PTR, LT_PTR, LT_I64 };
        emit_call(cx, LT_VOID, 0, "bhop_fmt_bytes", ba, bt, 3);
        for (uint64_t i = 0; i < n; i++) {
            if (i > 0) {
                LirVReg sa2[3] = { fmt_p, emit_rodata_addr(cx, sep_off), emit_const(cx, LT_I64, 2) };
                emit_call(cx, LT_VOID, 0, "bhop_fmt_bytes", sa2, bt, 3);
            }
            LirVReg ep = i ? emit_add_off(cx, self_p, i * esz) : self_p;
            LirVReg ea[2] = { ep, fmt_p };
            uint8_t ety[2] = { LT_PTR, LT_PTR };
            emit_call(cx, LT_VOID, 0, efn, ea, ety, 2);
        }
        LirVReg ra[3] = { fmt_p, emit_rodata_addr(cx, rb_off), emit_const(cx, LT_I64, 1) };
        emit_call(cx, LT_VOID, 0, "bhop_fmt_bytes", ra, bt, 3);
    } else if ((k == TY_SHARED || k == TY_BORROW) && elem_fn) {
        LirVReg pv = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = pv, .a = self_p });
        LirVReg ea[2] = { pv, fmt_p };
        uint8_t ety[2] = { LT_PTR, LT_PTR };
        emit_call(cx, LT_VOID, 0, elem_fn, ea, ety, 2);
    } else if (k == TY_ENUM) {
        DeclId did = type_decl(cx->c, u);
        const Decl *d = decl_get(cx->c, did);
        TypeId tag_ty = d->base;
        if (!tag_ty) {
            uint64_t poff = 0;
            if (!type_enum_layout(cx->c, u, &tag_ty, &poff)) return;
        }
        LirType tlt = scalar_lir_type(cx->c, tag_ty);
        LirVReg tag = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)tlt, .dst = tag, .a = self_p });
        LirBlockId done_bb = new_block(cx);
        for (uint32_t vi = 0; vi < d->count; vi++) {
            const Variant *v = decl_variant(cx->c, did, vi);
            uint64_t tval = d->base ? (uint64_t)v->value : (uint64_t)vi;
            LirVReg eq = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)tlt, .cond = LC_EQ,
                                     .dst = eq, .a = tag, .b = emit_const(cx, tlt, tval) });
            LirBlockId match_bb = new_block(cx);
            LirBlockId next_bb = (vi + 1 < d->count) ? new_block(cx) : done_bb;
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = eq, .target = match_bb, .other = next_bb,
            };
            cx->cur_bb = match_bb;
            const char *vname = sym_text(&cx->c->names, v->name);
            uint32_t vlen = sym_len(&cx->c->names, v->name);
            uint64_t noff = add_rodata(cx, vname, vlen, false);
            LirVReg ba[3] = { fmt_p, emit_rodata_addr(cx, noff), emit_const(cx, LT_I64, vlen) };
            uint8_t bt[3] = { LT_PTR, LT_PTR, LT_I64 };
            emit_call(cx, LT_VOID, 0, "bhop_fmt_bytes", ba, bt, 3);
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
            cx->cur_bb = next_bb;
        }
    }
}

const char *get_or_emit_type_fmt(LowerCx *cx, TypeId ty)
{
    TypeId u = type_underlying(cx->c, ty);
    uint32_t key = 0x80000000u | u;
    char nbuf[48];
    snprintf(nbuf, sizeof nbuf, "ktfmt_%u", u);
    const char *fname = arena_strndup(&cx->c->arena, nbuf, strlen(nbuf));
    if (u32map_lookup(&cx->fmt_done, key))
        return fname;
    u32map_put(&cx->c->arena, &cx->fmt_done, key, 1);

    LirFunc *saved_lf = cx->lf;
    LirBlockId saved_bb = cx->cur_bb;
    LirSlotId saved_tc = cx->tc_file_slot;
    cx->tc_file_slot = UINT32_MAX;

    LirFunc *ff = arena_alloc(&cx->c->arena, sizeof *ff);
    memset(ff, 0, sizeof *ff);
    ff->name = fname;
    ff->ret_ty = LT_VOID;
    vec_push(&cx->c->arena, &ff->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
    vec_push(&cx->c->arena, &ff->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
    vec_push(&cx->c->arena, &ff->param_tys, (uint8_t)LT_PTR);
    vec_push(&cx->c->arena, &ff->param_tys, (uint8_t)LT_PTR);

    cx->lf = ff;
    cx->cur_bb = new_block(cx);
    LirVReg sa = new_vreg(cx), self_p = new_vreg(cx), fa = new_vreg(cx), fmt_p = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sa, .slot = 0 });
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = self_p, .a = sa });
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = fa, .slot = 1 });
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = fmt_p, .a = fa });

    emit_fmt_scalar_or_agg(cx, u, self_p, fmt_p, NULL);

    ff->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_RET, .val = 0 };
    vec_push(&cx->c->arena, &cx->lp->funcs, ff);
    cx->lf = saved_lf;
    cx->cur_bb = saved_bb;
    cx->tc_file_slot = saved_tc;
    return fname;
}

const char *get_or_emit_fmt(LowerCx *cx, uint32_t fmt_id)
{
    char nbuf[48];
    snprintf(nbuf, sizeof nbuf, "kfmt_%u", fmt_id);
    const char *fname = arena_strndup(&cx->c->arena, nbuf, strlen(nbuf));
    if (u32map_lookup(&cx->fmt_done, fmt_id))
        return fname;
    u32map_put(&cx->c->arena, &cx->fmt_done, fmt_id, 1);

    const KirFormatter *fm = &cx->kp->formatters.items[fmt_id];
    LirFunc *saved_lf = cx->lf;
    LirBlockId saved_bb = cx->cur_bb;
    LirSlotId saved_tc = cx->tc_file_slot;
    cx->tc_file_slot = UINT32_MAX;

    LirFunc *ff = arena_alloc(&cx->c->arena, sizeof *ff);
    memset(ff, 0, sizeof *ff);
    ff->name = fname;
    ff->ret_ty = LT_VOID;
    LirSlotId self_s = 0, fmt_s = 1;
    vec_push(&cx->c->arena, &ff->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
    vec_push(&cx->c->arena, &ff->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
    vec_push(&cx->c->arena, &ff->param_tys, (uint8_t)LT_PTR);
    vec_push(&cx->c->arena, &ff->param_tys, (uint8_t)LT_PTR);

    cx->lf = ff;
    cx->cur_bb = new_block(cx);
    LirVReg sa = new_vreg(cx), self_p = new_vreg(cx), fa = new_vreg(cx), fmt_p = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sa, .slot = self_s });
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = self_p, .a = sa });
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = fa, .slot = fmt_s });
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = fmt_p, .a = fa });

    TypeId u = type_underlying(cx->c, fm->type);
    TypeKind k = type_kind(cx->c, u);
    if (fm->inst) {
        require_inst(cx, fm->inst);
        const KirBody *kb = find_body(cx->kp, fm->inst);
        AbiClass s0_abi = (kb && kb->nparams >= 1)
            ? abi_classify_param(cx->c, kb->locals.items[1].type, kb->locals.items[1].by_pointer, kb->locals.items[1].by_ref)
            : (AbiClass){ .kind = ABI_INDIRECT, .lt0 = LT_PTR };
        LirVReg ca[6];
        uint8_t ct[6];
        uint32_t ci = 0;
        if (s0_abi.kind == ABI_REG_PAIR) {
            LirVReg w0 = 0, w1 = 0;
            emit_abi_load_pair(cx, self_p, s0_abi, &w0, &w1);
            ca[ci] = w0; ct[ci++] = (uint8_t)s0_abi.lt0;
            if (s0_abi.lt1 != LT_VOID) { ca[ci] = w1; ct[ci++] = (uint8_t)s0_abi.lt1; }
        } else if (s0_abi.kind == ABI_SCALAR && !kb->locals.items[1].by_pointer && !kb->locals.items[1].by_ref) {
            LirVReg sv = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)s0_abi.lt0, .dst = sv, .a = self_p });
            ca[ci] = sv; ct[ci++] = (uint8_t)s0_abi.lt0;
        } else if (s0_abi.kind != ABI_VOID) {
            ca[ci] = self_p; ct[ci++] = LT_PTR;
        }
        ca[ci] = fmt_p; ct[ci++] = LT_PTR;
        if (inst_tracks_caller(cx->c, cx->kp, fm->inst)) {
            ca[ci] = emit_const(cx, LT_PTR, 0); ct[ci++] = LT_PTR;
            ca[ci] = emit_const(cx, LT_I32, 0); ct[ci++] = LT_I32;
            ca[ci] = emit_const(cx, LT_I32, 0); ct[ci++] = LT_I32;
        }
        emit_call(cx, LT_VOID, 0, inst_sym_name(cx->c, cx->kp, fm->inst), ca, ct, ci);
    } else if (k == TY_OPTIONAL) {
        uint32_t el0 = cx->kp->paths.items[fm->first_elem];
        const char *efn = get_or_emit_fmt(cx, el0);
        TypeId eu = u;
        while (type_kind(cx->c, eu) == TY_OPTIONAL)
            eu = type_underlying(cx->c, type_elem(cx->c, eu));
        bool is_num = type_is_numeric(eu) || type_kind(cx->c, eu) == TY_COMPLEX;
        LirVReg has = new_vreg(cx);
        LirVReg val_p = self_p;
        if (type_opt_niche(cx->c, u)) {
            LirVReg pv = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = pv, .a = self_p });
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                     .dst = has, .a = pv, .b = emit_const(cx, LT_PTR, 0) });
        } else {
            uint64_t voff = 0;
            type_opt_layout(cx->c, u, &voff);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = has, .a = self_p });
            val_p = emit_add_off(cx, self_p, voff);
        }
        LirBlockId some_bb = new_block(cx), null_bb = new_block(cx), done_bb = new_block(cx);
        ff->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_BR, .val = has, .target = some_bb, .other = null_bb };
        cx->cur_bb = some_bb;
        LirVReg ca[2] = { val_p, fmt_p };
        uint8_t ct[2] = { LT_PTR, LT_PTR };
        emit_call(cx, LT_VOID, 0, efn, ca, ct, 2);
        ff->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = null_bb;
        LirVReg na[2] = { fmt_p, emit_const(cx, LT_I8, is_num ? 1 : 0) };
        uint8_t nt[2] = { LT_PTR, LT_I8 };
        emit_call(cx, LT_VOID, 0, "bhop_fmt_null", na, nt, 2);
        ff->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = done_bb;
    } else {
        const char *efn = (k == TY_VECTOR || k == TY_MATRIX || k == TY_ARRAY || k == TY_SHARED || k == TY_BORROW)
            ? get_or_emit_fmt(cx, cx->kp->paths.items[fm->first_elem])
            : NULL;
        emit_fmt_scalar_or_agg(cx, u, self_p, fmt_p, efn);
    }

    ff->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_RET, .val = 0 };
    vec_push(&cx->c->arena, &cx->lp->funcs, ff);
    cx->lf = saved_lf;
    cx->cur_bb = saved_bb;
    cx->tc_file_slot = saved_tc;
    return fname;
}

static uint32_t get_or_emit_vtable(LowerCx *cx, uint32_t vt_id)
{
    uint32_t existing = u32map_lookup(&cx->vtable_off, vt_id);
    if (existing)
        return existing - 1u;
    const KirVtable *vt = &cx->kp->vtables.items[vt_id];
    /* Pre-emit any included sub-vtables first so we know their offsets. */
    uint32_t sub_offs[32];
    for (uint32_t i = 0; i < vt->nslots && i < 32; i++) {
        const KirSlot *sl = &cx->kp->slots.items[vt->first_slot + i];
        if (sl->kind == KSL_TABLE)
            sub_offs[i] = get_or_emit_vtable(cx, sl->id);
        else
            sub_offs[i] = 0;
    }
    add_data_align(cx, 8);
    uint32_t off = cx->lp->data.len;
    u32map_put(&cx->c->arena, &cx->vtable_off, vt_id, off + 1u);
    for (uint32_t i = 0; i < vt->nslots; i++) {
        const KirSlot *sl = &cx->kp->slots.items[vt->first_slot + i];
        if (sl->kind == KSL_TABLE) {
            add_data_sec_ptr(cx, false, sub_offs[i]);
        } else if (sl->kind == KSL_METHOD) {
            add_data_sym(cx, get_or_emit_vt_method(cx, sl->id));
        } else if (sl->kind == KSL_FORMAT) {
            add_data_sym(cx, get_or_emit_fmt(cx, sl->id));
        } else {
            add_data_sym(cx, NULL);
        }
    }
    return off;
}

static LirVReg emit_vt_walk(LowerCx *cx, LirVReg vt_ptr, uint32_t node_id)
{
    if (node_id == 0)
        return vt_ptr;
    const KirVtNode *nd = &cx->kp->vtnodes.items[node_id];
    LirVReg cur = emit_vt_walk(cx, vt_ptr, nd->first);
    LirVReg sub = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sub,
                             .a = emit_add_off(cx, cur, (uint64_t)nd->idx * 8u) });
    return emit_vt_walk(cx, sub, nd->rest);
}

static uint32_t vt_walk_static(const KirProgram *kp, uint32_t vt_id, uint32_t node_id)
{
    if (node_id == 0 || vt_id == 0 || vt_id >= kp->vtables.len)
        return vt_id;
    const KirVtNode *nd = &kp->vtnodes.items[node_id];
    uint32_t cur = vt_walk_static(kp, vt_id, nd->first);
    if (cur == 0 || cur >= kp->vtables.len)
        return 0;
    const KirVtable *vt = &kp->vtables.items[cur];
    if (nd->idx >= vt->nslots)
        return 0;
    const KirSlot *sl = &kp->slots.items[vt->first_slot + nd->idx];
    if (sl->kind != KSL_TABLE)
        return 0;
    return vt_walk_static(kp, sl->id, nd->rest);
}

/* Whole-program devirtualization: if every live vtable for `dyn_ty`'s interface
 * resolves `(node_id, slot_idx)` to the exact same concrete `InstId`, return it. */
static InstId devirtualize_dyn_call(LowerCx *cx, TypeId dyn_ty, uint32_t node_id, uint32_t slot_idx)
{
    TypeId u = type_underlying(cx->c, dyn_ty);
    if (type_kind(cx->c, u) == TY_SHARED)
        u = type_underlying(cx->c, type_elem(cx->c, u));
    if (type_kind(cx->c, u) != TY_DYN)
        return 0;
    TypeId iface_ty = type_elem(cx->c, u);
    InstId found = 0;
    for (uint32_t vt_id = 1; vt_id < cx->kp->vtables.len; vt_id++) {
        if (cx->kp->vtables.items[vt_id].iface != iface_ty)
            continue;
        uint32_t tvt_id = vt_walk_static(cx->kp, vt_id, node_id);
        if (tvt_id == 0 || tvt_id >= cx->kp->vtables.len)
            return 0;
        const KirVtable *tvt = &cx->kp->vtables.items[tvt_id];
        if (slot_idx >= tvt->nslots)
            return 0;
        const KirSlot *sl = &cx->kp->slots.items[tvt->first_slot + slot_idx];
        if (sl->kind != KSL_METHOD || !find_body(cx->kp, sl->id))
            return 0;
        if (found == 0)
            found = sl->id;
        else if (found != sl->id)
            return 0;
    }
    return found;
}

static void write_const_into_data(LowerCx *cx, uint32_t off, TypeId ty, const ConstValue *cv)
{
    TypeId u = type_underlying(cx->c, ty);
    TypeKind k = type_kind(cx->c, u);
    if (cv->kind == CV_INT || cv->kind == CV_BOOL || cv->kind == CV_CHAR) {
        unsigned __int128 v = cv->neg ? -cv->mag : cv->mag;
        uint64_t sz = 0, al = 1;
        type_layout(cx->c, u, &sz, &al);
        for (uint64_t i = 0; i < sz && i < sizeof v; i++)
            cx->lp->data.items[off + i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
        return;
    }
    if (cv->kind == CV_FLOAT) {
        if (k == TY_F16 || k == TY_BF16) {
            uint16_t b = half_bits_f64(cv->f, k == TY_F16);
            cx->lp->data.items[off] = (uint8_t)(b & 0xFFu);
            cx->lp->data.items[off + 1] = (uint8_t)((b >> 8) & 0xFFu);
            return;
        }
        LirType flt = (k == TY_F32) ? LT_F32 : LT_F64;
        uint64_t b = float_bits(cv->f, flt);
        uint32_t n = (k == TY_F32) ? 4 : 8;
        for (uint32_t i = 0; i < n; i++)
            cx->lp->data.items[off + i] = (uint8_t)((b >> (i * 8)) & 0xFFu);
        return;
    }
    if (cv->kind == CV_STR && (k == TY_STR || k == TY_SLICE)) {
        const char *s = sym_text(&cx->c->names, cv->str);
        uint64_t slen = sym_len(&cx->c->names, cv->str);
        uint64_t roff = add_rodata(cx, s, (size_t)slen, true);
        vec_push(&cx->c->arena, &cx->lp->data_relocs, ((LirDataReloc){
            .offset = off, .symbol = NULL, .addend = (int64_t)roff, .is_rodata = true, .is_data = false,
        }));
        for (uint32_t i = 0; i < 8; i++) {
            cx->lp->data.items[off + i] = (uint8_t)((roff >> (i * 8)) & 0xFFu);
            cx->lp->data.items[off + 8 + i] = (uint8_t)((slen >> (i * 8)) & 0xFFu);
        }
        return;
    }
    if (cv->kind == CV_AGGREGATE && cv->nelems == 0 && k == TY_ENUM) {
        uint64_t v = (uint64_t)cv->mag;
        uint64_t sz = 0, al = 1;
        type_layout(cx->c, u, &sz, &al);
        for (uint64_t i = 0; i < sz && i < 8; i++)
            cx->lp->data.items[off + i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
        return;
    }
    if (cv->kind == CV_AGGREGATE && cv->elems) {
        if (k == TY_ARRAY) {
            TypeId ety = type_elem(cx->c, u);
            uint64_t esz = 0, eal = 1;
            if (type_layout(cx->c, ety, &esz, &eal)) {
                for (uint32_t i = 0; i < cv->nelems; i++)
                    write_const_into_data(cx, off + (uint32_t)(i * esz), ety, &cv->elems[i]);
            }
        } else if (k == TY_STRUCT || k == TY_TUPLE) {
            for (uint32_t i = 0; i < cv->nelems; i++) {
                uint64_t foff = 0; TypeId fty = 0;
                bool ok = (k == TY_STRUCT)
                    ? type_struct_field_offset(cx->c, u, i, &foff, &fty)
                    : type_tuple_elem_offset(cx->c, u, i, &foff, &fty);
                if (ok)
                    write_const_into_data(cx, off + (uint32_t)foff, fty, &cv->elems[i]);
            }
        }
    }
}

static LirVReg lower_place_addr_ex(LowerCx *cx, const KirPlace *p, TypeId *out_ty,
                                   bool stop_at_box, bool *out_boxed, bool *out_errbox)
{
    if (out_boxed) *out_boxed = false;
    if (out_errbox) *out_errbox = false;
    TypeId cur_ty = 0;
    LirVReg addr = 0;
    if (p->base_kind == KB_GLOBAL) {
        uint32_t goff = u32map_lookup(&cx->global_off, p->base);
        if (!goff) {
            lower_fail(cx, "unallocated module global");
            return 0;
        }
        const Decl *decl = decl_get(cx->c, p->base);
        cur_ty = decl->type;
        if (decl->kind == DK_TASK_LOCAL) {
            LirVReg args[] = { emit_data_addr(cx, 0), emit_const(cx, LT_I64, cx->task_local_size),
                               emit_const(cx, LT_I64, cx->task_local_align) };
            uint8_t tys[] = { LT_PTR, LT_I64, LT_I64 };
            LirVReg block = new_vreg(cx);
            emit_call(cx, LT_PTR, block, "bhop_native_task_locals", args, tys, 3);
            LirBlock *bb = &cx->lf->blocks.items[cx->cur_bb];
            bb->insts.items[bb->insts.len - 1].cond = LCF_TASK_LOCAL_BASE;
            addr = emit_add_off(cx, block, goff - 1u);
        } else {
            addr = emit_data_addr(cx, goff - 1u);
        }
    } else {
        LocalId lid = p->base;
        if (lid >= cx->kb->locals.len) {
            lower_fail(cx, "void or invalid local place");
            return 0;
        }
        if (cx->local_slot[lid] == UINT32_MAX) {
            /* Zero-sized local (e.g. empty struct or void) whose address is taken: give it an 8B dummy slot. */
            LirSlotId sid = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            cx->local_slot[lid] = sid;
        }
        const KirLocal *kl = &cx->kb->locals.items[lid];
        cur_ty = kl->type;
        if (p->nproj > 0 && cx->kb->projs.items[p->first_proj].kind == KP_INDEX &&
            cx->param_slice_ptr_slot && cx->param_slice_ptr_slot[lid] != UINT32_MAX) {
            const KirProj *pr0 = &cx->kb->projs.items[p->first_proj];
            TypeId u0 = type_underlying(cx->c, cur_ty);
            TypeId elem_ty = (type_kind(cx->c, u0) == TY_STR) ? TY_U8 : type_elem(cx->c, u0);
            uint64_t esz = 0, eal = 1;
            if (!type_layout(cx->c, elem_ty, &esz, &eal)) {
                lower_fail(cx, "index element layout");
                return 0;
            }
            LirVReg idx_addr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = idx_addr,
                                     .slot = cx->local_slot[pr0->a] });
            LirVReg idx = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = idx, .a = idx_addr });
            LirVReg ps = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ps,
                                     .slot = cx->param_slice_ptr_slot[lid] });
            LirVReg sptr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sptr, .a = ps });
            LirVReg byte_off = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = byte_off,
                                     .a = idx, .b = emit_const(cx, LT_I64, esz) });
            addr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = addr, .a = sptr, .b = byte_off });
            cur_ty = elem_ty;
            goto proj_loop_from_1;
        }
        addr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = addr,
                                 .slot = cx->local_slot[lid], .imm = 0 });
        if (cx->param_is_ro_ptr && cx->param_is_ro_ptr[lid]) {
            LirVReg ptr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = addr });
            addr = ptr;
        }
    }

    uint32_t start_proj = 0;
    if (0) {
proj_loop_from_1:
        start_proj = 1;
    }
    for (uint32_t i = start_proj; i < p->nproj; i++) {
        const KirProj *pr = &cx->kb->projs.items[p->first_proj + i];
        TypeId u = type_underlying(cx->c, cur_ty);
        switch (pr->kind) {
        case KP_DEREF: {
            LirVReg ptr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = addr });
            addr = ptr;
            TypeKind uk = type_kind(cx->c, u);
            if (uk == TY_BORROW || uk == TY_PTR || uk == TY_SHARED)
                cur_ty = type_elem(cx->c, u);
            break;
        }
        case KP_FIELD: {
            uint64_t off = 0;
            TypeId fty = 0;
            bool is_ind = false;
            if (type_kind(cx->c, u) == TY_PAYLOAD) {
                if (!type_variant_field_offset(cx->c, u, 0, pr->a, &off, &fty)) {
                    lower_fail(cx, "payload field projection");
                    return 0;
                }
                const Type *ty = type_get(cx->c, u);
                const Variant *var = decl_variant(cx->c, ty->a, (uint32_t)ty->n);
                is_ind = cx->c->prog->fields.items[var->first_field + pr->a].indirect;
            } else if (type_kind(cx->c, u) == TY_UNION) {
                fty = decl_field(cx->c, type_decl(cx->c, u), pr->a)->type;
            } else if (type_kind(cx->c, u) == TY_RANGE) {
                if (!type_range_field_offset(cx->c, u, pr->a, &off, &fty)) {
                    lower_fail(cx, "range field projection");
                    return 0;
                }
            } else if (!type_struct_field_offset(cx->c, cur_ty, pr->a, &off, &fty)) {
                lower_fail(cx, "non-struct field projection");
                return 0;
            }
            addr = emit_add_off(cx, addr, off);
            if (is_ind) {
                if (stop_at_box && i + 1 == p->nproj) {
                    if (out_boxed) *out_boxed = true;
                } else {
                    LirVReg bp = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = bp, .a = addr });
                    addr = bp;
                }
            }
            cur_ty = fty;
            break;
        }
        case KP_TUPLE: {
            uint64_t off = 0;
            TypeId ety = 0;
            if (!type_tuple_elem_offset(cx->c, cur_ty, pr->a, &off, &ety)) {
                lower_fail(cx, "tuple element projection");
                return 0;
            }
            addr = emit_add_off(cx, addr, off);
            cur_ty = ety;
            break;
        }
        case KP_INDEX: {
            /* Load index from KirLocal pr->a (usize). */
            LirVReg idx_addr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = idx_addr,
                                     .slot = cx->local_slot[pr->a] });
            LirVReg idx = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = idx, .a = idx_addr });

            TypeId elem_ty = 0;
            if (type_kind(cx->c, u) == TY_ARRAY || type_kind(cx->c, u) == TY_VECTOR) {
                elem_ty = type_elem(cx->c, u);
            } else if (type_kind(cx->c, u) == TY_MATRIX) {
                elem_ty = type_vector(cx->c, type_elem(cx->c, u), (uint32_t)(type_get(cx->c, u)->n & 0xFFu));
            } else if (type_kind(cx->c, u) == TY_SLICE || type_kind(cx->c, u) == TY_BUF || type_kind(cx->c, u) == TY_VIEW) {
                elem_ty = type_elem(cx->c, u);
                LirVReg ptr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = addr });
                addr = ptr;
            } else if (type_kind(cx->c, u) == TY_STR) {
                elem_ty = TY_U8;
                LirVReg ptr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = addr });
                addr = ptr;
            } else {
                lower_fail(cx, "index on unsupported sequence type");
                return 0;
            }
            uint64_t esz = 0, eal = 1;
            if (!type_layout(cx->c, elem_ty, &esz, &eal)) {
                lower_fail(cx, "index element layout");
                return 0;
            }
            LirVReg c_esz = emit_const(cx, LT_I64, esz);
            LirVReg byte_off = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = byte_off, .a = idx, .b = c_esz });
            LirVReg next = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = next, .a = addr, .b = byte_off });
            addr = next;
            cur_ty = elem_ty;
            break;
        }
        case KP_PAYLOAD: {
            uint64_t poff = 0;
            if (!type_enum_layout(cx->c, u, NULL, &poff)) {
                lower_fail(cx, "enum payload layout");
                return 0;
            }
            addr = emit_add_off(cx, addr, poff);
            cur_ty = type_payload(cx->c, type_get(cx->c, u)->a, pr->a);
            break;
        }
        case KP_VARIANT_FIELD: {
            uint64_t poff = 0, foff = 0;
            TypeId fty = 0;
            if (!type_enum_layout(cx->c, u, NULL, &poff) ||
                !type_variant_field_offset(cx->c, u, pr->a, pr->b, &foff, &fty)) {
                lower_fail(cx, "enum variant field layout");
                return 0;
            }
            addr = emit_add_off(cx, addr, poff + foff);
            const Variant *var = decl_variant(cx->c, type_get(cx->c, u)->a, pr->a);
            if (cx->c->prog->fields.items[var->first_field + pr->b].indirect) {
                if (stop_at_box && i + 1 == p->nproj) {
                    if (out_boxed) *out_boxed = true;
                } else {
                    LirVReg bp = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = bp, .a = addr });
                    addr = bp;
                }
            }
            cur_ty = fty;
            break;
        }
        case KP_OPT_VALUE: {
            if (!type_opt_niche(cx->c, u)) {
                uint64_t voff = 0;
                if (!type_opt_layout(cx->c, u, &voff)) {
                    lower_fail(cx, "optional value layout");
                    return 0;
                }
                addr = emit_add_off(cx, addr, voff);
            }
            cur_ty = type_elem(cx->c, u);
            break;
        }
        case KP_ERR_VALUE: {
            uint64_t poff = 0;
            if (!type_err_layout(cx->c, u, &poff)) {
                lower_fail(cx, "error union value layout");
                return 0;
            }
            addr = emit_add_off(cx, addr, poff);
            cur_ty = type_elem(cx->c, u);
            break;
        }
        case KP_ERR_ERROR: {
            uint64_t poff = 0;
            if (!type_err_layout(cx->c, u, &poff)) {
                lower_fail(cx, "error union error layout");
                return 0;
            }
            addr = emit_add_off(cx, addr, poff);
            cur_ty = type_err(cx->c, u);
            if (type_error_boxed(cx->c, cur_ty)) {
                if (stop_at_box && i + 1 == p->nproj) {
                    if (out_errbox) *out_errbox = true;
                } else {
                    LirVReg bp = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = bp, .a = addr });
                    addr = bp;
                }
            }
            break;
        }
        case KP_LANE: {
            TypeId ety = type_elem(cx->c, u);
            uint64_t esz = 0, eal = 1;
            if (!type_layout(cx->c, ety, &esz, &eal)) {
                lower_fail(cx, "lane element layout");
                return 0;
            }
            addr = emit_add_off(cx, addr, (uint64_t)pr->a * esz);
            cur_ty = ety;
            break;
        }
        default:
            lower_fail(cx, "complex place projection");
            return 0;
        }
    }
    if (out_ty)
        *out_ty = p->type ? p->type : cur_ty;
    return addr;
}

LirVReg lower_place_addr(LowerCx *cx, const KirPlace *p, TypeId *out_ty)
{
    return lower_place_addr_ex(cx, p, out_ty, false, NULL, NULL);
}

LirVReg lower_operand_scalar(LowerCx *cx, const KirOperand *op)
{
    LirType lt = scalar_lir_type(cx->c, op->type);
    if (lt == LT_VOID) {
        char msg[128];
        snprintf(msg, sizeof msg, "non-scalar operand (%s) where scalar expected", type_name(cx->c, op->type));
        lower_fail(cx, msg);
        return 0;
    }
    switch (op->kind) {
    case KO_CONST: {
        const ConstValue *cv = &cx->kb->consts.items[op->konst];
        if (cv->kind == CV_INT || cv->kind == CV_BOOL || cv->kind == CV_CHAR)
            return emit_const(cx, lt, const_to_u64(cv));
        if (cv->kind == CV_FLOAT) {
            TypeKind fk = type_kind(cx->c, type_underlying(cx->c, op->type));
            if (fk == TY_F16 || fk == TY_BF16)
                return emit_const(cx, LT_I16, half_bits_f64(cv->f, fk == TY_F16));
            return emit_const(cx, lt, float_bits(cv->f, lt));
        }
        if (cv->kind == CV_STR && lt == LT_PTR) {
            const char *s = sym_text(&cx->c->names, cv->str);
            uint64_t off = add_rodata(cx, s, sym_len(&cx->c->names, cv->str), true);
            return emit_rodata_addr(cx, off);
        }
        if (cv->kind == CV_AGGREGATE && cv->nelems == 0 &&
            type_kind(cx->c, type_underlying(cx->c, op->type)) == TY_ENUM)
            return emit_const(cx, lt, (uint64_t)cv->mag);
        if (cv->kind == CV_NONE || (cv->kind == CV_AGGREGATE && cv->nelems == 0))
            return emit_const(cx, lt, 0);
        char msg[128];
        snprintf(msg, sizeof msg, "unsupported scalar constant kind=%u ty=%s", (unsigned)cv->kind, type_name(cx->c, op->type));
        lower_fail(cx, msg);
        return 0;
    }
    case KO_COPY:
    case KO_MOVE: {
        LirVReg addr = lower_place_addr(cx, &op->place, NULL);
        if (cx->failed) return 0;
        LirVReg val = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = val, .a = addr });
        return val;
    }
    default:
        lower_fail(cx, "unsupported operand kind");
        return 0;
    }
}

/* Recursively stores a ConstValue into memory at `dst_addr`. */
static void store_const_into(LowerCx *cx, LirVReg dst_addr, TypeId dst_ty, const ConstValue *cv)
{
    LirType lt = scalar_lir_type(cx->c, dst_ty);
    if (lt != LT_VOID) {
        LirVReg v = 0;
        if (cv->kind == CV_INT || cv->kind == CV_BOOL || cv->kind == CV_CHAR)
            v = emit_const(cx, lt, const_to_u64(cv));
        else if (cv->kind == CV_FLOAT) {
            TypeKind fk = type_kind(cx->c, type_underlying(cx->c, dst_ty));
            if (fk == TY_F16 || fk == TY_BF16)
                v = emit_const(cx, LT_I16, half_bits_f64(cv->f, fk == TY_F16));
            else
                v = emit_const(cx, lt, float_bits(cv->f, lt));
        }
        else if (cv->kind == CV_STR && lt == LT_PTR) {
            const char *s = sym_text(&cx->c->names, cv->str);
            uint64_t off = add_rodata(cx, s, sym_len(&cx->c->names, cv->str), true);
            v = emit_rodata_addr(cx, off);
        } else if (cv->kind == CV_AGGREGATE && cv->nelems == 0 &&
                   type_kind(cx->c, type_underlying(cx->c, dst_ty)) == TY_ENUM) {
            v = emit_const(cx, lt, (uint64_t)cv->mag);
        } else if (cv->kind == CV_NONE || (cv->kind == CV_AGGREGATE && cv->nelems == 0))
            v = emit_const(cx, lt, 0);
        else {
            lower_fail(cx, "unsupported scalar constant in aggregate");
            return;
        }
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)lt, .a = dst_addr, .b = v });
        return;
    }
    uint64_t sz = 0, al = 1;
    if (!type_layout(cx->c, dst_ty, &sz, &al) || sz == 0)
        return;
    TypeId du = type_underlying(cx->c, dst_ty);
    TypeKind dk = type_kind(cx->c, du);
    if (cv->kind == CV_STR && (dk == TY_STR || dk == TY_SLICE)) {
        const char *s = sym_text(&cx->c->names, cv->str);
        size_t slen = sym_len(&cx->c->names, cv->str);
        uint64_t off = add_rodata(cx, s, slen, true);
        LirVReg ptr = emit_rodata_addr(cx, off);
        LirVReg len_v = emit_const(cx, LT_I64, (uint64_t)slen);
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = dst_addr, .b = ptr });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, dst_addr, 8), .b = len_v });
        if (dk == TY_STR) {
            LirVReg null_v = emit_const(cx, LT_PTR, 0);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, dst_addr, 16), .b = null_v });
        }
        return;
    }
    if (cv->kind == CV_INT && (dk == TY_I128 || dk == TY_U128)) {
        unsigned __int128 v = cv->mag;
        if (cv->neg) v = -v;
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = dst_addr,
                                 .b = emit_const(cx, LT_I64, (uint64_t)v) });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, dst_addr, 8),
                                 .b = emit_const(cx, LT_I64, (uint64_t)(v >> 64)) });
        return;
    }
    if (cv->kind == CV_AGGREGATE && cv->nelems == 0 && dk == TY_ENUM) {
        TypeId tag_ty = 0; uint64_t poff = 0;
        if (type_enum_layout(cx->c, du, &tag_ty, &poff)) {
            emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = dst_addr, .imm = sz });
            LirType tlt = scalar_lir_type(cx->c, tag_ty);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)tlt, .a = dst_addr,
                                     .b = emit_const(cx, tlt, (uint64_t)cv->mag) });
            return;
        }
    }
    if (cv->kind == CV_NONE || (cv->kind == CV_AGGREGATE && cv->nelems == 0)) {
        emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = dst_addr, .imm = sz });
        return;
    }
    if (cv->kind == CV_AGGREGATE && cv->elems) {
        if (dk == TY_ARRAY || dk == TY_VECTOR) {
            TypeId ety = type_elem(cx->c, du);
            uint64_t esz = 0, eal = 1;
            if (type_layout(cx->c, ety, &esz, &eal)) {
                for (uint32_t i = 0; i < cv->nelems && !cx->failed; i++)
                    store_const_into(cx, emit_add_off(cx, dst_addr, (uint64_t)i * esz), ety, &cv->elems[i]);
                return;
            }
        } else if (dk == TY_STRUCT || dk == TY_TUPLE) {
            emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = dst_addr, .imm = sz });
            for (uint32_t i = 0; i < cv->nelems && !cx->failed; i++) {
                uint64_t foff = 0; TypeId fty = 0;
                bool ok = (dk == TY_STRUCT)
                    ? type_struct_field_offset(cx->c, du, i, &foff, &fty)
                    : type_tuple_elem_offset(cx->c, du, i, &foff, &fty);
                if (ok)
                    store_const_into(cx, emit_add_off(cx, dst_addr, foff), fty, &cv->elems[i]);
            }
            return;
        } else if (dk == TY_OPTIONAL) {
            if (type_opt_niche(cx->c, du)) {
                emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = dst_addr, .imm = sz });
                store_const_into(cx, dst_addr, type_elem(cx->c, du), &cv->elems[0]);
                return;
            }
            uint64_t voff = 0;
            if (type_opt_layout(cx->c, du, &voff)) {
                emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = dst_addr, .imm = sz });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = dst_addr, .b = emit_const(cx, LT_I8, 1) });
                store_const_into(cx, emit_add_off(cx, dst_addr, voff), type_elem(cx->c, du), &cv->elems[0]);
                return;
            }
        } else if (dk == TY_MATRIX || dk == TY_COMPLEX) {
            TypeId ety = (dk == TY_MATRIX)
                ? type_vector(cx->c, type_elem(cx->c, du), type_get(cx->c, du)->n & 0xFFu)
                : type_elem(cx->c, du);
            uint64_t esz = 0, eal = 1;
            if (type_layout(cx->c, ety, &esz, &eal)) {
                emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = dst_addr, .imm = sz });
                for (uint32_t i = 0; i < cv->nelems && !cx->failed; i++)
                    store_const_into(cx, emit_add_off(cx, dst_addr, (uint64_t)i * esz), ety, &cv->elems[i]);
                return;
            }
        } else if (dk == TY_ENUM) {
            TypeId tag_ty = 0; uint64_t poff = 0;
            if (type_enum_layout(cx->c, du, &tag_ty, &poff)) {
                emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = dst_addr, .imm = sz });
                LirType tlt = scalar_lir_type(cx->c, tag_ty);
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)tlt, .a = dst_addr,
                                         .b = emit_const(cx, tlt, (uint64_t)cv->mag) });
                for (uint32_t i = 0; i < cv->nelems && !cx->failed; i++) {
                    uint64_t foff = 0; TypeId fty = 0;
                    if (type_variant_field_offset(cx->c, du, (uint32_t)cv->mag, i, &foff, &fty))
                        store_const_into(cx, emit_add_off(cx, dst_addr, poff + foff), fty, &cv->elems[i]);
                }
                return;
            }
        }
    }
    char msg[160];
    snprintf(msg, sizeof msg, "unsupported aggregate operand store (cv=%u ty=%s dk=%u)",
             (unsigned)cv->kind, type_name(cx->c, dst_ty), (unsigned)dk);
    lower_fail(cx, msg);
}

/* Stores any operand (scalar or aggregate) into memory at `dst_addr`. */
void store_operand_into(LowerCx *cx, LirVReg dst_addr, TypeId dst_ty, const KirOperand *op)
{
    LirType lt = scalar_lir_type(cx->c, dst_ty);
    if (lt != LT_VOID) {
        LirVReg v = lower_operand_scalar(cx, op);
        if (cx->failed) return;
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)lt, .a = dst_addr, .b = v });
        return;
    }
    uint64_t sz = 0, al = 1;
    if (!type_layout(cx->c, dst_ty, &sz, &al) || sz == 0)
        return;
    if (op->kind == KO_COPY || op->kind == KO_MOVE) {
        LirVReg saddr = lower_place_addr(cx, &op->place, NULL);
        if (cx->failed) return;
        TypeId du = type_underlying(cx->c, dst_ty);
        if (type_kind(cx->c, du) == TY_VECTOR && sz == 16) {
            LirType elt = scalar_lir_type(cx->c, type_elem(cx->c, du));
            if (elt == LT_F32 || elt == LT_F64 || elt == LT_I32) {
                LirVReg v = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = v, .a = saddr });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_V128, .a = dst_addr, .b = v });
                return;
            }
        }
        emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = dst_addr, .b = saddr, .imm = sz });
        return;
    }
    if (op->kind == KO_CONST) {
        store_const_into(cx, dst_addr, dst_ty, &cx->kb->consts.items[op->konst]);
        return;
    }
    char msg[160];
    snprintf(msg, sizeof msg, "unsupported aggregate operand store (op=%u ty=%s)",
             (unsigned)op->kind, type_name(cx->c, dst_ty));
    lower_fail(cx, msg);
}

static LirVReg materialize_agg_addr(LowerCx *cx, const KirOperand *op)
{
    if (op->kind == KO_COPY || op->kind == KO_MOVE)
        return lower_place_addr(cx, &op->place, NULL);
    uint64_t sz = 0, al = 1;
    type_layout(cx->c, op->type, &sz, &al);
    LirSlotId ts = cx->lf->slots.len;
    vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){
        .size = (uint32_t)(sz ? sz : 1), .align = (uint32_t)(al ? al : 1), .offset = 0,
    }));
    LirVReg addr = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = addr, .slot = ts });
    store_operand_into(cx, addr, op->type, op);
    return addr;
}

static LirVReg emit_simd_eq(LowerCx *cx, TypeId ty, LirVReg pa, LirVReg pb)
{
    TypeId u = type_underlying(cx->c, ty);
    TypeKind k = type_kind(cx->c, u);
    if (k == TY_MATRIX) {
        uint32_t rows = (uint32_t)(type_get(cx->c, u)->n & 0xFFu);
        uint32_t cols = (uint32_t)(type_get(cx->c, u)->n >> 8);
        TypeId col_ty = type_vector(cx->c, type_elem(cx->c, u), rows);
        uint64_t csz = 0, cal = 1;
        type_layout(cx->c, col_ty, &csz, &cal);
        LirVReg acc = emit_const(cx, LT_I8, 1);
        for (uint32_t c = 0; c < cols; c++) {
            LirVReg ceq = emit_simd_eq(cx, col_ty, emit_add_off(cx, pa, (uint64_t)c * csz),
                                       emit_add_off(cx, pb, (uint64_t)c * csz));
            LirVReg next = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I8, .dst = next, .a = acc, .b = ceq });
            acc = next;
        }
        return acc;
    }
    TypeId ety = type_elem(cx->c, u);
    uint64_t n = (k == TY_COMPLEX) ? 2u : type_get(cx->c, u)->n;
    uint64_t esz = 0, eal = 1;
    type_layout(cx->c, ety, &esz, &eal);
    LirType elt = scalar_lir_type(cx->c, ety);
    bool flt = is_float_lir(elt);
    bool half = is_half_type(cx->c, ety);
    LirVReg acc = emit_const(cx, LT_I8, 1);
    for (uint64_t i = 0; i < n; i++) {
        LirVReg a = new_vreg(cx), b = new_vreg(cx), eq = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = a, .a = emit_add_off(cx, pa, i * esz) });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = b, .a = emit_add_off(cx, pb, i * esz) });
        if (half) {
            uint8_t widen = (type_kind(cx->c, type_underlying(cx->c, ety)) == TY_F16)
                ? LI_F16_TO_F32 : LI_BF16_TO_F32;
            LirVReg af = new_vreg(cx), bf = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = widen, .ty = LT_F32, .dst = af, .a = a });
            emit_inst(cx, (LirInst){ .op = widen, .ty = LT_F32, .dst = bf, .a = b });
            emit_inst(cx, (LirInst){ .op = LI_FCMP, .ty = LT_I8, .src_ty = LT_F32, .cond = LC_EQ,
                                     .dst = eq, .a = af, .b = bf });
        } else {
            emit_inst(cx, (LirInst){ .op = flt ? LI_FCMP : LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)elt,
                                     .cond = LC_EQ, .dst = eq, .a = a, .b = b });
        }
        LirVReg next = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I8, .dst = next, .a = acc, .b = eq });
        acc = next;
    }
    return acc;
}

static bool is_wide_integer(TypeId t)
{
    return t == TY_I128 || t == TY_U128;
}

static LirVReg wide_operand_addr(LowerCx *cx, const KirOperand *op)
{
    if (op->kind == KO_COPY || op->kind == KO_MOVE)
        return lower_place_addr(cx, &op->place, NULL);
    LirSlotId slot = cx->lf->slots.len;
    vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 16, .align = 16 }));
    LirVReg addr = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = addr, .slot = slot });
    store_operand_into(cx, addr, op->type, op);
    return addr;
}

typedef struct WideInt {
    LirVReg lo, hi;
} WideInt;

static WideInt load_wide_int(LowerCx *cx, LirVReg addr)
{
    WideInt value = { new_vreg(cx), new_vreg(cx) };
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = value.lo, .a = addr });
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = value.hi, .a = emit_add_off(cx, addr, 8) });
    return value;
}

static WideInt const_wide_int(LowerCx *cx, unsigned __int128 value)
{
    return (WideInt){ emit_const(cx, LT_I64, (uint64_t)value), emit_const(cx, LT_I64, (uint64_t)(value >> 64)) };
}

static LirVReg compare_i64(LowerCx *cx, LirCond cond, LirVReg a, LirVReg b)
{
    LirVReg dst = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64,
                             .cond = (uint8_t)cond, .dst = dst, .a = a, .b = b });
    return dst;
}

static LirVReg combine_bool(LowerCx *cx, LirOp op, LirVReg a, LirVReg b)
{
    LirVReg dst = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = (uint8_t)op, .ty = LT_I8, .dst = dst, .a = a, .b = b });
    return dst;
}

static LirVReg compare_wide_int(LowerCx *cx, BinaryOp op, bool is_signed, WideInt a, WideInt b)
{
    if (op == BOP_EQ || op == BOP_NE) {
        LirCond cond = op == BOP_EQ ? LC_EQ : LC_NE;
        LirVReg hi = compare_i64(cx, cond, a.hi, b.hi);
        LirVReg lo = compare_i64(cx, cond, a.lo, b.lo);
        return combine_bool(cx, op == BOP_EQ ? LI_AND : LI_OR, hi, lo);
    }
    if (op == BOP_GT || op == BOP_GE) {
        WideInt tmp = a;
        a = b;
        b = tmp;
    }
    /* Only the high word carries the sign. The low word breaks ties. */
    LirVReg hi_lt = compare_i64(cx, is_signed ? LC_SLT : LC_ULT, a.hi, b.hi);
    LirVReg hi_eq = compare_i64(cx, LC_EQ, a.hi, b.hi);
    LirVReg lo = compare_i64(cx, op == BOP_LT || op == BOP_GT ? LC_ULT : LC_ULE, a.lo, b.lo);
    return combine_bool(cx, LI_OR, hi_lt, combine_bool(cx, LI_AND, hi_eq, lo));
}

static LirVReg emit_select(LowerCx *cx, LirType ty, LirVReg cond, LirVReg tval, LirVReg fval)
{
    uint32_t first = cx->lf->call_args.len;
    vec_push(&cx->c->arena, &cx->lf->call_args, cond);
    vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)LT_I8);
    LirVReg dst = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SELECT, .ty = (uint8_t)ty, .dst = dst, .a = tval, .b = fval,
                             .first_arg = first, .nargs = 1 });
    return dst;
}

void emit_panic_if_false(LowerCx *cx, LirVReg ok, Span span, const char *kind, const char *msg)
{
    LirBlockId good = new_block(cx), bad = new_block(cx);
    cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_BR, .val = ok, .target = good, .other = bad };
    cx->cur_bb = bad;
    LirVReg args[5] = {
        emit_rodata_addr(cx, add_rodata(cx, kind, strlen(kind), true)),
        emit_rodata_addr(cx, add_rodata(cx, msg, strlen(msg), true)),
    };
    emit_panic_site(cx, span, args + 2);
    const uint8_t types[] = { LT_PTR, LT_PTR, LT_PTR, LT_I32, LT_I32 };
    emit_call(cx, LT_VOID, 0, "bhop_panic", args, types, 5);
    emit_inst(cx, (LirInst){ .op = LI_TRAP });
    cx->lf->blocks.items[bad].term = (LirTerm){ .kind = LTERM_UNREACHABLE };
    cx->cur_bb = good;
}

LirVReg emit_shift_check(LowerCx *cx, LirVReg b, TypeId b_ty, LirType op_lt, bool checked, Span span)
{
    LirType b_lt = scalar_lir_type(cx->c, b_ty);
    uint64_t bits = lir_type_bits(op_lt);
    if (checked) {
        LirVReg ok = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)b_lt, .cond = LC_ULT,
                                 .dst = ok, .a = b, .b = emit_const(cx, b_lt, bits) });
        emit_panic_if_false(cx, ok, span, "shift-out-of-range", "shift amount out of range");
    }
    if (b_lt != op_lt) {
        LirVReg conv = new_vreg(cx);
        emit_inst(cx, (LirInst){
            .op = lir_type_bits(b_lt) < bits ? LI_ZEXT : LI_TRUNC,
            .ty = (uint8_t)op_lt, .src_ty = (uint8_t)b_lt, .dst = conv, .a = b,
        });
        return conv;
    }
    return b;
}

static void check_cast(LowerCx *cx, LirVReg ok, Span span, const char *msg)
{
    emit_panic_if_false(cx, ok, span, "conversion-out-of-range", msg);
}

static LirVReg compare_integer_constant(LowerCx *cx, LirType ty, LirVReg v,
                                        LirCond cond, uint64_t constant)
{
    LirVReg literal = emit_const(cx, ty, constant), result = new_vreg(cx);
    emit_inst(cx, (LirInst){.op = LI_ICMP, .src_ty = ty, .ty = LT_I8, .cond = cond,
                            .a = v, .b = literal, .dst = result});
    return result;
}

/* Intersect the representable ranges before emitting a runtime check.
 * In source width, unsigned (x - low) <= high - low also accepts exactly
 * the signed interval when it crosses zero. */
static void check_scalar_cast_ex(LowerCx *cx, LirVReg v, TypeId from, TypeId to,
                                 LirType src, LirType dst, Span span, LirVReg *out_ok)
{
    if (out_ok) *out_ok = emit_const(cx, LT_I8, 1);
    if (from == to) return;
    TypeId src_enum = type_c_enum_int(cx->c, from), dst_enum = type_c_enum_int(cx->c, to);
    TypeId src_int = src_enum ? src_enum : from, dst_int = dst_enum ? dst_enum : to;
    if ((!type_is_integer(src_int) && from != TY_BOOL && from != TY_CHAR) ||
        (!type_is_integer(dst_int) && to != TY_CHAR)) return;
    bool ss = is_signed_type(cx->c, src_int), ds = is_signed_type(cx->c, dst_int);
    unsigned sb = lir_type_bits(src), db = lir_type_bits(dst);
    __int128 srange = (__int128)1 << (sb - ss), drange = (__int128)1 << (db - ds);
    __int128 smin = ss ? -srange : 0, smax = srange - 1;
    if (from == TY_BOOL) smax = 1;
    if (from == TY_CHAR) smax = 0x10ffff;
    __int128 dmin = ds ? -drange : 0, dmax = drange - 1;
    __int128 lo = smin > dmin ? smin : dmin, hi = smax < dmax ? smax : dmax;
    if (lo != smin || hi != smax) {
        LirVReg ok;
        if (hi == smax) {
            ok = compare_integer_constant(cx, src, v, ss ? LC_SGE : LC_UGE, (uint64_t)lo);
        } else if (lo == smin) {
            ok = compare_integer_constant(cx, src, v, ss ? LC_SLE : LC_ULE, (uint64_t)hi);
        } else {
            LirVReg offset = v;
            if (lo) {
                LirVReg base = emit_const(cx, src, (uint64_t)lo);
                offset = new_vreg(cx);
                emit_inst(cx, (LirInst){.op = LI_SUB, .ty = src, .dst = offset, .a = v, .b = base});
            }
            ok = compare_integer_constant(cx, src, offset, LC_ULE, (uint64_t)(hi - lo));
        }
        if (out_ok) *out_ok = combine_bool(cx, LI_AND, *out_ok, ok);
        else check_cast(cx, ok, span, "value out of range for the type");
    }
    if (to == TY_CHAR && hi >= 0xd800) {
        LirVReg before = compare_integer_constant(cx, src, v, LC_ULT, 0xd800);
        LirVReg after = compare_integer_constant(cx, src, v, LC_UGT, 0xdfff);
        LirVReg ok = combine_bool(cx, LI_OR, before, after);
        if (hi > 0x10ffff) {
            LirVReg fits = compare_integer_constant(cx, src, v, LC_ULE, 0x10ffff);
            ok = combine_bool(cx, LI_AND, fits, ok);
        }
        if (out_ok) *out_ok = combine_bool(cx, LI_AND, *out_ok, ok);
        else check_cast(cx, ok, span, "not a Unicode scalar value");
    } else if (dst_enum) {
        DeclId id = type_decl(cx->c, to);
        const Decl *decl = decl_get(cx->c, id);
        LirVReg known = 0;
        for (unsigned i = 0; i < decl->count; i++) {
            __int128 tag = decl_variant(cx->c, id, i)->value;
            if (tag < lo || tag > hi) continue;
            LirVReg match = compare_integer_constant(cx, src, v, LC_EQ, (uint64_t)tag);
            known = known ? combine_bool(cx, LI_OR, known, match) : match;
        }
        if (!known) known = emit_const(cx, LT_I8, 0);
        if (out_ok) *out_ok = combine_bool(cx, LI_AND, *out_ok, known);
        else check_cast(cx, known, span, "no variant has this value");
    }
}

static void check_scalar_cast(LowerCx *cx, LirVReg v, TypeId from, TypeId to,
                              LirType src, LirType dst, Span span)
{
    check_scalar_cast_ex(cx, v, from, to, src, dst, span, NULL);
}

static LirVReg emit_scalar_cast_value(LowerCx *cx, LirVReg a, TypeId src_ty, TypeId dst_ty,
                                      bool checked, Span span, LirVReg *out_ok)
{
    if (out_ok) *out_ok = emit_const(cx, LT_I8, 1);
    TypeId ou = type_underlying(cx->c, src_ty);
    TypeId dst_u = type_underlying(cx->c, dst_ty);
    LirType src_lt = scalar_lir_type(cx->c, src_ty);
    LirType dst_lt = scalar_lir_type(cx->c, dst_ty);
    bool sh = is_half_type(cx->c, src_ty);
    bool dh = is_half_type(cx->c, dst_ty);
    if (sh || dh) {
        TypeKind sk = type_kind(cx->c, ou);
        TypeKind dk = type_kind(cx->c, dst_u);
        if (sk == dk) return a;
        if (sh && dh) {
            LirVReg f32 = new_vreg(cx), val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = sk == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = f32, .a = a });
            emit_inst(cx, (LirInst){ .op = dk == TY_F16 ? LI_F32_TO_F16 : LI_F32_TO_BF16, .ty = LT_I16, .dst = val, .a = f32 });
            return val;
        }
        if (sh && dk == TY_F32) {
            LirVReg val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = sk == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = val, .a = a });
            return val;
        }
        if (sh && dk == TY_F64) {
            LirVReg f32 = new_vreg(cx), val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = sk == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = f32, .a = a });
            emit_inst(cx, (LirInst){ .op = LI_FEXT, .ty = LT_F64, .src_ty = LT_F32, .dst = val, .a = f32 });
            return val;
        }
        if (sh) {
            LirVReg f32 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = sk == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = f32, .a = a });
            return emit_checked_ftoi_ex(cx, f32, LT_F32, dst_ty, dst_lt, span, out_ok);
        }
        if (dh && sk == TY_F32) {
            LirVReg val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = dk == TY_F16 ? LI_F32_TO_F16 : LI_F32_TO_BF16, .ty = LT_I16, .dst = val, .a = a });
            return val;
        }
        if (dh && sk == TY_F64) {
            LirVReg val = new_vreg(cx);
            uint8_t ct = LT_F64;
            emit_call(cx, LT_I16, val, dk == TY_F16 ? "bhop_rt_f64_to_f16" : "bhop_rt_f64_to_bf16", &a, &ct, 1);
            return val;
        }
        LirVReg f64 = new_vreg(cx), val = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_ITOF, .ty = LT_F64, .src_ty = (uint8_t)src_lt,
                                 .cond = is_signed_type(cx->c, src_ty) ? 1 : 0, .dst = f64, .a = a });
        uint8_t ct = LT_F64;
        emit_call(cx, LT_I16, val, dk == TY_F16 ? "bhop_rt_f64_to_f16" : "bhop_rt_f64_to_bf16", &f64, &ct, 1);
        return val;
    }
    bool sf = is_float_lir(src_lt), df = is_float_lir(dst_lt);
    if (sf && df) {
        if (src_lt == dst_lt) return a;
        LirVReg val = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = dst_lt == LT_F64 ? LI_FEXT : LI_FTRUNC,
                                 .ty = (uint8_t)dst_lt, .src_ty = (uint8_t)src_lt, .dst = val, .a = a });
        return val;
    }
    if (!sf && df) {
        LirVReg val = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_ITOF, .ty = (uint8_t)dst_lt, .src_ty = (uint8_t)src_lt,
                                 .cond = is_signed_type(cx->c, src_ty) ? 1 : 0, .dst = val, .a = a });
        return val;
    }
    if (sf && !df) {
        return emit_checked_ftoi_ex(cx, a, src_lt, dst_ty, dst_lt, span, out_ok);
    }
    if (checked || out_ok)
        check_scalar_cast_ex(cx, a, ou, dst_u, src_lt, dst_lt, span, out_ok);
    TypeId enum_base = type_c_enum_int(cx->c, ou);
    uint32_t sb = lir_type_bits(src_lt), db = lir_type_bits(dst_lt);
    if (sb == db) return a;
    LirVReg val = new_vreg(cx);
    if (db < sb) {
        emit_inst(cx, (LirInst){ .op = LI_TRUNC, .ty = (uint8_t)dst_lt, .src_ty = (uint8_t)src_lt, .dst = val, .a = a });
    } else {
        emit_inst(cx, (LirInst){ .op = is_signed_type(cx->c, enum_base ? enum_base : ou) ? LI_SEXT : LI_ZEXT,
                                 .ty = (uint8_t)dst_lt, .src_ty = (uint8_t)src_lt, .dst = val, .a = a });
    }
    return val;
}

static void lower_wide_arith(LowerCx *cx, LirVReg dst, int op, const KirOperand *left,
                             const KirOperand *right, Span span)
{
    LirVReg args[8] = { dst, wide_operand_addr(cx, left), wide_operand_addr(cx, right) };
    if (cx->failed) return;
    args[3] = emit_const(cx, LT_I32, op);
    args[4] = emit_const(cx, LT_I8, is_signed_type(cx->c, left->type));
    emit_panic_site(cx, span, args + 5);
    const uint8_t types[] = { LT_PTR, LT_PTR, LT_PTR, LT_I32, LT_I8, LT_PTR, LT_I32, LT_I32 };
    emit_call(cx, LT_VOID, 0, "bhop_native_wide_arith", args, types, 8);
}

static bool type_needs_retain(Compiler *c, TypeId ty, int depth);

static bool variant_needs_retain(Compiler *c, TypeId enum_u, DeclId did, uint32_t vi, int depth)
{
    const Variant *variant = decl_variant(c, did, vi);
    for (uint32_t fi = 0; fi < variant->field_count; fi++) {
        const Field *field = &c->prog->fields.items[variant->first_field + fi];
        uint64_t off;
        TypeId field_ty;
        if (!field->indirect && type_variant_field_offset(c, enum_u, vi, fi, &off, &field_ty) &&
            type_needs_retain(c, field_ty, depth + 1))
            return true;
    }
    return false;
}

static bool type_needs_retain(Compiler *c, TypeId ty, int depth)
{
    if (depth > 32) return false;
    TypeId u = type_underlying(c, ty);
    TypeKind k = type_kind(c, u);
    if (k == TY_STR || k == TY_ANYERROR) return true;
    if (k == TY_ERRUNION) {
        TypeId err = type_err(c, u);
        return type_error_boxed(c, err) || type_needs_retain(c, err, depth + 1) ||
               type_needs_retain(c, type_elem(c, u), depth + 1);
    }
    if (k == TY_SHARED) return !is_shared_wide(c, u);
    if (k == TY_OPTIONAL) return type_needs_retain(c, type_elem(c, u), depth + 1);
    if (k == TY_STRUCT) {
        const Decl *d = decl_get(c, type_get(c, u)->a);
        for (uint32_t i = 0; i < d->count; i++) {
            uint64_t off = 0; TypeId fty = 0;
            if (type_struct_field_offset(c, u, i, &off, &fty) &&
                type_needs_retain(c, fty, depth + 1))
                return true;
        }
        return false;
    }
    if (k == TY_TUPLE) {
        uint32_t n = type_list_len(c, u);
        for (uint32_t i = 0; i < n; i++) {
            uint64_t off = 0; TypeId ety = 0;
            if (type_tuple_elem_offset(c, u, i, &off, &ety) &&
                type_needs_retain(c, ety, depth + 1))
                return true;
        }
        return false;
    }
    if (k == TY_ENUM) {
        DeclId did = type_get(c, u)->a;
        const Decl *d = decl_get(c, did);
        if (d->base) return false;
        for (uint32_t vi = 0; vi < d->count; vi++) {
            if (variant_needs_retain(c, u, did, vi, depth + 1))
                return true;
        }
        return false;
    }
    return false;
}

/* Retains any `str` / `shared T` handles inside the value at `addr` (KRF_RETAIN). */
static void emit_retain_at(LowerCx *cx, LirVReg addr, TypeId ty)
{
    TypeId u = type_underlying(cx->c, ty);
    TypeKind k = type_kind(cx->c, u);
    if (k == TY_ANYERROR) {
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, "bhop_error_retain", &addr, &at, 1);
        return;
    }
    if (k == TY_STR) {
        LirVReg buf = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = buf, .a = emit_add_off(cx, addr, 16) });
        LirSlotId bslot = cx->lf->slots.len;
        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
        LirVReg ba = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ba, .slot = bslot });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = ba, .b = buf });
        LirVReg nz = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                 .dst = nz, .a = buf, .b = emit_const(cx, LT_PTR, 0) });
        LirBlockId ret_bb = new_block(cx);
        LirBlockId done_bb = new_block(cx);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
            .kind = LTERM_BR, .val = nz, .target = ret_bb, .other = done_bb,
        };
        cx->cur_bb = ret_bb;
        LirVReg ba2 = new_vreg(cx), bp = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ba2, .slot = bslot });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = bp, .a = ba2 });
        if (!cx->has_concurrency) {
            /* Single-threaded program: inline non-atomic buf->count++ (offset 0). */
            LirVReg cnt = new_vreg(cx), ncnt = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = cnt, .a = bp });
            emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = ncnt, .a = cnt, .b = emit_const(cx, LT_I64, 1) });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = bp, .b = ncnt });
        } else {
            uint8_t at = LT_PTR;
            emit_call(cx, LT_VOID, 0, "bhop_str_retain_buf", &bp, &at, 1);
        }
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = done_bb;
        return;
    }
    if (k == TY_SHARED && !is_shared_wide(cx->c, u)) {
        LirVReg ptr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = addr });
        if (!cx->has_concurrency) {
            /* Single-threaded program: inline non-atomic ref retain (skip null & BHOP_RF_IMMORTAL). */
            LirSlotId pslot = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            LirVReg pa = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = pslot });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = pa, .b = ptr });
            LirVReg nz = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                     .dst = nz, .a = ptr, .b = emit_const(cx, LT_PTR, 0) });
            LirBlockId chk_bb = new_block(cx), inc_bb = new_block(cx), done_bb = new_block(cx);
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = nz, .target = chk_bb, .other = done_bb,
            };
            cx->cur_bb = chk_bb;
            LirVReg pa2 = new_vreg(cx), p2 = new_vreg(cx), fa = new_vreg(cx), fl = new_vreg(cx),
                    imm_b = new_vreg(cx), is_mut = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa2, .slot = pslot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = p2, .a = pa2 });
            emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_PTR, .dst = fa, .a = p2, .b = emit_const(cx, LT_I64, 16) });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = fl, .a = fa });
            emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I32, .dst = imm_b, .a = fl, .b = emit_const(cx, LT_I32, 1) });
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I32, .cond = LC_EQ,
                                     .dst = is_mut, .a = imm_b, .b = emit_const(cx, LT_I32, 0) });
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = is_mut, .target = inc_bb, .other = done_bb,
            };
            cx->cur_bb = inc_bb;
            LirVReg pa3 = new_vreg(cx), p3 = new_vreg(cx), ca = new_vreg(cx), cnt = new_vreg(cx), ncnt = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa3, .slot = pslot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = p3, .a = pa3 });
            emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_PTR, .dst = ca, .a = p3, .b = emit_const(cx, LT_I64, 32) });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = cnt, .a = ca });
            emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = ncnt, .a = cnt, .b = emit_const(cx, LT_I64, 1) });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = ca, .b = ncnt });
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
            cx->cur_bb = done_bb;
            return;
        }
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, "bhop_ref_retain", &ptr, &at, 1);
        return;
    }
    if (k == TY_SHARED && is_shared_wide(cx->c, u)) {
        uint64_t roff = (type_kind(cx->c, type_elem(cx->c, u)) == TY_DYN) ? 0u : 8u;
        LirVReg ptr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = emit_add_off(cx, addr, roff) });
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, "bhop_ref_retain", &ptr, &at, 1);
        return;
    }
    if (k == TY_STRUCT) {
        Decl *d = decl_get(cx->c, type_get(cx->c, u)->a);
        for (uint32_t i = 0; i < d->count; i++) {
            uint64_t off = 0; TypeId fty = 0;
            if (type_struct_field_offset(cx->c, u, i, &off, &fty))
                emit_retain_at(cx, emit_add_off(cx, addr, off), fty);
        }
        return;
    }
    if (k == TY_TUPLE) {
        uint32_t n = type_list_len(cx->c, u);
        for (uint32_t i = 0; i < n; i++) {
            uint64_t off = 0; TypeId ety = 0;
            if (type_tuple_elem_offset(cx->c, u, i, &off, &ety))
                emit_retain_at(cx, emit_add_off(cx, addr, off), ety);
        }
        return;
    }
    if (k == TY_ENUM) {
        DeclId did = type_get(cx->c, u)->a;
        const Decl *d = decl_get(cx->c, did);
        TypeId tag_ty;
        uint64_t poff;
        if (d->base || !type_enum_layout(cx->c, u, &tag_ty, &poff)) return;
        bool any_retain = false;
        for (uint32_t vi = 0; vi < d->count; vi++) {
            if (variant_needs_retain(cx->c, u, did, vi, 0)) {
                any_retain = true;
                break;
            }
        }
        if (!any_retain) return;
        LirType lt = scalar_lir_type(cx->c, tag_ty);
        LirVReg tag = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = tag, .a = addr });
        LirBlockId done = new_block(cx);
        for (uint32_t vi = 0; vi < d->count; vi++) {
            if (!variant_needs_retain(cx->c, u, did, vi, 0)) continue;
            const Variant *variant = decl_variant(cx->c, did, vi);
            LirVReg eq = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)lt, .cond = LC_EQ,
                                     .dst = eq, .a = tag, .b = emit_const(cx, lt, vi) });
            LirBlockId hit = new_block(cx), next = new_block(cx);
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_BR, .val = eq, .target = hit, .other = next };
            cx->cur_bb = hit;
            for (uint32_t fi = 0; fi < variant->field_count; fi++) {
                const Field *field = &cx->c->prog->fields.items[variant->first_field + fi];
                uint64_t off;
                TypeId field_ty;
                /* Indirect fields are owned and cannot be copied. */
                if (!field->indirect && type_variant_field_offset(cx->c, u, vi, fi, &off, &field_ty))
                    emit_retain_at(cx, emit_add_off(cx, addr, poff + off), field_ty);
            }
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done };
            cx->cur_bb = next;
        }
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done };
        cx->cur_bb = done;
        return;
    }
    if (k == TY_ERRUNION && type_needs_retain(cx->c, u, 0)) {
        uint64_t off;
        if (!type_err_layout(cx->c, u, &off)) {
            lower_fail(cx, "error union copy layout");
            return;
        }
        LirVReg payload = emit_add_off(cx, addr, off), err = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = err, .a = addr });
        LirBlockId failed = new_block(cx), ok = new_block(cx), done = new_block(cx);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_BR, .val = err, .target = failed, .other = ok };
        cx->cur_bb = failed;
        TypeId et = type_err(cx->c, u);
        if (type_error_boxed(cx->c, et)) {
            uint8_t at = LT_PTR;
            emit_call(cx, LT_VOID, 0, "bhop_errbox_clone", &payload, &at, 1);
        } else {
            emit_retain_at(cx, payload, et);
        }
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done };
        cx->cur_bb = ok;
        emit_retain_at(cx, payload, type_elem(cx->c, u));
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done };
        cx->cur_bb = done;
        return;
    }
    if (k == TY_OPTIONAL) {
        TypeId inner = type_elem(cx->c, u);
        if (type_opt_niche(cx->c, u)) {
            emit_retain_at(cx, addr, inner);
            return;
        }
        uint64_t voff = 0;
        if (!type_opt_layout(cx->c, u, &voff)) return;
        LirVReg tag = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = tag, .a = addr });
        LirBlockId some_bb = new_block(cx), done_bb = new_block(cx);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
            .kind = LTERM_BR, .val = tag, .target = some_bb, .other = done_bb,
        };
        cx->cur_bb = some_bb;
        emit_retain_at(cx, emit_add_off(cx, addr, voff), inner);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = done_bb;
        return;
    }
}

static LirVReg boxed_error_retain_fn(LowerCx *cx, TypeId ty)
{
    if (!type_needs_retain(cx->c, ty, 0))
        return emit_const(cx, LT_PTR, 0);
    char buf[48];
    snprintf(buf, sizeof buf, "kbox_retain_%u", ty);
    const char *name = arena_strndup(&cx->c->arena, buf, strlen(buf));
    if (!u32map_lookup(&cx->retain_done, ty)) {
        u32map_put(&cx->c->arena, &cx->retain_done, ty, 1);
        LirFunc *saved = cx->lf;
        LirBlockId saved_bb = cx->cur_bb;
        LirFunc *fn = arena_alloc(&cx->c->arena, sizeof *fn);
        *fn = (LirFunc){ .name = name, .ret_ty = LT_VOID };
        vec_push(&cx->c->arena, &fn->param_tys, (uint8_t)LT_PTR);
        vec_push(&cx->c->arena, &fn->slots, ((LirSlot){ .size = 8, .align = 8 }));
        cx->lf = fn;
        cx->cur_bb = new_block(cx);
        LirVReg slot = new_vreg(cx), value = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = slot, .slot = 0 });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = value, .a = slot });
        emit_retain_at(cx, value, ty);
        fn->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_RET };
        vec_push(&cx->c->arena, &cx->lp->funcs, fn);
        cx->lf = saved;
        cx->cur_bb = saved_bb;
    }
    return emit_sym_addr(cx, name);
}

static const KirBody *find_body(const KirProgram *kp, InstId inst);
static void lower_assign(LowerCx *cx, const KirStmt *st);

typedef struct SwitchCaseEnt {
    uint64_t val;
    LirBlockId target;
} SwitchCaseEnt;

static void emit_switch_bsearch(LowerCx *cx, LirVReg sv, LirType slt,
                                const SwitchCaseEnt *cases, int32_t lo, int32_t hi,
                                LirBlockId other_bb)
{
    if (lo > hi) {
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = other_bb };
        return;
    }
    if (hi - lo <= 2) {
        for (int32_t i = lo; i <= hi; i++) {
            LirVReg cv = emit_const(cx, slt, cases[i].val);
            LirVReg eq = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)slt,
                                     .cond = LC_EQ, .dst = eq, .a = sv, .b = cv });
            LirBlockId next_bb = (i < hi) ? new_block(cx) : other_bb;
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = eq, .target = cases[i].target, .other = next_bb,
            };
            if (i < hi) cx->cur_bb = next_bb;
        }
        return;
    }
    int32_t mid = lo + (hi - lo) / 2;
    LirVReg mv = emit_const(cx, slt, cases[mid].val);
    LirVReg lt = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)slt,
                             .cond = LC_ULT, .dst = lt, .a = sv, .b = mv });
    LirBlockId left_bb = new_block(cx);
    LirBlockId ge_bb = new_block(cx);
    cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
        .kind = LTERM_BR, .val = lt, .target = left_bb, .other = ge_bb,
    };
    cx->cur_bb = left_bb;
    emit_switch_bsearch(cx, sv, slt, cases, lo, mid - 1, other_bb);
    cx->cur_bb = ge_bb;
    LirVReg eq = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)slt,
                             .cond = LC_EQ, .dst = eq, .a = sv, .b = emit_const(cx, slt, cases[mid].val) });
    LirBlockId right_bb = new_block(cx);
    cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
        .kind = LTERM_BR, .val = eq, .target = cases[mid].target, .other = right_bb,
    };
    cx->cur_bb = right_bb;
    emit_switch_bsearch(cx, sv, slt, cases, mid + 1, hi, other_bb);
}

static void emit_switch_cases(LowerCx *cx, LirVReg sv, LirType slt,
                              const KirTerm *kt, const LirBlockId *blk_map, LirBlockId other_bb)
{
    uint32_t n = kt->cases.len;
    if (n == 0) {
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = other_bb };
        return;
    }
    uint64_t mask = (slt == LT_I8) ? 0xFFu : (slt == LT_I16) ? 0xFFFFu :
                    (slt == LT_I32) ? 0xFFFFFFFFu : UINT64_MAX;
    SwitchCaseEnt *arr = arena_alloc(&cx->c->arena, n * sizeof *arr);
    for (uint32_t i = 0; i < n; i++) {
        arr[i].val = const_to_u64(&kt->cases.items[i].value) & mask;
        arr[i].target = blk_map ? blk_map[kt->cases.items[i].target] : kt->cases.items[i].target;
    }
    if (n >= 4) {
        for (uint32_t i = 1; i < n; i++) {
            SwitchCaseEnt key = arr[i];
            uint32_t j = i;
            while (j > 0 && arr[j - 1].val > key.val) { arr[j] = arr[j - 1]; j--; }
            arr[j] = key;
        }
    }
    emit_switch_bsearch(cx, sv, slt, arr, 0, (int32_t)n - 1, other_bb);
}

static void lower_drop_stmt(LowerCx *cx, const KirStmt *st);

typedef struct BlockBinding {
    const KirRvalue *def;
    bool ambiguous;
} BlockBinding;

/* Block values are parameter-only. Follow single-definition locals through
 * forwarding calls; keep loading the environment from the actual value. */
static InstId block_target(LowerCx *cx, const KirOperand *op)
{
    const KirBody *kb = cx->kb;
    if (!type_is_block(cx->c, type_underlying(cx->c, op->type))) return 0;
    if (!cx->block_bindings) {
        cx->block_bindings = arena_alloc(&cx->c->arena, kb->locals.len * sizeof(BlockBinding));
        for (uint32_t bi = 0; bi < kb->blocks.len; bi++) {
            const KirBlock *bb = &kb->blocks.items[bi];
            for (uint32_t si = 0; si < bb->stmts.len; si++) {
                const KirStmt *st = &bb->stmts.items[si];
                if (st->kind != KS_ASSIGN) continue;
                if (st->rv.kind == KR_REF && st->rv.place.base_kind == KB_LOCAL)
                    cx->block_bindings[st->rv.place.base].ambiguous = true;
                if (st->place.base_kind != KB_LOCAL) continue;
                BlockBinding *binding = &cx->block_bindings[st->place.base];
                if (binding->def || st->place.nproj || st->place.base <= kb->nparams)
                    binding->ambiguous = true;
                binding->def = &st->rv;
            }
        }
    }
    for (unsigned depth = 0; depth < 16; depth++) {
        if ((op->kind != KO_COPY && op->kind != KO_MOVE) ||
            op->place.base_kind != KB_LOCAL || op->place.nproj) return 0;
        LocalId id = op->place.base;
        if (cx->block_bindings[id].ambiguous) return 0;
        const KirRvalue *def = cx->block_bindings[id].def;
        if (!def) return id && id <= kb->nparams && cx->block_params ? cx->block_params[id] : 0;
        if (!def->nops) return 0;
        op = &kb->operands.items[def->first_op];
        if (def->kind == KR_FN_VALUE && def->nops == 2 && op->kind == KO_FN &&
            cx->kp->instances.items[op->inst].kind == KI_CLOSURE) return op->inst;
        if (def->kind != KR_USE || def->nops != 1) return 0;
    }
    return 0;
}

/* Cost-model inliner for small leaf / @inline / single-caller functions. */
static bool try_inline_leaf_call(LowerCx *cx, const KirStmt *st, InstId callee_inst,
                                 const KirOperand *ops, uint32_t nargs, LirVReg env)
{
    /* At --opt=debug and --opt=1, do not inline ordinary function calls so
     * debug symbols, frame pointers, and call-site columns stay intact. */
    if (!env && cx->c->opt_level < 2) return false;
    /* A resolved block takes its live capture environment as parameter 1. */
    uint32_t first_user = env ? 1u : 0u;
    const KirOperand *args = ops + 1;
    nargs += first_user;
    bool single_caller = (cx->inst_call_cnt && cx->inst_call_cnt[callee_inst] == 1);
    uint32_t caller_blk_cap = single_caller ? 640u : 512u;
    if (cx->inline_depth >= 3 || nargs > 16 || cx->lf->blocks.len > caller_blk_cap) return false;
    if (inst_tracks_caller(cx->c, cx->kp, callee_inst)) return false;
    const KirBody *ckb = find_body(cx->kp, callee_inst);
    if (!ckb || ckb == cx->kb || ckb->blocks.len == 0 || ckb->nparams != nargs)
        return false;

    const KirInstance *cin = &cx->kp->instances.items[callee_inst];
    uint32_t attrs = cin->fn ? decl_get(cx->c, cin->fn)->attrs : 0;
    if (attrs & DA_NOINLINE) return false;
    bool has_inline = (attrs & DA_INLINE) != 0;
    if (ckb->blocks.len > (single_caller ? 32u : 24u)) return false;
    if (!has_inline) {
        uint64_t stack_bytes = 0;
        for (uint32_t l = ckb->nparams + 1; l < ckb->locals.len; l++) {
            uint64_t lsz = 0, lal = 1;
            type_layout(cx->c, ckb->locals.items[l].type, &lsz, &lal);
            stack_bytes += lsz;
            if (stack_bytes > 2048) return false;
        }
    }
    int32_t cost = 0;
    uint32_t call_cnt = 0;
    uint32_t max_calls = single_caller ? 2u : 1u;

    bool pmut[17];
    memset(pmut, 0, sizeof pmut);
    for (uint32_t bi = 0; bi < ckb->blocks.len; bi++) {
        const KirBlock *cbb = &ckb->blocks.items[bi];
        if (cbb->term.kind != KT_RETURN && cbb->term.kind != KT_GOTO &&
            cbb->term.kind != KT_BRANCH && cbb->term.kind != KT_SWITCH &&
            cbb->term.kind != KT_UNREACHABLE)
            return false;
        for (uint32_t si = 0; si < cbb->stmts.len; si++) {
            const KirStmt *cst = &cbb->stmts.items[si];
            if (cst->kind == KS_ASSIGN) {
                cost += 1;
                if (cst->rv.kind == KR_CALL || cst->rv.kind == KR_DYN_CALL) {
                    if (cst->rv.flags & KRF_SPAWN) return false;
                    /* Avoid recursive inlining and limit calls inside inlined callees. */
                    if (cst->rv.kind == KR_CALL && cst->rv.nops > 0 &&
                        ckb->operands.items[cst->rv.first_op].kind == KO_FN &&
                        ckb->operands.items[cst->rv.first_op].inst == callee_inst)
                        return false;
                    if (++call_cnt > max_calls) return false;
                    cost += 12;
                }
                if (cst->place.base_kind == KB_LOCAL && cst->place.base <= nargs)
                    pmut[cst->place.base] = true;
                if (cst->rv.kind == KR_REF && (cst->rv.flags & KRF_MUT) &&
                    cst->rv.place.base_kind == KB_LOCAL && cst->rv.place.base <= nargs)
                    pmut[cst->rv.place.base] = true;
            } else if (cst->kind == KS_CHECK_BOUNDS || cst->kind == KS_CHECK_SOME) {
                cost += 1;
            } else if (cst->kind == KS_DROP) {
                /* Do not inline callees with drops into cancellable callers (bhop_frec
                 * wouldn't track callee-owned locals across cancellation points). */
                if (cx->frec_slot != UINT32_MAX) return false;
                cost += 2;
            } else if (cst->kind == KS_TRACE) {
                cost += 2;
            } else if (cst->kind == KS_STORAGE_DEAD) {
                /* zero cost */
            } else {
                return false;
            }
        }
    }
    /* Constant-argument bonus: constants often fold branches/arithmetic in the callee. */
    for (uint32_t i = first_user; i < nargs; i++) {
        if (args[i - first_user].kind == KO_CONST) cost -= 3;
    }
    if (cost < 0) cost = 0;
    int32_t thresh = single_caller ? 96
        : (has_inline ? 75 : (call_cnt == 0 ? (cx->caller_in_loop ? 48 : 44)
                                            : (cx->caller_in_loop ? 36 : 18)));
    uint32_t max_blks = single_caller ? 32u
        : (has_inline ? 24u : (call_cnt == 0 ? (cx->caller_in_loop ? 24u : 20u)
                                             : (cx->caller_in_loop ? 10u : 6u)));
    if (cost > thresh || ckb->blocks.len > max_blks)
        return false;

    /* Lower all arguments in the caller's context before switching cx->kb. */
    LirVReg arg_v[16];
    uint8_t arg_lt[16];
    bool arg_is_agg[16];
    uint64_t arg_sz[16];
    InstId block_params[17] = {0};
    for (uint32_t i = 0; i < nargs; i++) {
        if (env && i == 0) {
            arg_v[i] = env;
            arg_lt[i] = LT_PTR;
            arg_is_agg[i] = false;
            continue;
        }
        const KirOperand *aop = &args[i - first_user];
        block_params[1 + i] = block_target(cx, aop);
        const KirLocal *kl = &ckb->locals.items[1 + i];
        LirType alt = scalar_lir_type(cx->c, aop->type);
        arg_is_agg[i] = false;
        arg_sz[i] = 0;
        if (alt != LT_VOID) {
            arg_v[i] = lower_operand_scalar(cx, aop);
            arg_lt[i] = (uint8_t)alt;
        } else {
            uint64_t asz = 0, aal = 1;
            if (!type_layout(cx->c, aop->type, &asz, &aal) || asz == 0) {
                arg_v[i] = 0;
                arg_lt[i] = LT_VOID;
            } else {
                arg_is_agg[i] = !(kl->by_pointer || kl->by_ref);
                arg_sz[i] = asz;
                arg_lt[i] = LT_PTR;
                if (aop->kind == KO_COPY || aop->kind == KO_MOVE) {
                    arg_v[i] = lower_place_addr(cx, &aop->place, NULL);
                } else {
                    LirSlotId tsid = cx->lf->slots.len;
                    vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)asz, .align = (uint32_t)aal, .offset = 0 }));
                    arg_v[i] = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = arg_v[i], .slot = tsid });
                    store_operand_into(cx, arg_v[i], aop->type, aop);
                }
            }
        }
        if (cx->failed) return true;
    }

    /* Allocate fresh slots for the callee's locals. */
    LirSlotId *c_slots = arena_alloc(&cx->c->arena, ckb->locals.len * sizeof *c_slots);
    bool *c_ro = arena_alloc(&cx->c->arena, ckb->locals.len * sizeof *c_ro);
    memset(c_ro, 0, ckb->locals.len * sizeof *c_ro);
    for (uint32_t i = 0; i < ckb->locals.len; i++) {
        const KirLocal *kl = &ckb->locals.items[i];
        uint64_t sz = 0, al = 1;
        if (kl->by_pointer || kl->by_ref) {
            sz = 8; al = 8;
        } else if (i >= 1 && i <= nargs && arg_is_agg[i - 1] && !pmut[i]) {
            sz = 8; al = 8;
            c_ro[i] = true;
        } else if (!type_layout(cx->c, kl->type, &sz, &al) || sz == 0) {
            c_slots[i] = UINT32_MAX;
            continue;
        }
        LirSlotId sid = cx->lf->slots.len;
        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)sz, .align = (uint32_t)al, .offset = 0 }));
        c_slots[i] = sid;
    }

    /* Populate callee parameter slots. */
    for (uint32_t i = 0; i < nargs; i++) {
        if (c_slots[1 + i] == UINT32_MAX || !arg_v[i]) continue;
        LirVReg pa = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = c_slots[1 + i] });
        if (arg_is_agg[i] && !c_ro[1 + i])
            emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = pa, .b = arg_v[i], .imm = arg_sz[i] });
        else
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = arg_lt[i], .a = pa, .b = arg_v[i] });
    }

    /* Switch context to callee and lower all blocks. */
    const KirBody *saved_kb = cx->kb;
    const InstId *saved_block_params = cx->block_params;
    BlockBinding *saved_block_bindings = cx->block_bindings;
    LirSlotId *saved_slots = cx->local_slot;
    bool *saved_ro = cx->param_is_ro_ptr;
    cx->kb = ckb;
    cx->block_params = block_params;
    cx->block_bindings = NULL;
    cx->local_slot = c_slots;
    cx->param_is_ro_ptr = c_ro;
    cx->inline_depth++;

    uint32_t nb = ckb->blocks.len;
    LirBlockId blk_map[32];
    blk_map[0] = cx->cur_bb;
    for (uint32_t bi = 1; bi < nb; bi++)
        blk_map[bi] = new_block(cx);
    LirBlockId ret_bb = (nb > 1) ? new_block(cx) : 0;

    bool *saved_esc = cx->local_escaped;
    LirSlotId *saved_sp = cx->param_slice_ptr_slot;
    LirSlotId *saved_sl = cx->param_slice_len_slot;
    cx->local_escaped = NULL; /* conservative inside inlined callee */
    cx->param_slice_ptr_slot = NULL;
    cx->param_slice_len_slot = NULL;

    init_drop_flags(cx);

    for (uint32_t bi = 0; bi < nb && !cx->failed; bi++) {
        cx->cur_bb = blk_map[bi];
        const KirBlock *cbb = &ckb->blocks.items[bi];
        for (uint32_t si = 0; si < cbb->stmts.len && !cx->failed; si++) {
            const KirStmt *cst = &cbb->stmts.items[si];
            if (cst->kind == KS_ASSIGN) {
                lower_assign(cx, cst);
            } else if (cst->kind == KS_TRACE) {
                lower_error_trace(cx, cst);
            } else if (cst->kind == KS_DROP) {
                lower_drop_stmt(cx, cst);
            } else if (cst->kind == KS_CHECK_SOME) {
                LirVReg tag = lower_operand_scalar(cx, &ckb->operands.items[cst->first_op]);
                if (cx->failed) break;
                emit_inst(cx, (LirInst){ .op = LI_CHECK_SOME, .ty = LT_VOID, .a = tag });
            } else if (cst->kind == KS_CHECK_BOUNDS) {
                LirVReg idx = lower_operand_scalar(cx, &ckb->operands.items[cst->first_op]);
                LirVReg len = lower_operand_scalar(cx, &ckb->operands.items[cst->first_op + 1]);
                if (cx->failed) break;
                emit_inst(cx, (LirInst){ .op = LI_CHECK_BOUNDS, .ty = LT_VOID, .a = idx, .b = len });
            }
        }
        if (cx->failed) break;
        if (nb > 1) {
            const KirTerm *kt = &cbb->term;
            if (kt->kind == KT_GOTO) {
                cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                    .kind = LTERM_JMP, .target = blk_map[kt->target],
                };
            } else if (kt->kind == KT_BRANCH) {
                LirVReg cond = lower_operand_scalar(cx, &ckb->operands.items[kt->first_op]);
                if (!cx->failed) {
                    cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                        .kind = LTERM_BR, .val = cond,
                        .target = blk_map[kt->target], .other = blk_map[kt->other],
                    };
                }
            } else if (kt->kind == KT_SWITCH) {
                const KirOperand *scrut = &ckb->operands.items[kt->first_op];
                LirVReg sv = lower_operand_scalar(cx, scrut);
                if (!cx->failed) {
                    LirType slt = scalar_lir_type(cx->c, scrut->type);
                    emit_switch_cases(cx, sv, slt, kt, blk_map, blk_map[kt->other]);
                }
            } else if (kt->kind == KT_RETURN) {
                cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                    .kind = LTERM_JMP, .target = ret_bb,
                };
            } else if (kt->kind == KT_UNREACHABLE) {
                cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_UNREACHABLE };
            }
        }
    }
    if (nb > 1) cx->cur_bb = ret_bb;

    cx->inline_depth--;
    cx->kb = saved_kb;
    cx->block_params = saved_block_params;
    cx->block_bindings = saved_block_bindings;
    cx->local_slot = saved_slots;
    cx->param_is_ro_ptr = saved_ro;
    cx->local_escaped = saved_esc;
    cx->param_slice_ptr_slot = saved_sp;
    cx->param_slice_len_slot = saved_sl;
    if (cx->failed) return true;

    /* Copy callee's return value (_0) into caller's destination place. */
    if (c_slots[0] != UINT32_MAX) {
        TypeId dst_ty = st->place.type;
        LirType dst_lt = scalar_lir_type(cx->c, dst_ty);
        LirVReg dst_addr = lower_place_addr(cx, &st->place, NULL);
        if (cx->failed) return true;
        LirVReg rslot = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = rslot, .slot = c_slots[0] });
        if (dst_lt != LT_VOID) {
            LirVReg rval = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)dst_lt, .dst = rval, .a = rslot });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)dst_lt, .a = dst_addr, .b = rval });
        } else {
            uint64_t rsz = 0, ral = 1;
            if (type_layout(cx->c, dst_ty, &rsz, &ral) && rsz > 0)
                emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = dst_addr, .b = rslot, .imm = rsz });
        }
    }
    return true;
}

static void lower_assign(LowerCx *cx, const KirStmt *st)
{
    const KirRvalue *rv = &st->rv;
    TypeId dst_ty = st->place.type;
    TypeId dst_u = type_underlying(cx->c, dst_ty);
    LirType dst_lt = scalar_lir_type(cx->c, dst_ty);

    if (rv->kind == KR_CALL || rv->kind == KR_DYN_CALL) {
        if (rv->kind == KR_CALL && (rv->flags & KRF_SPAWN)) {
            lir_lower_spawn_call(cx, st);
            return;
        }
        const KirOperand *ops = &cx->kb->operands.items[rv->first_op];
        if (rv->nops == 0) { lower_fail(cx, "empty call"); return; }

        /* 1-instruction inline for std/target hardware SHA-256 / SHA-512 vector intrinsics (ARM64 & x86-64). */
        if (rv->kind == KR_CALL && ops[0].kind == KO_FN &&
            type_kind(cx->c, type_underlying(cx->c, dst_ty)) == TY_VECTOR &&
            (cx->target->arch == TARGET_ARCH_AARCH64 || cx->target->arch == TARGET_ARCH_X86_64) &&
            (rv->nops == 3 || rv->nops == 4)) {
            const KirBody *ckb = find_body(cx->kp, ops[0].inst);
            if (ckb && ckb->blocks.len == 1 && ckb->blocks.items[0].stmts.len == 1 &&
                ckb->blocks.items[0].stmts.items[0].kind == KS_RUNTIME) {
                const char *rn = sym_text(&cx->c->names, ckb->blocks.items[0].stmts.items[0].format);
                if (!strncmp(rn, "bhop_x:", 7)) {
                    const char *xn = rn + 7;
                    uint8_t cop = 0;
                    uint32_t want_nops = 0;
                    if (cx->target->arch == TARGET_ARCH_AARCH64) {
                        if (!strcmp(xn, "sha256h"))        { cop = LI_SHA256H;   want_nops = 4; }
                        else if (!strcmp(xn, "sha256h2"))  { cop = LI_SHA256H2;  want_nops = 4; }
                        else if (!strcmp(xn, "sha256su0")) { cop = LI_SHA256SU0; want_nops = 3; }
                        else if (!strcmp(xn, "sha256su1")) { cop = LI_SHA256SU1; want_nops = 4; }
                        else if (!strcmp(xn, "sha512h"))   { cop = LI_SHA512H;   want_nops = 4; }
                        else if (!strcmp(xn, "sha512h2"))  { cop = LI_SHA512H2;  want_nops = 4; }
                        else if (!strcmp(xn, "sha512su0")) { cop = LI_SHA512SU0; want_nops = 3; }
                        else if (!strcmp(xn, "sha512su1")) { cop = LI_SHA512SU1; want_nops = 4; }
                        else if (!strcmp(xn, "ext_u64x2")) { cop = LI_VEXT8;     want_nops = 3; }
                    } else if (cx->target->arch == TARGET_ARCH_X86_64) {
                        if (!strcmp(xn, "x86_sha256rnds2"))     { cop = LI_X86_SHA256RNDS2; want_nops = 4; }
                        else if (!strcmp(xn, "x86_sha256msg1")) { cop = LI_X86_SHA256MSG1;  want_nops = 3; }
                        else if (!strcmp(xn, "x86_sha256msg2")) { cop = LI_X86_SHA256MSG2;  want_nops = 3; }
                        else if (!strcmp(xn, "x86_palignr4"))   { cop = LI_X86_PALIGNR4;    want_nops = 3; }
                    }
                    if (cop && rv->nops == want_nops &&
                        (ops[1].kind == KO_COPY || ops[1].kind == KO_MOVE) &&
                        (ops[2].kind == KO_COPY || ops[2].kind == KO_MOVE) &&
                        (want_nops == 3 || ops[3].kind == KO_COPY || ops[3].kind == KO_MOVE)) {
                        LirVReg pa = lower_place_addr(cx, &ops[1].place, NULL);
                        LirVReg pb = lower_place_addr(cx, &ops[2].place, NULL);
                        LirVReg pc = (want_nops == 4) ? lower_place_addr(cx, &ops[3].place, NULL) : 0;
                        LirVReg da = lower_place_addr(cx, &st->place, NULL);
                        if (cx->failed) return;
                        LirVReg va = new_vreg(cx), vb = new_vreg(cx), vr = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = va, .a = pa });
                        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vb, .a = pb });
                        if (want_nops == 4) {
                            LirVReg vc = new_vreg(cx);
                            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vc, .a = pc });
                            uint32_t first = cx->lf->call_args.len;
                            vec_push(&cx->c->arena, &cx->lf->call_args, vc);
                            vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)LT_V128);
                            emit_inst(cx, (LirInst){
                                .op = cop, .ty = LT_V128, .dst = vr, .a = va, .b = vb,
                                .first_arg = first, .nargs = 1,
                            });
                        } else {
                            emit_inst(cx, (LirInst){ .op = cop, .ty = LT_V128, .dst = vr, .a = va, .b = vb });
                        }
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_V128, .a = da, .b = vr });
                        return;
                    }
                }
            }
        }
        /* 1-instruction inline for std/math hardware FP intrinsics (sqrt, fma, floor, ceil, trunc, round, abs, min, max). */
        if (rv->kind == KR_CALL && ops[0].kind == KO_FN && (dst_lt == LT_F32 || dst_lt == LT_F64)) {
            const KirBody *mkb = find_body(cx->kp, ops[0].inst);
            if (mkb && mkb->blocks.len == 1 && mkb->blocks.items[0].stmts.len == 1 &&
                mkb->blocks.items[0].stmts.items[0].kind == KS_RUNTIME) {
                const char *rn = sym_text(&cx->c->names, mkb->blocks.items[0].stmts.items[0].format);
                if (!strncmp(rn, "bhop_x:", 7)) {
                    const char *xn = rn + 7;
                    uint32_t mn = rv->nops - 1;
                    LirVReg res = 0;
                    if (mn == 1 && (!strcmp(xn, "sqrt") || !strcmp(xn, "floor") || !strcmp(xn, "ceil") ||
                                    !strcmp(xn, "trunc") || !strcmp(xn, "round") || !strcmp(xn, "abs"))) {
                        LirVReg a = lower_operand_scalar(cx, &ops[1]);
                        if (cx->failed) return;
                        res = new_vreg(cx);
                        if (!strcmp(xn, "sqrt"))
                            emit_inst(cx, (LirInst){ .op = LI_FSQRT, .ty = (uint8_t)dst_lt, .dst = res, .a = a });
                        else if (!strcmp(xn, "abs"))
                            emit_inst(cx, (LirInst){ .op = LI_FABS, .ty = (uint8_t)dst_lt, .dst = res, .a = a });
                        else {
                            uint8_t mode = !strcmp(xn, "floor") ? 0 : !strcmp(xn, "ceil") ? 1 : !strcmp(xn, "trunc") ? 2 : 3;
                            emit_inst(cx, (LirInst){ .op = LI_FRINT, .ty = (uint8_t)dst_lt, .cond = mode, .dst = res, .a = a });
                        }
                    } else if (mn == 2 && (!strcmp(xn, "min") || !strcmp(xn, "max"))) {
                        LirVReg a = lower_operand_scalar(cx, &ops[1]);
                        LirVReg b = lower_operand_scalar(cx, &ops[2]);
                        if (cx->failed) return;
                        res = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = xn[1] == 'i' ? LI_FMIN : LI_FMAX, .ty = (uint8_t)dst_lt, .dst = res, .a = a, .b = b });
                    } else if (mn == 3 && !strcmp(xn, "fma")) {
                        LirVReg a = lower_operand_scalar(cx, &ops[1]);
                        LirVReg b = lower_operand_scalar(cx, &ops[2]);
                        LirVReg cv = lower_operand_scalar(cx, &ops[3]);
                        if (cx->failed) return;
                        uint32_t first = cx->lf->call_args.len;
                        vec_push(&cx->c->arena, &cx->lf->call_args, cv);
                        vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)dst_lt);
                        res = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_FMA, .ty = (uint8_t)dst_lt, .dst = res, .a = a, .b = b, .first_arg = first, .nargs = 1 });
                    }
                    if (res) {
                        LirVReg da = lower_place_addr(cx, &st->place, NULL);
                        if (cx->failed) return;
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)dst_lt, .a = da, .b = res });
                        return;
                    }
                }
            }
        }
        /* 2-instruction inline (`cmp + csel`) for std/math integer min/max intrinsics. */
        if (rv->kind == KR_CALL && ops[0].kind == KO_FN && rv->nops == 3 &&
            (dst_lt == LT_I8 || dst_lt == LT_I16 || dst_lt == LT_I32 || dst_lt == LT_I64)) {
            const KirBody *mkb = find_body(cx->kp, ops[0].inst);
            if (mkb && mkb->blocks.len == 1 && mkb->blocks.items[0].stmts.len == 1 &&
                mkb->blocks.items[0].stmts.items[0].kind == KS_RUNTIME) {
                const char *rn = sym_text(&cx->c->names, mkb->blocks.items[0].stmts.items[0].format);
                if (!strncmp(rn, "bhop_x:", 7) && (!strcmp(rn + 7, "min") || !strcmp(rn + 7, "max"))) {
                    bool is_min = (rn[8] == 'i');
                    TypeId ty = type_underlying(cx->c, dst_ty);
                    bool sgn = is_signed_type(cx->c, ty);
                    LirCond cc = is_min ? (sgn ? LC_SLT : LC_ULT) : (sgn ? LC_SGT : LC_UGT);
                    LirVReg a = lower_operand_scalar(cx, &ops[1]);
                    LirVReg b = lower_operand_scalar(cx, &ops[2]);
                    if (cx->failed) return;
                    LirVReg cmp = new_vreg(cx);
                    LirVReg res = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)dst_lt, .cond = (uint8_t)cc, .dst = cmp, .a = a, .b = b });
                    uint32_t first = cx->lf->call_args.len;
                    vec_push(&cx->c->arena, &cx->lf->call_args, cmp);
                    vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)LT_I8);
                    emit_inst(cx, (LirInst){ .op = LI_SELECT, .ty = (uint8_t)dst_lt, .dst = res, .a = a, .b = b, .first_arg = first, .nargs = 1 });
                    LirVReg da = lower_place_addr(cx, &st->place, NULL);
                    if (cx->failed) return;
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)dst_lt, .a = da, .b = res });
                    return;
                }
            }
        }

        uint32_t nargs = rv->nops - 1;
        bool is_extfn = (rv->kind != KR_DYN_CALL && ops[0].kind != KO_FN &&
                         type_kind(cx->c, type_underlying(cx->c, ops[0].type)) == TY_EXTFN);
        bool c_boundary = is_extfn;
        bool external_c = is_extfn;
        const Decl *variadic = NULL;
        if (ops[0].kind == KO_FN) {
            DeclId fn = cx->kp->instances.items[ops[0].inst].fn;
            const Decl *decl = fn ? decl_get(cx->c, fn) : NULL;
            external_c = decl && (decl->attrs & DA_EXTERN);
            c_boundary = decl && (decl->attrs & (DA_EXTERN | DA_EXPORT));
            if (decl && (decl->attrs & DA_EXTERN) &&
                (ast_node(file_ast(cx->c, decl->file), decl->node)->flags & NF_VARIADIC))
                variadic = decl;
        }
        bool sysv_c = cx->target->abi == TARGET_ABI_SYSV_AMD64 && c_boundary;
        LirCSignature *csig = sysv_c ? new_c_signature(cx->c, nargs) : NULL;
        AbiClass rabi = (is_extfn || sysv_c)
            ? (dst_lt != LT_VOID
                ? (AbiClass){ .kind = ABI_SCALAR, .lt0 = dst_lt }
                : (AbiClass){ .kind = ABI_INDIRECT })
            : abi_classify_ret(cx->c, dst_ty);
        bool arm64_c = c_boundary && cx->target->arch == TARGET_ARCH_AARCH64;
        Arm64HfaSignature *hfas = NULL;
        if (arm64_c) {
            rabi = arm64_c_record(cx->c, dst_ty, rabi, true);
            if (rabi.hfa.count)
                arm64_hfa_signature(cx->c, &hfas, 32)->result = rabi.hfa;
        }
        uint64_t ret_sz = rabi.size, ret_al = rabi.align;
        if ((is_extfn || sysv_c) && rabi.kind == ABI_INDIRECT) {
            if (!type_layout(cx->c, dst_ty, &ret_sz, &ret_al) || ret_sz == 0)
                rabi.kind = ABI_VOID;
        }
        bool agg_ret = (rabi.kind == ABI_INDIRECT);
        if (csig && agg_ret) csig->result = dst_ty;
        if (nargs + 2u > 32) { lower_fail(cx, "calls with >30 arguments"); return; }

        LirVReg arg_regs[36];
        uint8_t arg_tys[36];
        uint32_t ai = 0;
        LirVReg dst_addr = 0;
        LirVReg sret_tmp_addr = 0;
        if (agg_ret) {
            dst_addr = lower_place_addr(cx, &st->place, NULL);
            if (cx->failed) return;
            bool sret_safe = (cx->local_escaped != NULL &&
                              st->place.base_kind == KB_LOCAL && st->place.nproj == 0 &&
                              st->place.base < cx->kb->locals.len && !cx->local_escaped[st->place.base]);
            if (sret_safe) {
                for (uint32_t i = 0; i < nargs; i++) {
                    const KirOperand *aop = &ops[1 + i];
                    if ((aop->kind == KO_COPY || aop->kind == KO_MOVE) &&
                        aop->place.base_kind == KB_LOCAL && aop->place.base == st->place.base) {
                        sret_safe = false;
                        break;
                    }
                }
            }
            if (sret_safe) {
                arg_regs[ai] = dst_addr;
                arg_tys[ai++] = LT_PTR;
            } else {
                LirSlotId tsid = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){
                    .size = (uint32_t)ret_sz, .align = (uint32_t)(ret_al < 8 ? 8 : ret_al), .offset = 0,
                }));
                sret_tmp_addr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sret_tmp_addr, .slot = tsid });
                arg_regs[ai] = sret_tmp_addr;
                arg_tys[ai++] = LT_PTR;
            }
        }

        /* The platform C ABI returns large records through x8. BunnyHopper
         * functions use an explicit first argument for their return slot. */
        LirVReg c_sret = 0;
        if (arm64_c && agg_ret) {
            c_sret = arg_regs[0];
            ai = 0;
        }
        const char *direct_callee = NULL;
        InstId direct_inst = 0;
        LirVReg indirect_fn = 0;
        if (rv->kind == KR_DYN_CALL) {
            /* ops[0] is dyn I ({ data, vt }); path = [node, slot]. */
            const uint32_t *path = cx->kp->paths.items + rv->aux;
            LirVReg dyn_addr = lower_place_addr(cx, &ops[0].place, NULL);
            if (cx->failed) return;
            LirVReg data_p = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = data_p, .a = dyn_addr });
            InstId devirt = devirtualize_dyn_call(cx, ops[0].type, path[0], path[1]);
            if (devirt) {
                direct_callee = get_or_emit_vt_method(cx, devirt);
                direct_inst = devirt;
            } else {
                LirVReg vt_p = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vt_p, .a = emit_add_off(cx, dyn_addr, 8) });
                vt_p = emit_vt_walk(cx, vt_p, path[0]);
                indirect_fn = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = indirect_fn,
                                         .a = emit_add_off(cx, vt_p, (uint64_t)path[1] * 8u) });
            }
            arg_regs[ai] = data_p;
            arg_tys[ai++] = LT_PTR;
        } else if (ops[0].kind == KO_FN) {
            if (try_inline_leaf_call(cx, st, ops[0].inst, ops, nargs, 0))
                return;
            require_inst(cx, ops[0].inst);
            direct_callee = inst_sym_name(cx->c, cx->kp, ops[0].inst);
            direct_inst = ops[0].inst;
        } else if (type_kind(cx->c, type_underlying(cx->c, ops[0].type)) == TY_EXTFN) {
            indirect_fn = lower_operand_scalar(cx, &ops[0]);
            if (cx->failed) return;
        } else {
            /* Function value / closure (bhop_fn: { fn, env }). */
            LirVReg fn_addr = lower_place_addr(cx, &ops[0].place, NULL);
            if (cx->failed) return;
            indirect_fn = new_vreg(cx);
            LirVReg env_p = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = indirect_fn, .a = fn_addr });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = env_p, .a = emit_add_off(cx, fn_addr, 8) });
            if (type_is_block(cx->c, type_underlying(cx->c, ops[0].type))) {
                InstId target = block_target(cx, &ops[0]);
                const KirBody *body = target ? find_body(cx->kp, target) : NULL;
                if (!body || !body->block_always_continues) {
                    LirVReg code = new_vreg(cx), ok = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = code, .a = env_p });
                    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I32, .cond = LC_EQ,
                                             .dst = ok, .a = code, .b = emit_const(cx, LT_I32, 0) });
                    emit_panic_if_false(cx, ok, st->span, "block-stopped", "a block was called again after it stopped");
                }
                if (target) {
                    if (try_inline_leaf_call(cx, st, target, ops, nargs, env_p)) return;
                    require_inst(cx, target);
                    direct_callee = inst_sym_name(cx->c, cx->kp, target);
                }
            }
            arg_regs[ai] = env_p;
            arg_tys[ai++] = LT_PTR;
        }

        for (uint32_t i = 0; i < nargs; i++) {
            const KirOperand *aop = &ops[1 + i];
            AbiClass pa = (is_extfn || sysv_c)
                ? (scalar_lir_type(cx->c, aop->type) != LT_VOID
                    ? (AbiClass){ .kind = ABI_SCALAR, .lt0 = scalar_lir_type(cx->c, aop->type) }
                    : (AbiClass){ .kind = ABI_INDIRECT })
                : abi_classify_param(cx->c, aop->type, false, false);
            if (arm64_c) {
                bool simd = !variadic || (cx->target->abi != TARGET_ABI_WINDOWS_ARM64 &&
                            !(cx->target->abi == TARGET_ABI_AAPCS64_DARWIN && i >= variadic->count));
                pa = arm64_c_record(cx->c, aop->type, pa, simd);
                if (pa.hfa.count && ai < 32)
                    arm64_hfa_signature(cx->c, &hfas, 32)->args[ai] = pa.hfa;
            }
            if ((is_extfn || sysv_c) && pa.kind == ABI_INDIRECT) {
                if (!type_layout(cx->c, aop->type, &pa.size, &pa.align) || pa.size == 0)
                    pa.kind = ABI_VOID;
            }
            if (pa.kind == ABI_VOID) continue;
            if (csig && pa.kind == ABI_INDIRECT) csig->args[ai] = aop->type;
            if (pa.kind == ABI_SCALAR) {
                if (ai >= 32) { lower_fail(cx, "calls with >32 register arguments"); return; }
                arg_regs[ai] = lower_operand_scalar(cx, aop);
                uint8_t ty = (uint8_t)pa.lt0;
                if (variadic && cx->target->abi == TARGET_ABI_WINDOWS_ARM64)
                    ty |= LARG_GPR;
                if (variadic && cx->target->abi == TARGET_ABI_AAPCS64_DARWIN && i >= variadic->count)
                    ty |= LARG_STACK8;
                arg_tys[ai++] = ty;
            } else if (pa.kind == ABI_REG_PAIR) {
                uint32_t need = (pa.lt1 != LT_VOID) ? 2u : 1u;
                bool pad = !variadic && arm64_pad_record(cx->target, pa, arg_tys, 0, ai, hfas);
                if (ai + need + pad > 32) { lower_fail(cx, "calls with >32 register arguments"); return; }
                if (pad) {
                    arg_regs[ai] = emit_const(cx, LT_I64, 0);
                    arg_tys[ai++] = LT_I64;
                }
                LirVReg w0 = 0, w1 = 0;
                if (type_kind(cx->c, type_underlying(cx->c, aop->type)) == TY_SLICE &&
                    (aop->kind == KO_COPY || aop->kind == KO_MOVE) &&
                    aop->place.base_kind == KB_LOCAL && aop->place.nproj == 0 &&
                    aop->place.base < cx->kb->locals.len &&
                    cx->param_slice_ptr_slot && cx->param_slice_len_slot &&
                    cx->param_slice_ptr_slot[aop->place.base] != UINT32_MAX &&
                    cx->param_slice_len_slot[aop->place.base] != UINT32_MAX) {
                    LirVReg pa0 = new_vreg(cx), la0 = new_vreg(cx);
                    w0 = new_vreg(cx); w1 = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa0, .slot = cx->param_slice_ptr_slot[aop->place.base] });
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = w0, .a = pa0 });
                    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = la0, .slot = cx->param_slice_len_slot[aop->place.base] });
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = w1, .a = la0 });
                } else {
                    LirVReg saddr = 0;
                    if (aop->kind == KO_COPY || aop->kind == KO_MOVE) {
                        saddr = lower_place_addr(cx, &aop->place, NULL);
                    } else {
                        LirSlotId tsid = cx->lf->slots.len;
                        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)pa.size, .align = (uint32_t)pa.align, .offset = 0 }));
                        saddr = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = saddr, .slot = tsid });
                        store_operand_into(cx, saddr, aop->type, aop);
                    }
                    if (cx->failed) return;
                    emit_abi_load_pair(cx, saddr, pa, &w0, &w1);
                }
                arg_regs[ai] = w0; arg_tys[ai++] = (uint8_t)pa.lt0;
                if (pa.lt1 != LT_VOID) { arg_regs[ai] = w1; arg_tys[ai++] = (uint8_t)pa.lt1; }
            } else {
                if (ai >= 32) { lower_fail(cx, "calls with >32 register arguments"); return; }
                /* An ARM64 C callee can modify its indirect by-value argument.
                 * Materialize a caller-owned copy just as for a constant. */
                bool copy_record = external_c && cx->target->arch == TARGET_ARCH_AARCH64;
                if (!copy_record && (aop->kind == KO_COPY || aop->kind == KO_MOVE)) {
                    arg_regs[ai] = lower_place_addr(cx, &aop->place, NULL);
                    arg_tys[ai++] = LT_PTR;
                } else {
                    LirSlotId tsid = cx->lf->slots.len;
                    vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)pa.size, .align = (uint32_t)pa.align, .offset = 0 }));
                    LirVReg taddr = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = taddr, .slot = tsid });
                    store_operand_into(cx, taddr, aop->type, aop);
                    arg_regs[ai] = taddr;
                    arg_tys[ai++] = LT_PTR;
                }
            }
            if (cx->failed) return;
        }
        if (rv->kind == KR_CALL && direct_inst && inst_tracks_caller(cx->c, cx->kp, direct_inst)) {
            emit_panic_site(cx, st->span, arg_regs + ai);
            arg_tys[ai++] = LT_PTR;
            arg_tys[ai++] = LT_I32;
            arg_tys[ai++] = LT_I32;
        }
        bool has_reg_ret = (rabi.kind == ABI_SCALAR || rabi.kind == ABI_REG_PAIR);
        LirVReg res = has_reg_ret ? new_vreg(cx) : 0;
        if (direct_callee) {
            emit_call_x8(cx, has_reg_ret ? rabi.lt0 : LT_VOID, res, c_sret, direct_callee, arg_regs, arg_tys, ai);
            if (direct_inst && cx->inst_is_readonly) {
                LirBlock *curb = &cx->lf->blocks.items[cx->cur_bb];
                if (curb->insts.len > 0 && curb->insts.items[curb->insts.len - 1].op == LI_CALL) {
                    LirInst *ci = &curb->insts.items[curb->insts.len - 1];
                    if (cx->inst_is_readonly[direct_inst]) {
                        if (rabi.kind != ABI_INDIRECT) {
                            ci->cond |= LCF_READONLY;
                        } else if (sret_tmp_addr != 0 ||
                                   (st->place.base_kind == KB_LOCAL && st->place.nproj == 0 &&
                                    !cx->kb->locals.items[st->place.base].by_pointer &&
                                    !cx->kb->locals.items[st->place.base].by_ref)) {
                            ci->cond |= LCF_RO_SRET;
                        }
                    } else {
                        if (cx->inst_is_argmemonly && cx->inst_is_argmemonly[direct_inst])
                            ci->cond |= LCF_ARG_MEM_ONLY;
                        if (cx->inst_is_argshallow && cx->inst_is_argshallow[direct_inst])
                            ci->cond |= LCF_ARG_SHALLOW;
                    }
                }
            }
        } else {
            emit_call_indirect(cx, has_reg_ret ? rabi.lt0 : LT_VOID, res, indirect_fn, arg_regs, arg_tys, ai);
            if (c_sret) {
                LirBlock *bb = &cx->lf->blocks.items[cx->cur_bb];
                bb->insts.items[bb->insts.len - 1].b = c_sret;
            }
        }
        if (hfas) {
            LirBlock *bb = &cx->lf->blocks.items[cx->cur_bb];
            bb->insts.items[bb->insts.len - 1].arm64_hfas = hfas;
        }
        if (csig) {
            LirBlock *bb = &cx->lf->blocks.items[cx->cur_bb];
            bb->insts.items[bb->insts.len - 1].c_signature = csig;
        }
        if (rabi.kind == ABI_REG_PAIR) {
            LirVReg res2 = emit_abi_get_ret1(cx, rabi);
            dst_addr = lower_place_addr(cx, &st->place, NULL);
            if (cx->failed) return;
            emit_abi_store_pair(cx, dst_addr, res, res2, rabi);
        } else if (sret_tmp_addr) {
            emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = dst_addr, .b = sret_tmp_addr, .imm = ret_sz });
        } else if (rabi.kind == ABI_SCALAR) {
            dst_addr = lower_place_addr(cx, &st->place, NULL);
            if (cx->failed) return;
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)rabi.lt0, .a = dst_addr, .b = res });
        }
        return;
    }

    if (rv->kind == KR_GPU_OP && rv->op >= KG_TILE_ZERO && rv->op <= KG_TILE_CAST_F16) {
        lir_lower_tile_gpu_op(cx, st);
        return;
    }

    if (dst_lt == LT_VOID) {
        if (st->place.base_kind == KB_LOCAL && st->place.nproj == 0 &&
            st->place.base > cx->kb->nparams && st->place.base < cx->kb->locals.len &&
            cx->param_is_ro_ptr[st->place.base] &&
            cx->local_slot[st->place.base] != cx->sret_slot &&
            rv->kind == KR_USE && rv->nops == 1) {
            const KirOperand *uop = &cx->kb->operands.items[rv->first_op];
            LirVReg saddr = lower_place_addr(cx, &uop->place, NULL);
            if (cx->failed) return;
            LirVReg dslot = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = dslot,
                                     .slot = cx->local_slot[st->place.base] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = dslot, .b = saddr });
            return;
        }
        uint64_t sz = 0, al = 1;
        if (!type_layout(cx->c, dst_ty, &sz, &al) || sz == 0)
            return;
        LirVReg daddr = lower_place_addr(cx, &st->place, NULL);
        if (cx->failed) return;

        if (rv->kind == KR_USE) {
            const KirOperand *uop = &cx->kb->operands.items[rv->first_op];
            /* NRVO no-op: moving a named return local aliased onto sret _0 into _0 itself. */
            if ((uop->kind == KO_MOVE || uop->kind == KO_COPY) &&
                st->place.base_kind == KB_LOCAL && st->place.nproj == 0 &&
                uop->place.base_kind == KB_LOCAL && uop->place.nproj == 0 &&
                st->place.base < cx->kb->locals.len && uop->place.base < cx->kb->locals.len &&
                cx->local_slot[st->place.base] == cx->local_slot[uop->place.base] &&
                cx->param_is_ro_ptr[st->place.base] == cx->param_is_ro_ptr[uop->place.base] &&
                !(rv->flags & KRF_RETAIN)) {
                return;
            }
            store_operand_into(cx, daddr, dst_ty, uop);
            if (!cx->failed && (rv->flags & KRF_RETAIN))
                emit_retain_at(cx, daddr, dst_ty);
            return;
        }
        if (rv->kind == KR_CAST) {
            const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
            if (rv->op == KC_BITS) {
                store_operand_into(cx, daddr, o0->type, o0);
                return;
            }
            TypeKind dk = type_kind(cx->c, dst_u);
            if (rv->op == KC_TRY && dk == TY_OPTIONAL) {
                TypeId elem_ty = type_elem(cx->c, dst_u);
                uint64_t voff = 0;
                if (!type_opt_layout(cx->c, dst_u, &voff)) { lower_fail(cx, "try_as opt layout"); return; }
                LirType elt = scalar_lir_type(cx->c, elem_ty);
                LirVReg a = lower_operand_scalar(cx, o0);
                if (cx->failed) return;
                LirVReg ok = 0;
                LirVReg v = emit_scalar_cast_value(cx, a, o0->type, elem_ty, true, st->span, &ok);
                if (cx->failed) return;
                emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = daddr, .b = ok });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = emit_add_off(cx, daddr, voff), .b = v });
                return;
            }
            if (dk == TY_VECTOR) {
                TypeId src_u = type_underlying(cx->c, o0->type);
                TypeId sety = type_elem(cx->c, src_u);
                TypeId dety = type_elem(cx->c, dst_u);
                uint64_t nl = type_get(cx->c, dst_u)->n;
                uint64_t sesz = 0, seal = 1, desz = 0, deal = 1;
                type_layout(cx->c, sety, &sesz, &seal);
                type_layout(cx->c, dety, &desz, &deal);
                LirType selt = scalar_lir_type(cx->c, sety);
                LirType delt = scalar_lir_type(cx->c, dety);
                LirVReg pa = materialize_agg_addr(cx, o0);
                if (cx->failed) return;
                bool chk = (rv->flags & KRF_CHECKED) != 0;
                for (uint64_t i = 0; i < nl; i++) {
                    LirVReg sv = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)selt, .dst = sv,
                                             .a = emit_add_off(cx, pa, i * sesz) });
                    LirVReg dv = emit_scalar_cast_value(cx, sv, sety, dety, chk, st->span, NULL);
                    if (cx->failed) return;
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)delt,
                                             .a = emit_add_off(cx, daddr, i * desz), .b = dv });
                }
                return;
            }
            TypeId src_u = type_underlying(cx->c, o0->type);
            LirType slt = scalar_lir_type(cx->c, o0->type);
            if (is_wide_integer(dst_u)) {
                WideInt value;
                TypeId enum_base = type_c_enum_int(cx->c, src_u);
                if (enum_base) src_u = enum_base;
                bool src_signed = is_signed_type(cx->c, src_u);
                if (is_wide_integer(src_u)) {
                    LirVReg src = wide_operand_addr(cx, o0);
                    if (cx->failed) return;
                    value = load_wide_int(cx, src);
                } else if (src_u == TY_F32 || src_u == TY_F64) {
                    LirVReg fv = lower_operand_scalar(cx, o0);
                    if (cx->failed) return;
                    if (src_u == TY_F32) {
                        LirVReg widened = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_FEXT, .ty = LT_F64, .src_ty = LT_F32,
                                                 .dst = widened, .a = fv });
                        fv = widened;
                    }
                    LirVReg args[6] = { daddr, fv, emit_const(cx, LT_I8, dk == TY_I128) };
                    emit_panic_site(cx, st->span, args + 3);
                    const uint8_t types[] = { LT_PTR, LT_F64, LT_I8, LT_PTR, LT_I32, LT_I32 };
                    emit_call(cx, LT_VOID, 0, "bhop_native_wide_from_f64", args, types, 6);
                    return;
                } else {
                    if (!type_is_integer(src_u) && src_u != TY_CHAR && src_u != TY_BOOL) {
                        lower_fail(cx, "non-integer cast to a 128-bit integer");
                        return;
                    }
                    value.lo = lower_operand_scalar(cx, o0);
                    if (cx->failed) return;
                    if (lir_type_bits(slt) < 64) {
                        LirVReg extended = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = src_signed ? LI_SEXT : LI_ZEXT, .ty = LT_I64,
                                                 .src_ty = (uint8_t)slt, .dst = extended, .a = value.lo });
                        value.lo = extended;
                    }
                    LirVReg sign = emit_const(cx, LT_I64, 0);
                    if (src_signed) {
                        sign = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_ASHR, .ty = LT_I64, .dst = sign,
                                                 .a = value.lo, .b = emit_const(cx, LT_I64, 63) });
                    }
                    value.hi = sign;
                }
                if (rv->op != KC_BITS && src_signed != (dk == TY_I128) && (src_signed || is_wide_integer(src_u))) {
                    LirVReg ok = compare_i64(cx, LC_SGE, value.hi, emit_const(cx, LT_I64, 0));
                    check_cast(cx, ok, st->span, "value out of range for the type");
                }
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = daddr, .b = value.lo });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = value.hi });
                return;
            }
            store_operand_into(cx, daddr, dst_ty, o0);
            return;
        }
        if (rv->kind == KR_UNARY && is_wide_integer(dst_u)) {
            const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
            LirVReg pa = wide_operand_addr(cx, o0);
            if (cx->failed) return;
            WideInt a = load_wide_int(cx, pa);
            LirVReg rlo = new_vreg(cx), rhi = new_vreg(cx);
            if (rv->op == UOP_BITNOT) {
                emit_inst(cx, (LirInst){ .op = LI_NOT, .ty = LT_I64, .dst = rlo, .a = a.lo });
                emit_inst(cx, (LirInst){ .op = LI_NOT, .ty = LT_I64, .dst = rhi, .a = a.hi });
            } else if (rv->op == UOP_NEG) {
                if ((rv->flags & KRF_CHECKED) && dst_u == TY_I128) {
                    WideInt min128 = { emit_const(cx, LT_I64, 0),
                                       emit_const(cx, LT_I64, 0x8000000000000000ULL) };
                    LirVReg is_min = compare_wide_int(cx, BOP_EQ, false, a, min128);
                    LirVReg ok = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = LT_I8, .dst = ok, .a = is_min,
                                             .b = emit_const(cx, LT_I8, 1) });
                    emit_panic_if_false(cx, ok, st->span, "integer-overflow", "arithmetic overflow");
                }
                LirVReg zero = emit_const(cx, LT_I64, 0);
                emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = rlo, .a = zero, .b = a.lo });
                LirVReg b8 = new_vreg(cx), b64 = new_vreg(cx), nhi = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_NE,
                                         .dst = b8, .a = a.lo, .b = zero });
                emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = LT_I8, .dst = b64, .a = b8 });
                emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = nhi, .a = zero, .b = a.hi });
                emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = rhi, .a = nhi, .b = b64 });
            } else if (rv->op == UOP_SWAP_BYTES) {
                LirVReg b64 = emit_const(cx, LT_I32, 64);
                uint8_t ts[2] = { LT_I64, LT_I32 };
                LirVReg a1[2] = { a.hi, b64 };
                emit_call(cx, LT_I64, rlo, "bhop_bswap_fn", a1, ts, 2);
                LirVReg a2[2] = { a.lo, b64 };
                emit_call(cx, LT_I64, rhi, "bhop_bswap_fn", a2, ts, 2);
            } else {
                lower_fail(cx, "unsupported 128-bit unary op");
                return;
            }
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = daddr, .b = rlo });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = rhi });
            return;
        }
        if (rv->kind == KR_BINARY && is_wide_integer(dst_u)) {
            const KirOperand *left = &cx->kb->operands.items[rv->first_op];
            const KirOperand *right = left + 1;
            const char arith_ops[] = {
                [BOP_ADD] = '+', [BOP_SUB] = '-', [BOP_MUL] = '*',
                [BOP_DIV] = '/', [BOP_REM] = '%', [BOP_MUL_WRAP] = 'w',
            };
            if (rv->op < sizeof arith_ops && arith_ops[rv->op]) {
                lower_wide_arith(cx, daddr, arith_ops[rv->op], left, right, st->span);
                return;
            }
            if (rv->op == BOP_ROTATE_LEFT || rv->op == BOP_ROTATE_RIGHT) {
                LirVReg pa = wide_operand_addr(cx, left);
                LirVReg n32 = lower_operand_scalar(cx, right);
                if (cx->failed) return;
                WideInt a = load_wide_int(cx, pa);
                LirVReg n64 = new_vreg(cx), r = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = LT_I32, .dst = n64, .a = n32 });
                emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I64, .dst = r, .a = n64, .b = emit_const(cx, LT_I64, 127) });
                if (rv->op == BOP_ROTATE_RIGHT) {
                    LirVReg sub = new_vreg(cx), r2 = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = sub, .a = emit_const(cx, LT_I64, 128), .b = r });
                    emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I64, .dst = r2, .a = sub, .b = emit_const(cx, LT_I64, 127) });
                    r = r2;
                }
                LirVReg swap = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE,
                                         .dst = swap, .a = r, .b = emit_const(cx, LT_I64, 64) });
                LirVReg slo = emit_select(cx, LT_I64, swap, a.hi, a.lo);
                LirVReg shi = emit_select(cx, LT_I64, swap, a.lo, a.hi);
                LirVReg k = new_vreg(cx), inv0 = new_vreg(cx), inv = new_vreg(cx), k0 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I64, .dst = k, .a = r, .b = emit_const(cx, LT_I64, 63) });
                emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = inv0, .a = emit_const(cx, LT_I64, 64), .b = k });
                emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I64, .dst = inv, .a = inv0, .b = emit_const(cx, LT_I64, 63) });
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_EQ,
                                         .dst = k0, .a = k, .b = emit_const(cx, LT_I64, 0) });
                LirVReg l1 = new_vreg(cx), l2 = new_vreg(cx), lm = new_vreg(cx);
                LirVReg h1 = new_vreg(cx), h2 = new_vreg(cx), hm = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = l1, .a = slo, .b = k });
                emit_inst(cx, (LirInst){ .op = LI_LSHR, .ty = LT_I64, .dst = l2, .a = shi, .b = inv });
                emit_inst(cx, (LirInst){ .op = LI_OR, .ty = LT_I64, .dst = lm, .a = l1, .b = l2 });
                LirVReg rlo = emit_select(cx, LT_I64, k0, slo, lm);
                emit_inst(cx, (LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = h1, .a = shi, .b = k });
                emit_inst(cx, (LirInst){ .op = LI_LSHR, .ty = LT_I64, .dst = h2, .a = slo, .b = inv });
                emit_inst(cx, (LirInst){ .op = LI_OR, .ty = LT_I64, .dst = hm, .a = h1, .b = h2 });
                LirVReg rhi = emit_select(cx, LT_I64, k0, shi, hm);
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = daddr, .b = rlo });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = rhi });
                return;
            }
            if (rv->op == BOP_SHL || rv->op == BOP_SHR) {
                LirVReg pa = wide_operand_addr(cx, left);
                TypeId ru = type_underlying(cx->c, right->type);
                LirVReg sh64 = 0;
                if (is_wide_integer(ru)) {
                    LirVReg pb = wide_operand_addr(cx, right);
                    if (cx->failed) return;
                    WideInt b = load_wide_int(cx, pb);
                    if (rv->flags & KRF_CHECKED) {
                        LirVReg ok = compare_wide_int(cx, BOP_LT, ru == TY_I128, b,
                                                      (WideInt){ emit_const(cx, LT_I64, 128), emit_const(cx, LT_I64, 0) });
                        if (ru == TY_I128) {
                            LirVReg nn = compare_wide_int(cx, BOP_GE, true, b,
                                                          (WideInt){ emit_const(cx, LT_I64, 0), emit_const(cx, LT_I64, 0) });
                            ok = combine_bool(cx, LI_AND, ok, nn);
                        }
                        emit_panic_if_false(cx, ok, st->span, "shift-out-of-range", "shift amount out of range");
                    }
                    sh64 = b.lo;
                } else {
                    LirVReg b = lower_operand_scalar(cx, right);
                    if (cx->failed) return;
                    LirType rlt = scalar_lir_type(cx->c, right->type);
                    bool rsgn = is_signed_type(cx->c, right->type);
                    sh64 = b;
                    if (lir_type_bits(rlt) < 64) {
                        sh64 = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = rsgn ? LI_SEXT : LI_ZEXT, .ty = LT_I64,
                                                 .src_ty = (uint8_t)rlt, .dst = sh64, .a = b });
                    }
                    if (rv->flags & KRF_CHECKED) {
                        LirVReg ok = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULT,
                                                 .dst = ok, .a = sh64, .b = emit_const(cx, LT_I64, 128) });
                        emit_panic_if_false(cx, ok, st->span, "shift-out-of-range", "shift amount out of range");
                    }
                }
                if (cx->failed) return;
                WideInt a = load_wide_int(cx, pa);
                LirVReg lt64 = new_vreg(cx), k = new_vreg(cx), inv0 = new_vreg(cx), inv = new_vreg(cx), k0 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULT,
                                         .dst = lt64, .a = sh64, .b = emit_const(cx, LT_I64, 64) });
                emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I64, .dst = k, .a = sh64, .b = emit_const(cx, LT_I64, 63) });
                emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = inv0, .a = emit_const(cx, LT_I64, 64), .b = k });
                emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I64, .dst = inv, .a = inv0, .b = emit_const(cx, LT_I64, 63) });
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_EQ,
                                         .dst = k0, .a = k, .b = emit_const(cx, LT_I64, 0) });
                LirVReg rlo = 0, rhi = 0;
                if (rv->op == BOP_SHL) {
                    LirVReg lo_s = new_vreg(cx), hi_s = new_vreg(cx), carry_raw = new_vreg(cx);
                    LirVReg hi_lt = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = lo_s, .a = a.lo, .b = k });
                    emit_inst(cx, (LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = hi_s, .a = a.hi, .b = k });
                    emit_inst(cx, (LirInst){ .op = LI_LSHR, .ty = LT_I64, .dst = carry_raw, .a = a.lo, .b = inv });
                    LirVReg carry = emit_select(cx, LT_I64, k0, emit_const(cx, LT_I64, 0), carry_raw);
                    emit_inst(cx, (LirInst){ .op = LI_OR, .ty = LT_I64, .dst = hi_lt, .a = hi_s, .b = carry });
                    rlo = emit_select(cx, LT_I64, lt64, lo_s, emit_const(cx, LT_I64, 0));
                    rhi = emit_select(cx, LT_I64, lt64, hi_lt, lo_s);
                } else {
                    uint8_t hi_op = dst_u == TY_I128 ? LI_ASHR : LI_LSHR;
                    LirVReg lo_s = new_vreg(cx), hi_s = new_vreg(cx), carry_raw = new_vreg(cx);
                    LirVReg lo_lt = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LSHR, .ty = LT_I64, .dst = lo_s, .a = a.lo, .b = k });
                    emit_inst(cx, (LirInst){ .op = hi_op, .ty = LT_I64, .dst = hi_s, .a = a.hi, .b = k });
                    emit_inst(cx, (LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = carry_raw, .a = a.hi, .b = inv });
                    LirVReg carry = emit_select(cx, LT_I64, k0, emit_const(cx, LT_I64, 0), carry_raw);
                    emit_inst(cx, (LirInst){ .op = LI_OR, .ty = LT_I64, .dst = lo_lt, .a = lo_s, .b = carry });
                    LirVReg sign_fill = emit_const(cx, LT_I64, 0);
                    if (dst_u == TY_I128) {
                        sign_fill = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_ASHR, .ty = LT_I64, .dst = sign_fill,
                                                 .a = a.hi, .b = emit_const(cx, LT_I64, 63) });
                    }
                    rlo = emit_select(cx, LT_I64, lt64, lo_lt, hi_s);
                    rhi = emit_select(cx, LT_I64, lt64, hi_s, sign_fill);
                }
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = daddr, .b = rlo });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = rhi });
                return;
            }
            LirVReg pa = wide_operand_addr(cx, left), pb = wide_operand_addr(cx, right);
            if (cx->failed) return;
            WideInt a = load_wide_int(cx, pa), b = load_wide_int(cx, pb);
            LirVReg alo = a.lo, ahi = a.hi, blo = b.lo, bhi = b.hi;
            LirVReg rlo = new_vreg(cx), rhi = new_vreg(cx);
            if (rv->op == BOP_ADD_WRAP) {
                emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = rlo, .a = alo, .b = blo });
                LirVReg c8 = new_vreg(cx), c64 = new_vreg(cx), t = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULT,
                                         .dst = c8, .a = rlo, .b = alo });
                emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = LT_I8, .dst = c64, .a = c8 });
                emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = t, .a = ahi, .b = bhi });
                emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = rhi, .a = t, .b = c64 });
            } else if (rv->op == BOP_SUB_WRAP) {
                emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = rlo, .a = alo, .b = blo });
                LirVReg c8 = new_vreg(cx), c64 = new_vreg(cx), t = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULT,
                                         .dst = c8, .a = alo, .b = blo });
                emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = LT_I8, .dst = c64, .a = c8 });
                emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = t, .a = ahi, .b = bhi });
                emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = rhi, .a = t, .b = c64 });
            } else if (rv->op == BOP_BIT_AND || rv->op == BOP_BIT_OR || rv->op == BOP_BIT_XOR) {
                uint8_t op = rv->op == BOP_BIT_AND ? LI_AND : rv->op == BOP_BIT_OR ? LI_OR : LI_XOR;
                emit_inst(cx, (LirInst){ .op = op, .ty = LT_I64, .dst = rlo, .a = alo, .b = blo });
                emit_inst(cx, (LirInst){ .op = op, .ty = LT_I64, .dst = rhi, .a = ahi, .b = bhi });
            } else {
                lower_fail(cx, "unsupported 128-bit binary op");
                return;
            }
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = daddr, .b = rlo });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = rhi });
            return;
        }
        if (rv->kind == KR_AGGREGATE) {
            TypeKind dk = type_kind(cx->c, dst_u);
            if (dk == TY_UNION) {
                emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
                if (rv->nops) {
                    TypeId field = decl_field(cx->c, type_decl(cx->c, dst_u), rv->op)->type;
                    store_operand_into(cx, daddr, field, &cx->kb->operands.items[rv->first_op]);
                }
                return;
            }
            if (dk == TY_RANGE) {
                if (rv->nops != TYPE_RANGE_FIELDS) {
                    lower_fail(cx, "range aggregate operand count");
                    return;
                }
                for (uint32_t i = 0; i < TYPE_RANGE_FIELDS; i++) {
                    uint64_t off;
                    TypeId field_ty;
                    if (!type_range_field_offset(cx->c, dst_u, i, &off, &field_ty)) {
                        lower_fail(cx, "range aggregate field offset");
                        return;
                    }
                    store_operand_into(cx, emit_add_off(cx, daddr, off), field_ty,
                                       &cx->kb->operands.items[rv->first_op + i]);
                    if (cx->failed) return;
                }
                return;
            }
            if (dk == TY_STRUCT || dk == TY_TUPLE) {
                uint32_t expected = (dk == TY_STRUCT)
                    ? decl_get(cx->c, type_get(cx->c, dst_u)->a)->count
                    : type_list_len(cx->c, dst_u);
                if (rv->nops < expected)
                    emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
                for (uint32_t i = 0; i < rv->nops; i++) {
                    uint64_t off = 0; TypeId fty = 0;
                    bool ok = dk == TY_STRUCT
                        ? type_struct_field_offset(cx->c, dst_ty, i, &off, &fty)
                        : type_tuple_elem_offset(cx->c, dst_ty, i, &off, &fty);
                    if (!ok) { lower_fail(cx, "aggregate field offset"); return; }
                    store_operand_into(cx, emit_add_off(cx, daddr, off), fty, &cx->kb->operands.items[rv->first_op + i]);
                    if (cx->failed) return;
                }
                return;
            }
            if (dk == TY_ARRAY || dk == TY_VECTOR) {
                TypeId ety = type_elem(cx->c, dst_u);
                uint64_t esz = 0, eal = 1;
                if (!type_layout(cx->c, ety, &esz, &eal)) { lower_fail(cx, "array elem layout"); return; }
                uint64_t n = type_get(cx->c, dst_u)->n;
                if (rv->nops == 0) {
                    emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
                } else if (rv->nops == 1 && n > 1) {
                    /* Vector splat: use native LI_VDUP for 128-bit i32/u32/f32/f64 vectors. */
                    LirType elt = scalar_lir_type(cx->c, ety);
                    if (dk == TY_VECTOR && sz == 16 && (elt == LT_I32 || elt == LT_F32 || elt == LT_F64)) {
                        LirVReg sv = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op]);
                        if (cx->failed) return;
                        LirVReg vr = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_VDUP, .ty = LT_V128, .src_ty = (uint8_t)elt, .dst = vr, .a = sv });
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_V128, .a = daddr, .b = vr });
                        return;
                    }
                    for (uint64_t i = 0; i < n; i++) {
                        store_operand_into(cx, emit_add_off(cx, daddr, i * esz), ety,
                                           &cx->kb->operands.items[rv->first_op]);
                        if (cx->failed) return;
                    }
                } else {
                    for (uint32_t i = 0; i < rv->nops; i++) {
                        store_operand_into(cx, emit_add_off(cx, daddr, (uint64_t)i * esz), ety,
                                           &cx->kb->operands.items[rv->first_op + i]);
                        if (cx->failed) return;
                    }
                }
                return;
            }
            if (dk == TY_COMPLEX) {
                TypeId ety = type_elem(cx->c, dst_u);
                uint64_t esz = 0, eal = 1;
                if (!type_layout(cx->c, ety, &esz, &eal)) { lower_fail(cx, "complex elem layout"); return; }
                if (rv->nops < 2)
                    emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
                for (uint32_t i = 0; i < rv->nops && i < 2; i++) {
                    store_operand_into(cx, emit_add_off(cx, daddr, (uint64_t)i * esz), ety,
                                       &cx->kb->operands.items[rv->first_op + i]);
                    if (cx->failed) return;
                }
                return;
            }
            if (dk == TY_ENUM) {
                TypeId tag_ty = 0; uint64_t poff = 0;
                if (!type_enum_layout(cx->c, dst_u, &tag_ty, &poff)) { lower_fail(cx, "enum layout"); return; }
                const Variant *var = decl_variant(cx->c, type_get(cx->c, dst_u)->a, rv->op);
                if (rv->nops < var->field_count)
                    emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
                LirType tlt = scalar_lir_type(cx->c, tag_ty);
                LirVReg tv = emit_const(cx, tlt, rv->op);
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)tlt, .a = daddr, .b = tv });
                for (uint32_t i = 0; i < rv->nops; i++) {
                    uint64_t foff = 0; TypeId fty = 0;
                    if (!type_variant_field_offset(cx->c, dst_u, rv->op, i, &foff, &fty)) {
                        lower_fail(cx, "enum variant field offset");
                        return;
                    }
                    const Field *fp = &cx->c->prog->fields.items[var->first_field + i];
                    if (fp->indirect) {
                        uint64_t fsz = 0, fal = 1;
                        type_layout(cx->c, fty, &fsz, &fal);
                        LirSlotId tsid = cx->lf->slots.len;
                        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){
                            .size = (uint32_t)(fsz ? fsz : 1), .align = (uint32_t)fal, .offset = 0,
                        }));
                        LirVReg taddr = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = taddr, .slot = tsid });
                        store_operand_into(cx, taddr, fty, &cx->kb->operands.items[rv->first_op + i]);
                        LirVReg a[3] = { taddr, emit_const(cx, LT_I64, fsz), emit_const(cx, LT_I64, fal) };
                        uint8_t t[3] = { LT_PTR, LT_I64, LT_I64 };
                        LirVReg box = new_vreg(cx);
                        emit_call(cx, LT_PTR, box, "bhop_box_new", a, t, 3);
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, daddr, poff + foff), .b = box });
                    } else {
                        store_operand_into(cx, emit_add_off(cx, daddr, poff + foff), fty,
                                           &cx->kb->operands.items[rv->first_op + i]);
                    }
                    if (cx->failed) return;
                }
                return;
            }
            if (dk == TY_PAYLOAD) {
                const Type *ty = type_get(cx->c, dst_u);
                const Variant *var = decl_variant(cx->c, ty->a, (uint32_t)ty->n);
                if (rv->nops < var->field_count)
                    emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
                for (uint32_t i = 0; i < rv->nops; i++) {
                    uint64_t foff = 0; TypeId fty = 0;
                    if (!type_variant_field_offset(cx->c, dst_u, 0, i, &foff, &fty)) {
                        lower_fail(cx, "payload aggregate field offset");
                        return;
                    }
                    const Field *fp = &cx->c->prog->fields.items[var->first_field + i];
                    if (fp->indirect) {
                        uint64_t fsz = 0, fal = 1;
                        type_layout(cx->c, fty, &fsz, &fal);
                        LirSlotId tsid = cx->lf->slots.len;
                        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){
                            .size = (uint32_t)(fsz ? fsz : 1), .align = (uint32_t)fal, .offset = 0,
                        }));
                        LirVReg taddr = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = taddr, .slot = tsid });
                        store_operand_into(cx, taddr, fty, &cx->kb->operands.items[rv->first_op + i]);
                        LirVReg a[3] = { taddr, emit_const(cx, LT_I64, fsz), emit_const(cx, LT_I64, fal) };
                        uint8_t t[3] = { LT_PTR, LT_I64, LT_I64 };
                        LirVReg box = new_vreg(cx);
                        emit_call(cx, LT_PTR, box, "bhop_box_new", a, t, 3);
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, daddr, foff), .b = box });
                    } else {
                        store_operand_into(cx, emit_add_off(cx, daddr, foff), fty,
                                           &cx->kb->operands.items[rv->first_op + i]);
                    }
                    if (cx->failed) return;
                }
                return;
            }
            if (dk == TY_MATRIX) {
                uint32_t rows = (uint32_t)(type_get(cx->c, dst_u)->n & 0xFFu);
                uint32_t cols = (uint32_t)(type_get(cx->c, dst_u)->n >> 8);
                TypeId col_ty = type_vector(cx->c, type_elem(cx->c, dst_u), rows);
                uint64_t csz = 0, cal = 1;
                if (!type_layout(cx->c, col_ty, &csz, &cal)) { lower_fail(cx, "matrix col layout"); return; }
                if (rv->nops < cols)
                    emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
                for (uint32_t i = 0; i < rv->nops; i++) {
                    store_operand_into(cx, emit_add_off(cx, daddr, (uint64_t)i * csz), col_ty,
                                       &cx->kb->operands.items[rv->first_op + i]);
                    if (cx->failed) return;
                }
                return;
            }
            if (rv->nops == 0) {
                emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
                return;
            }
        }
        if (rv->kind == KR_DYN_SLICE) {
            const KirOperand *o = &cx->kb->operands.items[rv->first_op];
            LirVReg saddr = 0;
            if (o->kind == KO_COPY || o->kind == KO_MOVE) {
                saddr = lower_place_addr(cx, &o->place, NULL);
            } else {
                LirSlotId ts = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 16, .align = 8, .offset = 0 }));
                saddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = saddr, .slot = ts });
                store_operand_into(cx, saddr, o->type, o);
            }
            if (cx->failed) return;
            LirVReg src_ptr = new_vreg(cx), len = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = src_ptr, .a = saddr });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = len, .a = emit_add_off(cx, saddr, 8) });
            if (!rv->aux || rv->aux >= cx->kp->vtnodes.len) {
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = src_ptr });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = len });
                return;
            }
            LirSlotId buf_slot = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 32 * 16, .align = 8, .offset = 0 }));
            LirSlotId ptr_slot = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            LirSlotId idx_slot = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));

            LirVReg stk_buf = new_vreg(cx), ptr_addr = new_vreg(cx), idx_addr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = stk_buf, .slot = buf_slot });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ptr_addr, .slot = ptr_slot });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = ptr_addr, .b = stk_buf });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = idx_addr, .slot = idx_slot });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = idx_addr, .b = emit_const(cx, LT_I64, 0) });

            LirVReg need_heap = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGT,
                                     .dst = need_heap, .a = len, .b = emit_const(cx, LT_I64, 32) });
            LirBlockId heap_bb = new_block(cx);
            LirBlockId loop_hdr = new_block(cx);
            LirBlockId loop_body = new_block(cx);
            LirBlockId loop_done = new_block(cx);
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = need_heap, .target = heap_bb, .other = loop_hdr,
            };

            cx->cur_bb = heap_bb;
            LirVReg bytes = new_vreg(cx), hbuf = new_vreg(cx), ptr_addr_h = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = bytes, .a = len, .b = emit_const(cx, LT_I64, 16) });
            uint8_t mt = LT_I64;
            emit_call(cx, LT_PTR, hbuf, "malloc", &bytes, &mt, 1);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ptr_addr_h, .slot = ptr_slot });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = ptr_addr_h, .b = hbuf });
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = loop_hdr };

            cx->cur_bb = loop_hdr;
            LirVReg idx_addr_l = new_vreg(cx), k = new_vreg(cx), cont = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = idx_addr_l, .slot = idx_slot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = k, .a = idx_addr_l });
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULT,
                                     .dst = cont, .a = k, .b = len });
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = cont, .target = loop_body, .other = loop_done,
            };

            cx->cur_bb = loop_body;
            LirVReg ptr_addr_b = new_vreg(cx), dst_buf = new_vreg(cx), off = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ptr_addr_b, .slot = ptr_slot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = dst_buf, .a = ptr_addr_b });
            emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = off, .a = k, .b = emit_const(cx, LT_I64, 16) });
            LirVReg s_elem = new_vreg(cx), d_elem = new_vreg(cx), data = new_vreg(cx), vt = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = s_elem, .a = src_ptr, .b = off });
            emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = d_elem, .a = dst_buf, .b = off });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = data, .a = s_elem });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vt, .a = emit_add_off(cx, s_elem, 8) });
            LirVReg sub_vt = emit_vt_walk(cx, vt, rv->aux);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = d_elem, .b = data });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, d_elem, 8), .b = sub_vt });
            LirVReg k1 = new_vreg(cx), idx_addr_b = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = k1, .a = k, .b = emit_const(cx, LT_I64, 1) });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = idx_addr_b, .slot = idx_slot });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = idx_addr_b, .b = k1 });
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = loop_hdr };

            cx->cur_bb = loop_done;
            LirVReg ptr_addr_d = new_vreg(cx), out_buf = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ptr_addr_d, .slot = ptr_slot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = out_buf, .a = ptr_addr_d });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = out_buf });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = len });
            return;
        }
        if (rv->kind == KR_OPT_SOME) {
            if (type_opt_niche(cx->c, dst_u)) {
                store_operand_into(cx, daddr, type_elem(cx->c, dst_u),
                                   &cx->kb->operands.items[rv->first_op]);
                return;
            }
            uint64_t voff = 0;
            if (!type_opt_layout(cx->c, dst_u, &voff)) { lower_fail(cx, "opt layout"); return; }
            LirVReg one = emit_const(cx, LT_I8, 1);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = daddr, .b = one });
            store_operand_into(cx, emit_add_off(cx, daddr, voff), type_elem(cx->c, dst_u),
                               &cx->kb->operands.items[rv->first_op]);
            return;
        }
        if (rv->kind == KR_OPT_NULL) {
            if (type_opt_niche(cx->c, dst_u)) {
                emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
                return;
            }
            LirVReg zero = emit_const(cx, LT_I8, 0);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = daddr, .b = zero });
            return;
        }
        if (rv->kind == KR_TO_ERROR) {
            const KirOperand *source = &cx->kb->operands.items[rv->first_op];
            bool boxed = false;
            LirVReg value = 0, box = new_vreg(cx);
            if (source->kind == KO_MOVE)
                value = lower_place_addr_ex(cx, &source->place, NULL, true, NULL, &boxed);
            if (boxed) {
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = box, .a = value });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = value, .b = emit_const(cx, LT_PTR, 0) });
            } else {
                uint64_t size, align;
                if (!type_layout(cx->c, source->type, &size, &align)) {
                    lower_fail(cx, "erased error layout");
                    return;
                }
                LirSlotId slot = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = size ? size : 1, .align = align }));
                value = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = value, .slot = slot });
                store_operand_into(cx, value, source->type, source);
                LirVReg drop = emit_const(cx, LT_PTR, 0);
                if (rv->op) {
                    require_drop(cx, rv->op);
                    drop = emit_sym_addr(cx, drop_sym_name(cx->c, rv->op));
                }
                LirVReg args[] = { value, emit_const(cx, LT_I64, size), emit_const(cx, LT_I64, align),
                                   drop, drop, emit_const(cx, LT_PTR, 0),
                                   emit_const(cx, LT_I64, cn_error_tid(cx->c, source->type)) };
                uint8_t tys[] = { LT_PTR, LT_I64, LT_I64, LT_PTR, LT_PTR, LT_PTR, LT_I64 };
                emit_call(cx, LT_PTR, box, "bhop_errbox_new", args, tys, 7);
            }
            const char *fmt = rv->aux ? get_or_emit_fmt(cx, rv->aux) : get_or_emit_type_fmt(cx, source->type);
            LirVReg cancelled = rv->nops == 2 ? lower_operand_scalar(cx, source + 1) : emit_const(cx, LT_I8, 0);
            LirVReg args[] = { daddr, box, emit_sym_addr(cx, fmt), cancelled };
            uint8_t tys[] = { LT_PTR, LT_PTR, LT_PTR, LT_I8 };
            emit_call(cx, LT_VOID, 0, "bhop_error_from_box", args, tys, 4);
            return;
        }
        if (rv->kind == KR_ERR_OK) {
            uint64_t poff = 0;
            if (!type_err_layout(cx->c, dst_u, &poff)) { lower_fail(cx, "err layout"); return; }
            /* Only zero the header (err=0, trace=0); kir_forward_moves may have
             * already constructed the ok payload in place when rv->nops == 0. */
            emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = poff });
            if (rv->nops > 0)
                store_operand_into(cx, emit_add_off(cx, daddr, poff), type_elem(cx->c, dst_u),
                                   &cx->kb->operands.items[rv->first_op]);
            return;
        }
        if (rv->kind == KR_ERR_FAIL) {
            uint64_t poff = 0;
            if (!type_err_layout(cx->c, dst_u, &poff)) { lower_fail(cx, "err layout"); return; }
            TypeId ety = type_err(cx->c, dst_u);
            emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = poff });
            LirVReg one = emit_const(cx, LT_I8, 1);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = daddr, .b = one });
            if (type_error_boxed(cx->c, ety)) {
                uint64_t esz = 0, eal = 1;
                type_layout(cx->c, ety, &esz, &eal);
                LirSlotId tsid = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){
                    .size = (uint32_t)(esz ? esz : 1), .align = (uint32_t)eal, .offset = 0,
                }));
                LirVReg taddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = taddr, .slot = tsid });
                store_operand_into(cx, taddr, ety, &cx->kb->operands.items[rv->first_op]);
                LirVReg dptr = emit_const(cx, LT_PTR, 0);
                if (rv->op) {
                    require_drop(cx, rv->op);
                    dptr = emit_sym_addr(cx, drop_sym_name(cx->c, rv->op));
                }
                LirVReg a[7] = { taddr, emit_const(cx, LT_I64, esz), emit_const(cx, LT_I64, eal),
                                 dptr, dptr, boxed_error_retain_fn(cx, ety), emit_const(cx, LT_I64, cn_error_tid(cx->c, ety)) };
                uint8_t t[7] = { LT_PTR, LT_I64, LT_I64, LT_PTR, LT_PTR, LT_PTR, LT_I64 };
                LirVReg box = new_vreg(cx);
                emit_call(cx, LT_PTR, box, "bhop_errbox_new", a, t, 7);
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, daddr, poff), .b = box });
            } else {
                store_operand_into(cx, emit_add_off(cx, daddr, poff), ety,
                                   &cx->kb->operands.items[rv->first_op]);
            }
            return;
        }
        if (rv->kind == KR_SLICE) {
            TypeId src_ty = 0;
            LirVReg base_ptr = 0;
            LirVReg src_len = 0;
            TypeId elem_ty = TY_U8;
            if (rv->place.base_kind == KB_LOCAL && rv->place.nproj == 0 &&
                cx->param_slice_ptr_slot && cx->param_slice_ptr_slot[rv->place.base] != UINT32_MAX) {
                src_ty = cx->kb->locals.items[rv->place.base].type;
                TypeId su = type_underlying(cx->c, src_ty);
                elem_ty = type_kind(cx->c, su) == TY_STR ? TY_U8 : type_elem(cx->c, su);
                LirVReg ps = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ps,
                                         .slot = cx->param_slice_ptr_slot[rv->place.base] });
                base_ptr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = base_ptr, .a = ps });
                LirVReg ls = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ls,
                                         .slot = cx->param_slice_len_slot[rv->place.base] });
                src_len = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = src_len, .a = ls });
            } else {
                LirVReg saddr = lower_place_addr(cx, &rv->place, &src_ty);
                if (cx->failed) return;
                TypeId su = type_underlying(cx->c, src_ty);
                base_ptr = saddr;
                if (type_kind(cx->c, su) == TY_ARRAY) {
                    elem_ty = type_elem(cx->c, su);
                    src_len = emit_const(cx, LT_I64, type_get(cx->c, su)->n);
                } else if (type_kind(cx->c, su) == TY_SLICE || type_kind(cx->c, su) == TY_STR) {
                    elem_ty = type_kind(cx->c, su) == TY_STR ? TY_U8 : type_elem(cx->c, su);
                    base_ptr = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = base_ptr, .a = saddr });
                    src_len = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = src_len, .a = emit_add_off(cx, saddr, 8) });
                }
            }
            LirVReg lo = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op]);
            LirVReg hi = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op + 1]);
            if (cx->failed) return;
            if (src_len) {
                LirVReg len1 = new_vreg(cx), hi1 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = len1, .a = src_len, .b = emit_const(cx, LT_I64, 1) });
                emit_inst(cx, (LirInst){ .op = LI_CHECK_BOUNDS, .ty = LT_VOID, .a = hi, .b = len1 });
                emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = hi1, .a = hi, .b = emit_const(cx, LT_I64, 1) });
                emit_inst(cx, (LirInst){ .op = LI_CHECK_BOUNDS, .ty = LT_VOID, .a = lo, .b = hi1 });
            }
            uint64_t esz = 0, eal = 1;
            if (!type_layout(cx->c, elem_ty, &esz, &eal)) { lower_fail(cx, "slice elem layout"); return; }
            LirVReg len_v = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = len_v, .a = hi, .b = lo });
            LirVReg byte_off = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = byte_off, .a = lo, .b = emit_const(cx, LT_I64, esz) });
            LirVReg ptr_v = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = ptr_v, .a = base_ptr, .b = byte_off });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = ptr_v });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = len_v });
            return;
        }
        if (rv->kind == KR_BUF) {
            const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
            if (rv->op == KB_SLICE || rv->op == KB_RAW_SLICE) {
                uint32_t pi = (rv->op == KB_RAW_SLICE) ? 1 : 0;
                LirVReg ptr = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op + pi]);
                LirVReg len = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op + pi + 1]);
                if (cx->failed) return;
                if (rv->op == KB_RAW_SLICE) {
                    LirVReg zero = emit_const(cx, LT_I64, 0), empty = new_vreg(cx), nonnull = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR,
                                             .cond = LC_NE, .dst = nonnull, .a = ptr, .b = zero });
                    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64,
                                             .cond = LC_EQ, .dst = empty, .a = len, .b = zero });
                    LirBlockId valid = new_block(cx), check_len = new_block(cx), panic = new_block(cx);
                    cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                        .kind = LTERM_BR, .val = nonnull, .target = valid, .other = check_len };
                    cx->lf->blocks.items[check_len].term = (LirTerm){
                        .kind = LTERM_BR, .val = empty, .target = valid, .other = panic };
                    cx->cur_bb = panic;
                    const char *msg = "a null pointer with a nonzero length";
                    LirVReg args[5] = {
                        emit_rodata_addr(cx, add_rodata(cx, "invalid-argument", 16, true)),
                        emit_rodata_addr(cx, add_rodata(cx, msg, strlen(msg), true))
                    };
                    emit_panic_site(cx, st->span, args + 2);
                    uint8_t types[] = { LT_PTR, LT_PTR, LT_PTR, LT_I32, LT_I32 };
                    emit_call(cx, LT_VOID, 0, "bhop_panic", args, types, 5);
                    cx->lf->blocks.items[panic].term.kind = LTERM_UNREACHABLE;
                    cx->cur_bb = valid;
                }
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = ptr });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = len });
                return;
            }
            if (rv->op == KB_STR_BYTES) {
                if (o0->kind == KO_CONST) {
                    const ConstValue *cv = &cx->kb->consts.items[o0->konst];
                    if (cv->kind == CV_STR) {
                        const char *s = sym_text(&cx->c->names, cv->str);
                        uint32_t slen = sym_len(&cx->c->names, cv->str);
                        uint64_t roff = add_rodata(cx, s, slen, true);
                        LirVReg ptr = emit_rodata_addr(cx, roff);
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = ptr });
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8),
                                                 .b = emit_const(cx, LT_I64, slen) });
                        return;
                    }
                }
                LirVReg saddr = lower_place_addr(cx, &o0->place, NULL);
                if (cx->failed) return;
                emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = daddr, .b = saddr, .imm = 16 });
                return;
            }
            if (rv->op == KB_STR_FROM_BYTES) {
                LirVReg saddr = lower_place_addr(cx, &o0->place, NULL);
                if (cx->failed) return;
                LirVReg ptr = new_vreg(cx), len = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = saddr });
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = len, .a = emit_add_off(cx, saddr, 8) });
                LirVReg args[2] = { ptr, len };
                uint8_t atys[2] = { LT_PTR, LT_I64 };
                emit_call_x8(cx, LT_VOID, 0, daddr, "bhop_str_from_bytes", args, atys, 2);
                return;
            }
            if (rv->op == KB_FMT_STR) {
                const KirOperand *o1 = &cx->kb->operands.items[rv->first_op + 1];
                LirSlotId fs = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 24, .align = 8, .offset = 0 }));
                LirVReg faddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = faddr, .slot = fs });
                store_operand_into(cx, faddr, o0->type, o0);
                LirVReg saddr = lower_place_addr(cx, &o1->place, NULL);
                if (cx->failed) return;
                LirVReg ptr = new_vreg(cx), len = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = saddr });
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = len, .a = emit_add_off(cx, saddr, 8) });
                LirVReg args[3] = { faddr, ptr, len };
                uint8_t atys[3] = { c_string_arg(cx), LT_PTR, LT_I64 };
                emit_call_x8(cx, LT_VOID, 0, daddr, "bhop_format_str", args, atys, 3);
                return;
            }
            if (rv->op == KB_STR_TAKE_BYTES) {
                LirVReg a0 = lower_operand_scalar(cx, o0);
                LirVReg a1 = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op + 1]);
                LirVReg a2 = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op + 2]);
                if (cx->failed) return;
                LirVReg args[3] = { a0, a1, a2 };
                uint8_t atys[3] = { LT_PTR, LT_PTR, LT_PTR };
                emit_call_x8(cx, LT_VOID, 0, daddr, "bhop_str_take_bytes", args, atys, 3);
                return;
            }
            if (rv->op == KB_STR_PART) {
                const KirOperand *o1 = &cx->kb->operands.items[rv->first_op + 1];
                LirVReg saddr = lower_place_addr(cx, &o0->place, NULL);
                LirVReg sladdr = lower_place_addr(cx, &o1->place, NULL);
                if (cx->failed) return;
                LirVReg p = new_vreg(cx), l = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = p, .a = sladdr });
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = l, .a = emit_add_off(cx, sladdr, 8) });

                LirVReg args[6] = { saddr, p, l };
                emit_panic_site(cx, st->span, args + 3);
                uint8_t atys[6] = { c_string_arg(cx), LT_PTR, LT_I64, LT_PTR, LT_I32, LT_I32 };
                emit_call_x8(cx, LT_VOID, 0, daddr, "bhop_str_part", args, atys, 6);
                return;
            }
            if (rv->op == KB_TO_ARRAY) {
                LirVReg saddr = lower_place_addr(cx, &o0->place, NULL);
                if (cx->failed) return;
                TypeId arr_ty = type_elem(cx->c, dst_u);
                uint64_t n = type_get(cx->c, type_underlying(cx->c, arr_ty))->n;
                uint64_t arr_sz = 0, arr_al = 1;
                type_layout(cx->c, arr_ty, &arr_sz, &arr_al);
                uint64_t voff = 0;
                type_opt_layout(cx->c, dst_u, &voff);
                LirVReg slen = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = slen, .a = emit_add_off(cx, saddr, 8) });
                LirVReg eq = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_EQ,
                                         .dst = eq, .a = slen, .b = emit_const(cx, LT_I64, n) });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = daddr, .b = eq });
                LirBlockId ok_bb = new_block(cx), done_bb = new_block(cx);
                cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                    .kind = LTERM_BR, .val = eq, .target = ok_bb, .other = done_bb,
                };
                cx->cur_bb = ok_bb;
                if (arr_sz > 0) {
                    LirVReg sptr = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sptr, .a = saddr });
                    emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = emit_add_off(cx, daddr, voff), .b = sptr, .imm = arr_sz });
                }
                cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
                cx->cur_bb = done_bb;
                return;
            }
        }
        if (rv->kind == KR_FN_VALUE) {
            const KirOperand *fop = &cx->kb->operands.items[rv->first_op];
            const char *sym = NULL;
            LirVReg env_v = emit_const(cx, LT_PTR, 0);
            if (rv->nops == 1) {
                bool is_cl = (cx->kp->instances.items[fop->inst].kind == KI_CLOSURE);
                if (is_cl) {
                    require_inst(cx, fop->inst);
                    sym = inst_sym_name(cx->c, cx->kp, fop->inst);
                } else {
                    sym = get_or_emit_fn_trampoline(cx, fop->inst);
                }
            } else {
                require_inst(cx, fop->inst);
                sym = inst_sym_name(cx->c, cx->kp, fop->inst);
                env_v = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op + 1]);
            }
            if (cx->failed) return;
            LirVReg fn_p = emit_sym_addr(cx, sym);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = fn_p });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, daddr, 8), .b = env_v });
            return;
        }
        if (rv->kind == KR_DYN) {
            LirVReg data_p = lower_place_addr(cx, &rv->place, NULL);
            if (cx->failed) return;
            uint32_t voff = get_or_emit_vtable(cx, rv->aux);
            LirVReg vt_p = emit_data_addr(cx, voff);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = data_p });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, daddr, 8), .b = vt_p });
            return;
        }
        if (rv->kind == KR_DYN_UPCAST) {
            const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
            LirVReg saddr = lower_place_addr(cx, &o0->place, NULL);
            if (cx->failed) return;
            LirVReg data_p = new_vreg(cx), vt_p = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = data_p, .a = saddr });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vt_p, .a = emit_add_off(cx, saddr, 8) });
            vt_p = emit_vt_walk(cx, vt_p, rv->aux);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = data_p });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, daddr, 8), .b = vt_p });
            return;
        }
        if (rv->kind == KR_MANAGED) {
            const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
            if (rv->op == KM_REF_DYN) {
                LirVReg data_p = lower_operand_scalar(cx, o0);
                if (cx->failed) return;
                uint32_t voff = get_or_emit_vtable(cx, rv->aux);
                LirVReg vt_p = emit_data_addr(cx, voff);
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = data_p });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, daddr, 8), .b = vt_p });
                return;
            }
            if (rv->op == KM_RETYPE) {
                LirVReg saddr = lower_place_addr(cx, &o0->place, NULL);
                if (cx->failed) return;
                emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = daddr, .b = saddr, .imm = 16 });
                return;
            }
        }
        if (rv->kind == KR_UNARY && type_kind(cx->c, dst_u) == TY_COMPLEX && rv->op == UOP_NEG) {
            const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
            TypeId ety = type_elem(cx->c, dst_u);
            LirType elt = scalar_lir_type(cx->c, ety);
            uint64_t esz = (elt == LT_F64) ? 8u : 4u;
            LirVReg pa = materialize_agg_addr(cx, o0);
            if (cx->failed) return;
            LirVReg ar = new_vreg(cx), ai = new_vreg(cx), rr = new_vreg(cx), ri = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = ar, .a = pa });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = ai, .a = emit_add_off(cx, pa, esz) });
            emit_inst(cx, (LirInst){ .op = LI_FNEG, .ty = (uint8_t)elt, .dst = rr, .a = ar });
            emit_inst(cx, (LirInst){ .op = LI_FNEG, .ty = (uint8_t)elt, .dst = ri, .a = ai });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = daddr, .b = rr });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = emit_add_off(cx, daddr, esz), .b = ri });
            return;
        }
        if (rv->kind == KR_BINARY && type_kind(cx->c, dst_u) == TY_COMPLEX) {
            const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
            const KirOperand *o1 = &cx->kb->operands.items[rv->first_op + 1];
            TypeId ety = type_elem(cx->c, dst_u);
            LirType elt = scalar_lir_type(cx->c, ety);
            uint64_t esz = (elt == LT_F64) ? 8u : 4u;
            bool a_sc = (type_kind(cx->c, type_underlying(cx->c, o0->type)) != TY_COMPLEX);
            bool b_sc = (type_kind(cx->c, type_underlying(cx->c, o1->type)) != TY_COMPLEX);
            LirVReg ar = 0, ai = 0, br = 0, bi = 0;
            if (a_sc) {
                ar = lower_operand_scalar(cx, o0);
                ai = emit_const(cx, elt, 0);
            } else {
                LirVReg pa = materialize_agg_addr(cx, o0);
                ar = new_vreg(cx); ai = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = ar, .a = pa });
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = ai, .a = emit_add_off(cx, pa, esz) });
            }
            if (b_sc) {
                br = lower_operand_scalar(cx, o1);
                bi = emit_const(cx, elt, 0);
            } else {
                LirVReg pb = materialize_agg_addr(cx, o1);
                br = new_vreg(cx); bi = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = br, .a = pb });
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = bi, .a = emit_add_off(cx, pb, esz) });
            }
            if (cx->failed) return;
            BinaryOp bop = bop_base((BinaryOp)rv->op);
            LirVReg rr = new_vreg(cx), ri = new_vreg(cx);
            if (bop == BOP_ADD) {
                emit_inst(cx, (LirInst){ .op = LI_FADD, .ty = (uint8_t)elt, .dst = rr, .a = ar, .b = br });
                emit_inst(cx, (LirInst){ .op = LI_FADD, .ty = (uint8_t)elt, .dst = ri, .a = ai, .b = bi });
            } else if (bop == BOP_SUB) {
                emit_inst(cx, (LirInst){ .op = LI_FSUB, .ty = (uint8_t)elt, .dst = rr, .a = ar, .b = br });
                emit_inst(cx, (LirInst){ .op = LI_FSUB, .ty = (uint8_t)elt, .dst = ri, .a = ai, .b = bi });
            } else if (bop == BOP_MUL) {
                if (a_sc) {
                    emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = rr, .a = ar, .b = br });
                    emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = ri, .a = ar, .b = bi });
                } else if (b_sc) {
                    emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = rr, .a = ar, .b = br });
                    emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = ri, .a = ai, .b = br });
                } else {
                    LirVReg t1 = new_vreg(cx), t2 = new_vreg(cx), t3 = new_vreg(cx), t4 = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = t1, .a = ar, .b = br });
                    emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = t2, .a = ai, .b = bi });
                    emit_inst(cx, (LirInst){ .op = LI_FSUB, .ty = (uint8_t)elt, .dst = rr, .a = t1, .b = t2 });
                    emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = t3, .a = ar, .b = bi });
                    emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = t4, .a = ai, .b = br });
                    emit_inst(cx, (LirInst){ .op = LI_FADD, .ty = (uint8_t)elt, .dst = ri, .a = t3, .b = t4 });
                }
            } else if (bop == BOP_DIV) {
                if (b_sc) {
                    emit_inst(cx, (LirInst){ .op = LI_FDIV, .ty = (uint8_t)elt, .dst = rr, .a = ar, .b = br });
                    emit_inst(cx, (LirInst){ .op = LI_FDIV, .ty = (uint8_t)elt, .dst = ri, .a = ai, .b = br });
                } else {
                    /* Smith's algorithm (spec 3.3). */
                    LirVReg ac = new_vreg(cx), ad = new_vreg(cx), ge = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_FABS, .ty = (uint8_t)elt, .dst = ac, .a = br });
                    emit_inst(cx, (LirInst){ .op = LI_FABS, .ty = (uint8_t)elt, .dst = ad, .a = bi });
                    emit_inst(cx, (LirInst){ .op = LI_FCMP, .ty = LT_I8, .src_ty = (uint8_t)elt, .cond = LC_SGE,
                                             .dst = ge, .a = ac, .b = ad });
                    LirBlockId ge_bb = new_block(cx), lt_bb = new_block(cx), done_bb = new_block(cx);
                    cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                        .kind = LTERM_BR, .val = ge, .target = ge_bb, .other = lt_bb,
                    };
                    cx->cur_bb = ge_bb;
                    {
                        LirVReg r1 = new_vreg(cx), dr = new_vreg(cx), t = new_vreg(cx);
                        LirVReg br1 = new_vreg(cx), nr = new_vreg(cx), re = new_vreg(cx);
                        LirVReg ar1 = new_vreg(cx), ni = new_vreg(cx), im = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_FDIV, .ty = (uint8_t)elt, .dst = r1, .a = bi, .b = br });
                        emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = dr, .a = bi, .b = r1 });
                        emit_inst(cx, (LirInst){ .op = LI_FADD, .ty = (uint8_t)elt, .dst = t, .a = br, .b = dr });
                        emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = br1, .a = ai, .b = r1 });
                        emit_inst(cx, (LirInst){ .op = LI_FADD, .ty = (uint8_t)elt, .dst = nr, .a = ar, .b = br1 });
                        emit_inst(cx, (LirInst){ .op = LI_FDIV, .ty = (uint8_t)elt, .dst = re, .a = nr, .b = t });
                        emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = ar1, .a = ar, .b = r1 });
                        emit_inst(cx, (LirInst){ .op = LI_FSUB, .ty = (uint8_t)elt, .dst = ni, .a = ai, .b = ar1 });
                        emit_inst(cx, (LirInst){ .op = LI_FDIV, .ty = (uint8_t)elt, .dst = im, .a = ni, .b = t });
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = daddr, .b = re });
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = emit_add_off(cx, daddr, esz), .b = im });
                        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
                    }
                    cx->cur_bb = lt_bb;
                    {
                        LirVReg r1 = new_vreg(cx), cr = new_vreg(cx), t = new_vreg(cx);
                        LirVReg ar1 = new_vreg(cx), nr = new_vreg(cx), re = new_vreg(cx);
                        LirVReg br1 = new_vreg(cx), ni = new_vreg(cx), im = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_FDIV, .ty = (uint8_t)elt, .dst = r1, .a = br, .b = bi });
                        emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = cr, .a = br, .b = r1 });
                        emit_inst(cx, (LirInst){ .op = LI_FADD, .ty = (uint8_t)elt, .dst = t, .a = cr, .b = bi });
                        emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = ar1, .a = ar, .b = r1 });
                        emit_inst(cx, (LirInst){ .op = LI_FADD, .ty = (uint8_t)elt, .dst = nr, .a = ar1, .b = ai });
                        emit_inst(cx, (LirInst){ .op = LI_FDIV, .ty = (uint8_t)elt, .dst = re, .a = nr, .b = t });
                        emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)elt, .dst = br1, .a = ai, .b = r1 });
                        emit_inst(cx, (LirInst){ .op = LI_FSUB, .ty = (uint8_t)elt, .dst = ni, .a = br1, .b = ar });
                        emit_inst(cx, (LirInst){ .op = LI_FDIV, .ty = (uint8_t)elt, .dst = im, .a = ni, .b = t });
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = daddr, .b = re });
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = emit_add_off(cx, daddr, esz), .b = im });
                        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
                    }
                    cx->cur_bb = done_bb;
                    return;
                }
            } else {
                lower_fail(cx, "unsupported complex binary op");
                return;
            }
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = daddr, .b = rr });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = emit_add_off(cx, daddr, esz), .b = ri });
            return;
        }
        if (lir_lower_simd_agg(cx, rv, dst_u, daddr, st->span))
            return;
        if (rv->kind == KR_RANGE) {
            TypeId ety = type_elem(cx->c, dst_u);
            uint64_t esz = 0, eal = 1;
            if (!type_layout(cx->c, ety, &esz, &eal)) { lower_fail(cx, "range elem layout"); return; }
            emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = daddr, .imm = sz });
            store_operand_into(cx, daddr, ety, &cx->kb->operands.items[rv->first_op]);
            store_operand_into(cx, emit_add_off(cx, daddr, esz), ety, &cx->kb->operands.items[rv->first_op + 1]);
            LirVReg inc = emit_const(cx, LT_I8, (rv->flags & KRF_INCLUSIVE) ? 1 : 0);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = emit_add_off(cx, daddr, esz * 2), .b = inc });
            return;
        }
        if (rv->kind == KR_VIEW) {
            const KirOperand *ops = rv->nops ? &cx->kb->operands.items[rv->first_op] : NULL;
            uint64_t rank = type_kind(cx->c, dst_u) == TY_VIEW ? type_get(cx->c, dst_u)->n : 0;
            uint64_t vrank = (rv->nops && type_kind(cx->c, type_underlying(cx->c, ops[0].type)) == TY_VIEW)
                           ? type_get(cx->c, type_underlying(cx->c, ops[0].type))->n : 0;
            switch ((KirViewOp)rv->op) {
            case KV_RESHAPE:
            case KV_RESHAPE_COL:
            case KV_STRIDED: {
                LirVReg saddr = lower_place_addr(cx, &ops[0].place, NULL);
                if (cx->failed) return;
                LirVReg sptr = new_vreg(cx), slen = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sptr, .a = saddr });
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = slen, .a = emit_add_off(cx, saddr, 8) });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = sptr });
                LirSlotId es = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(rank * 8), .align = 8, .offset = 0 }));
                LirVReg earr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = earr, .slot = es });
                for (uint64_t d = 0; d < rank; d++) {
                    LirVReg ev = lower_operand_scalar(cx, &ops[1 + d]);
                    if (cx->failed) return;
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, earr, d * 8), .b = ev });
                }
                LirVReg dext = emit_add_off(cx, daddr, 8);
                LirVReg dstr = emit_add_off(cx, daddr, 8 + rank * 8);
                if (rv->op == KV_STRIDED) {
                    LirSlotId ss = cx->lf->slots.len;
                    vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(rank * 8), .align = 8, .offset = 0 }));
                    LirVReg sarr = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sarr, .slot = ss });
                    for (uint64_t d = 0; d < rank; d++) {
                        LirVReg sv = lower_operand_scalar(cx, &ops[1 + rank + d]);
                        if (cx->failed) return;
                        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, sarr, d * 8), .b = sv });
                    }
                    LirVReg ca[10] = { dext, dstr, emit_const(cx, LT_I64, rank), earr, sarr, slen,
                                       emit_const(cx, LT_I8, (type_get(cx->c, dst_u)->flags & TYF_MUT) ? 1 : 0) };
                    emit_panic_site(cx, st->span, ca + 7);
                    uint8_t ct[10] = { LT_PTR, LT_PTR, LT_I64, LT_PTR, LT_PTR, LT_I64, LT_I8, LT_PTR, LT_I32, LT_I32 };
                    emit_call(cx, LT_VOID, 0, "bhop_view_strided", ca, ct, 10);
                } else {
                    LirVReg ca[9] = { dext, dstr, emit_const(cx, LT_I64, rank), earr, slen,
                                      emit_const(cx, LT_I8, rv->op == KV_RESHAPE_COL ? 1 : 0) };
                    emit_panic_site(cx, st->span, ca + 6);
                    uint8_t ct[9] = { LT_PTR, LT_PTR, LT_I64, LT_PTR, LT_I64, LT_I8, LT_PTR, LT_I32, LT_I32 };
                    emit_call(cx, LT_VOID, 0, "bhop_view_reshape", ca, ct, 9);
                }
                return;
            }
            case KV_OF_ARRAY: {
                LirVReg aaddr = lower_place_addr(cx, &rv->place, NULL);
                if (cx->failed) return;
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = aaddr });
                uint64_t *exts = arena_alloc(&cx->c->arena, (size_t)rank * sizeof *exts);
                TypeId et = type_underlying(cx->c, rv->place.type);
                for (uint64_t d = 0; d < rank; d++) {
                    exts[d] = type_get(cx->c, et)->n;
                    et = type_underlying(cx->c, type_elem(cx->c, et));
                }
                uint64_t stride = 1;
                for (uint64_t d = rank; d-- > 0;) {
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64,
                                             .a = emit_add_off(cx, daddr, 8 + d * 8),
                                             .b = emit_const(cx, LT_I64, exts[d]) });
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64,
                                             .a = emit_add_off(cx, daddr, 8 + (rank + d) * 8),
                                             .b = emit_const(cx, LT_I64, stride) });
                    stride *= exts[d];
                }
                return;
            }
            case KV_TRANSPOSE:
            case KV_RECAST: {
                LirVReg vaddr = lower_place_addr(cx, &ops[0].place, NULL);
                if (cx->failed) return;
                emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = daddr, .b = vaddr, .imm = sz });
                if (rv->op == KV_TRANSPOSE && vrank >= 2) {
                    LirVReg e0 = new_vreg(cx), e1 = new_vreg(cx), s0 = new_vreg(cx), s1 = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = e0, .a = emit_add_off(cx, vaddr, 8) });
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = e1, .a = emit_add_off(cx, vaddr, 16) });
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = s0, .a = emit_add_off(cx, vaddr, 8 + vrank * 8) });
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = s1, .a = emit_add_off(cx, vaddr, 16 + vrank * 8) });
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = e1 });
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 16), .b = e0 });
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8 + vrank * 8), .b = s1 });
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 16 + vrank * 8), .b = s0 });
                }
                return;
            }
            case KV_BLOCK: {
                LirVReg vaddr = lower_place_addr(cx, &ops[0].place, NULL);
                if (cx->failed) return;
                LirVReg vptr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vptr, .a = vaddr });
                LirSlotId sl_lo = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(vrank * 8), .align = 8, .offset = 0 }));
                LirSlotId sl_hi = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(vrank * 8), .align = 8, .offset = 0 }));
                LirSlotId sl_om = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(vrank * 8), .align = 8, .offset = 0 }));
                LirVReg p_lo = new_vreg(cx), p_hi = new_vreg(cx), p_om = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = p_lo, .slot = sl_lo });
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = p_hi, .slot = sl_hi });
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = p_om, .slot = sl_om });
                for (uint64_t d = 0; d < vrank; d++) {
                    LirVReg v_lo = lower_operand_scalar(cx, &ops[1 + d * 3]);
                    LirVReg v_hi = lower_operand_scalar(cx, &ops[2 + d * 3]);
                    LirVReg v_om = lower_operand_scalar(cx, &ops[3 + d * 3]);
                    if (cx->failed) return;
                    LirVReg v_om64 = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = LT_I8, .dst = v_om64, .a = v_om });
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, p_lo, d * 8), .b = v_lo });
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, p_hi, d * 8), .b = v_hi });
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, p_om, d * 8), .b = v_om64 });
                }
                LirVReg off_el = new_vreg(cx);
                LirVReg ca[11] = {
                    emit_add_off(cx, daddr, 8), emit_add_off(cx, daddr, 8 + vrank * 8),
                    emit_add_off(cx, vaddr, 8), emit_add_off(cx, vaddr, 8 + vrank * 8),
                    emit_const(cx, LT_I64, vrank), p_lo, p_hi, p_om
                };
                emit_panic_site(cx, st->span, ca + 8);
                uint8_t ct[11] = { LT_PTR, LT_PTR, LT_PTR, LT_PTR, LT_I64, LT_PTR, LT_PTR, LT_PTR, LT_PTR, LT_I32, LT_I32 };
                emit_call(cx, LT_I64, off_el, "bhop_view_block", ca, ct, 11);
                uint64_t esz = 0, eal = 1;
                type_layout(cx->c, type_elem(cx->c, dst_u), &esz, &eal);
                LirVReg boff = new_vreg(cx), nptr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = boff, .a = off_el, .b = emit_const(cx, LT_I64, esz) });
                emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = nptr, .a = vptr, .b = boff });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = nptr });
                return;
            }
            case KV_LINE: {
                LirVReg vaddr = lower_place_addr(cx, &ops[0].place, NULL);
                if (cx->failed) return;
                LirVReg vptr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vptr, .a = vaddr });
                LirSlotId is = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(vrank * 8), .align = 8, .offset = 0 }));
                LirVReg iarr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = iarr, .slot = is });
                for (uint64_t d = 0; d < vrank; d++) {
                    LirVReg iv = lower_operand_scalar(cx, &ops[1 + d]);
                    if (cx->failed) return;
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, iarr, d * 8), .b = iv });
                }
                LirVReg hi_v = lower_operand_scalar(cx, &ops[1 + vrank]);
                LirVReg om_v = lower_operand_scalar(cx, &ops[2 + vrank]);
                if (cx->failed) return;
                LirSlotId ns = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
                LirVReg nptr_s = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = nptr_s, .slot = ns });
                LirVReg off_el = new_vreg(cx);
                LirVReg ca[11] = {
                    emit_add_off(cx, vaddr, 8), emit_add_off(cx, vaddr, 8 + vrank * 8),
                    emit_const(cx, LT_I64, vrank), emit_const(cx, LT_I64, rv->aux),
                    iarr, hi_v, om_v, nptr_s
                };
                emit_panic_site(cx, st->span, ca + 8);
                uint8_t ct[11] = { LT_PTR, LT_PTR, LT_I64, LT_I64, LT_PTR, LT_I64, LT_I8, LT_PTR, LT_PTR, LT_I32, LT_I32 };
                emit_call(cx, LT_I64, off_el, "bhop_view_line", ca, ct, 11);
                uint64_t esz = 0, eal = 1;
                type_layout(cx->c, type_elem(cx->c, dst_u), &esz, &eal);
                LirVReg boff = new_vreg(cx), nptr = new_vreg(cx), slen = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = boff, .a = off_el, .b = emit_const(cx, LT_I64, esz) });
                emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = nptr, .a = vptr, .b = boff });
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = slen, .a = nptr_s });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = daddr, .b = nptr });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, daddr, 8), .b = slen });
                return;
            }
            default:
                break;
            }
        }
        if (rv->kind == KR_GPU_OP &&
            (rv->op == KG_SUBGROUP_SUM || rv->op == KG_SUBGROUP_MAX ||
             rv->op == KG_SUBGROUP_MIN || rv->op == KG_SUBGROUP_BROADCAST ||
             rv->op == KG_WORKGROUP_SUM || rv->op == KG_WORKGROUP_MAX ||
             rv->op == KG_WORKGROUP_MIN)) {
            /* Single-lane CPU fallback: collective on a vector/aggregate returns its operand. */
            store_operand_into(cx, daddr, dst_u, &cx->kb->operands.items[rv->first_op]);
            return;
        }
        char msg[96];
        snprintf(msg, sizeof msg, "aggregate rvalue kind=%u op=%u in M3", (unsigned)rv->kind, (unsigned)rv->op);
        lower_fail(cx, msg);
        return;
    }

    LirVReg val = 0;
    switch (rv->kind) {
    case KR_USE:
        val = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op]);
        if (!cx->failed && (rv->flags & KRF_RETAIN)) {
            TypeKind dk = type_kind(cx->c, dst_u);
            if (dk == TY_SHARED || (dk == TY_OPTIONAL && type_opt_niche(cx->c, dst_u) &&
                                    type_kind(cx->c, type_underlying(cx->c, type_elem(cx->c, dst_u))) == TY_SHARED)) {
                uint8_t at = LT_PTR;
                emit_call(cx, LT_VOID, 0, "bhop_ref_retain", &val, &at, 1);
            }
        }
        break;
    case KR_OPT_SOME:
        /* Niche-optimized ?T (e.g. ?shared T, ?*T): scalar pointer value. */
        val = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op]);
        break;
    case KR_OPT_NULL:
        val = emit_const(cx, LT_PTR, 0);
        break;
    case KR_AGGREGATE:
        /* Fieldless enum variant construction (tag value = rv->op). */
        val = emit_const(cx, dst_lt, rv->op);
        break;
    case KR_BUF: {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        if (rv->op == KB_REALLOC) {
            LirVReg p = lower_operand_scalar(cx, o0);
            LirVReg old_n = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op + 1]);
            LirVReg new_n = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op + 2]);
            if (cx->failed) return;
            TypeId ety = type_elem(cx->c, dst_u);
            uint64_t esz = 0, eal = 1;
            type_layout(cx->c, ety, &esz, &eal);
            LirVReg args[5] = { p, old_n, new_n, emit_const(cx, LT_I64, esz), emit_const(cx, LT_I64, eal) };
            uint8_t atys[5] = { LT_PTR, LT_I64, LT_I64, LT_I64, LT_I64 };
            val = new_vreg(cx);
            emit_call(cx, LT_PTR, val, "bhop_buf_resize", args, atys, 5);
        } else if (rv->op == KB_SCALAR_AT || rv->op == KB_SCALAR_OFFSET) {
            LirVReg args[5] = { lower_place_addr(cx, &o0->place, NULL),
                lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op + 1]) };
            emit_panic_site(cx, st->span, args + 2);
            uint8_t types[] = { c_string_arg(cx), LT_I64, LT_PTR, LT_I32, LT_I32 };
            val = new_vreg(cx);
            bool at = rv->op == KB_SCALAR_AT;
            emit_call(cx, at ? LT_I32 : LT_I64, val, at ? "bhop_scalar_at" : "bhop_scalar_offset", args, types, 5);
        } else if (rv->op == KB_ADDR) {
            val = lower_operand_scalar(cx, o0);
        } else if (rv->op == KB_VOLATILE_LOAD || rv->op == KB_VOLATILE_STORE) {
            /* A pseudo-call that both emitters make one access of in place
             * (13.1): to every pass a call, so never removed, repeated,
             * merged or moved past another. */
            LirVReg args[2] = { lower_operand_scalar(cx, o0) };
            uint8_t types[2] = { LT_PTR, (uint8_t)dst_lt };
            if (rv->op == KB_VOLATILE_LOAD) {
                if (cx->failed) return;
                val = new_vreg(cx);
                emit_call(cx, dst_lt, val, "__bhop_volatile_load", args, types, 1);
            } else {
                args[1] = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op + 1]);
                if (cx->failed) return;
                emit_call(cx, LT_VOID, 0, "__bhop_volatile_store", args, types, 2);
                val = args[1];
            }
        } else {
            lower_fail(cx, "unsupported scalar KR_BUF op");
            return;
        }
        break;
    }
    case KR_VIEW: {
        const KirOperand *ops = &cx->kb->operands.items[rv->first_op];
        LirVReg vaddr = lower_place_addr(cx, &ops[0].place, NULL);
        if (cx->failed) return;
        uint64_t vrank = type_get(cx->c, type_underlying(cx->c, ops[0].type))->n;
        if (rv->op == KV_OFFSET) {
            LirSlotId is = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(vrank * 8), .align = 8, .offset = 0 }));
            LirVReg iarr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = iarr, .slot = is });
            for (uint64_t d = 0; d < vrank; d++) {
                LirVReg iv = lower_operand_scalar(cx, &ops[1 + d]);
                if (cx->failed) return;
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, iarr, d * 8), .b = iv });
            }
            val = new_vreg(cx);
            LirVReg ca[7] = { emit_add_off(cx, vaddr, 8), emit_add_off(cx, vaddr, 8 + vrank * 8),
                              emit_const(cx, LT_I64, vrank), iarr };
            emit_panic_site(cx, st->span, ca + 4);
            uint8_t ct[7] = { LT_PTR, LT_PTR, LT_I64, LT_PTR, LT_PTR, LT_I32, LT_I32 };
            emit_call(cx, LT_I64, val, "bhop_view_offset", ca, ct, 7);
        } else if (rv->op == KV_EXTENT || rv->op == KV_STRIDE) {
            LirVReg dim_v = lower_operand_scalar(cx, &ops[1]);
            if (cx->failed) return;
            val = new_vreg(cx);
            LirVReg ca[6] = {
                emit_add_off(cx, vaddr, rv->op == KV_EXTENT ? 8 : (8 + vrank * 8)),
                emit_const(cx, LT_I64, vrank), dim_v
            };
            emit_panic_site(cx, st->span, ca + 3);
            uint8_t ct[6] = { LT_PTR, LT_I64, LT_I64, LT_PTR, LT_I32, LT_I32 };
            emit_call(cx, LT_I64, val, "bhop_view_dim", ca, ct, 6);
        } else if (rv->op == KV_IS_CONTIGUOUS) {
            val = new_vreg(cx);
            LirVReg ca[3] = { emit_add_off(cx, vaddr, 8), emit_add_off(cx, vaddr, 8 + vrank * 8), emit_const(cx, LT_I64, vrank) };
            uint8_t ct[3] = { LT_PTR, LT_PTR, LT_I64 };
            emit_call(cx, LT_I8, val, "bhop_view_contiguous", ca, ct, 3);
        } else {
            lower_fail(cx, "unsupported scalar KR_VIEW op");
            return;
        }
        break;
    }
    case KR_GPU_OP: {
        if (rv->op == KG_SUBGROUP_BARRIER)
            return;
        if (rv->op >= KG_TILE_ZERO && rv->op <= KG_TILE_CAST_F16)
            return;
        if (rv->op == KG_SUBGROUP_PREFIX_COUNT || rv->op == KG_SG_LANE || rv->op == KG_SG_INDEX) {
            val = emit_const(cx, LT_I32, 0);
        } else if (rv->op == KG_SG_SIZE || rv->op == KG_WG_SUBGROUP_COUNT) {
            val = emit_const(cx, LT_I32, 1);
        } else if (rv->op == KG_WG_ID_X || rv->op == KG_WG_ID_Y || rv->op == KG_WG_ID_Z ||
                   rv->op == KG_WG_LOCAL_ID_X || rv->op == KG_WG_LOCAL_ID_Y || rv->op == KG_WG_LOCAL_ID_Z ||
                   rv->op == KG_WG_LOCAL_INDEX) {
            val = emit_const(cx, LT_I64, 0);
        } else if (rv->op == KG_WG_SIZE_X || rv->op == KG_WG_SIZE_Y || rv->op == KG_WG_SIZE_Z) {
            val = emit_const(cx, LT_I64, 1);
        } else if (rv->op == KG_SUBGROUP_COUNT) {
            LirVReg v = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op]);
            if (cx->failed) return;
            val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I32, .src_ty = LT_I8, .dst = val, .a = v });
        } else {
            val = lower_operand_scalar(cx, &cx->kb->operands.items[rv->first_op]);
            if (cx->failed) return;
        }
        break;
    }
    case KR_MANAGED: {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        if (rv->op == KM_NEW) {
            TypeId vt = type_elem(cx->c, dst_u);
            uint32_t ti_off = get_or_emit_kee_type(cx, vt, rv->aux);
            LirVReg ti_ptr = emit_data_addr(cx, ti_off);
            uint8_t at = LT_PTR;
            val = new_vreg(cx);
            emit_call(cx, LT_PTR, val, "bhop_share_new", &ti_ptr, &at, 1);
            store_operand_into(cx, val, vt, o0);
        } else if (rv->op == KM_RAW_PEEK) {
            val = lower_operand_scalar(cx, o0);
            uint8_t at = LT_PTR;
            emit_call(cx, LT_VOID, 0, "bhop_ref_retain", &val, &at, 1);
        } else {
            lower_fail(cx, "unsupported KR_MANAGED op in M3");
            return;
        }
        break;
    }
    case KR_LANES:
        val = lir_lower_simd_scalar(cx, rv);
        if (cx->failed) return;
        break;
    case KR_FN_VALUE: {
        const KirOperand *fop = &cx->kb->operands.items[rv->first_op];
        require_inst(cx, fop->inst);
        val = emit_sym_addr(cx, inst_sym_name(cx->c, cx->kp, fop->inst));
        break;
    }
    case KR_REF:
        val = lower_place_addr(cx, &rv->place, NULL);
        break;
    case KR_LEN: {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        TypeId ou = type_underlying(cx->c, o0->type);
        if (type_kind(cx->c, ou) == TY_ARRAY) {
            val = emit_const(cx, LT_I64, type_get(cx->c, ou)->n);
        } else if (type_kind(cx->c, ou) == TY_SLICE || type_kind(cx->c, ou) == TY_STR) {
            if ((o0->kind == KO_COPY || o0->kind == KO_MOVE) &&
                o0->place.base_kind == KB_LOCAL && o0->place.nproj == 0 &&
                cx->param_slice_len_slot && cx->param_slice_len_slot[o0->place.base] != UINT32_MAX) {
                LirVReg ls = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ls,
                                         .slot = cx->param_slice_len_slot[o0->place.base] });
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = val, .a = ls });
            } else {
                LirVReg saddr = lower_place_addr(cx, &o0->place, NULL);
                if (cx->failed) return;
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = val, .a = emit_add_off(cx, saddr, 8) });
            }
        } else {
            lower_fail(cx, "KR_LEN on unsupported type");
            return;
        }
        break;
    }
    case KR_DISCRIMINANT: {
        TypeId pty = 0;
        LirVReg paddr = lower_place_addr(cx, &rv->place, &pty);
        if (cx->failed) return;
        TypeId tag_ty = 0;
        if (!type_enum_layout(cx->c, pty, &tag_ty, NULL)) { lower_fail(cx, "enum discriminant layout"); return; }
        LirType tlt = scalar_lir_type(cx->c, tag_ty);
        val = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)tlt, .dst = val, .a = paddr });
        break;
    }
    case KR_OPT_IS_SOME: {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        if (type_opt_niche(cx->c, type_underlying(cx->c, o0->type))) {
            LirVReg p = 0;
            if (scalar_lir_type(cx->c, o0->type) != LT_VOID) {
                p = lower_operand_scalar(cx, o0);
            } else {
                LirVReg paddr = materialize_agg_addr(cx, o0);
                if (cx->failed) return;
                p = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = p, .a = paddr });
            }
            if (cx->failed) return;
            val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                     .dst = val, .a = p, .b = emit_const(cx, LT_PTR, 0) });
        } else {
            LirVReg paddr = materialize_agg_addr(cx, o0);
            if (cx->failed) return;
            val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = val, .a = paddr });
        }
        break;
    }
    case KR_ERR_IS_ERR: {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        LirVReg paddr = lower_place_addr(cx, &o0->place, NULL);
        if (cx->failed) return;
        val = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = val, .a = paddr });
        break;
    }
    case KR_UNARY: {
        const KirOperand *uo0 = &cx->kb->operands.items[rv->first_op];
        if (is_wide_integer(type_underlying(cx->c, uo0->type)) &&
            (rv->op == UOP_COUNT_ONES || rv->op == UOP_LEADING_ZEROS || rv->op == UOP_TRAILING_ZEROS)) {
            LirVReg pa = wide_operand_addr(cx, uo0);
            if (cx->failed) return;
            WideInt w = load_wide_int(cx, pa);
            val = new_vreg(cx);
            if (rv->op == UOP_COUNT_ONES) {
                LirVReg c1 = new_vreg(cx), c2 = new_vreg(cx);
                uint8_t t = LT_I64;
                emit_call(cx, LT_I32, c1, "bhop_popcnt64_fn", &w.lo, &t, 1);
                emit_call(cx, LT_I32, c2, "bhop_popcnt64_fn", &w.hi, &t, 1);
                emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I32, .dst = val, .a = c1, .b = c2 });
            } else if (rv->op == UOP_LEADING_ZEROS) {
                LirVReg hi_z = new_vreg(cx), clz_hi = new_vreg(cx), clz_lo = new_vreg(cx), lo_plus = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_EQ,
                                         .dst = hi_z, .a = w.hi, .b = emit_const(cx, LT_I64, 0) });
                emit_inst(cx, (LirInst){ .op = LI_CLZ, .ty = LT_I32, .src_ty = LT_I64, .dst = clz_hi, .a = w.hi });
                emit_inst(cx, (LirInst){ .op = LI_CLZ, .ty = LT_I32, .src_ty = LT_I64, .dst = clz_lo, .a = w.lo });
                emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I32, .dst = lo_plus, .a = clz_lo,
                                         .b = emit_const(cx, LT_I32, 64) });
                val = emit_select(cx, LT_I32, hi_z, lo_plus, clz_hi);
            } else {
                LirVReg lo_z = new_vreg(cx), ctz_lo = new_vreg(cx), ctz_hi = new_vreg(cx), hi_plus = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_EQ,
                                         .dst = lo_z, .a = w.lo, .b = emit_const(cx, LT_I64, 0) });
                emit_inst(cx, (LirInst){ .op = LI_CTZ, .ty = LT_I32, .src_ty = LT_I64, .dst = ctz_lo, .a = w.lo });
                emit_inst(cx, (LirInst){ .op = LI_CTZ, .ty = LT_I32, .src_ty = LT_I64, .dst = ctz_hi, .a = w.hi });
                emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_I32, .dst = hi_plus, .a = ctz_hi,
                                         .b = emit_const(cx, LT_I32, 64) });
                val = emit_select(cx, LT_I32, lo_z, hi_plus, ctz_lo);
            }
            break;
        }
        LirVReg a = lower_operand_scalar(cx, uo0);
        if (cx->failed) return;
        val = new_vreg(cx);
        if (rv->op == UOP_NEG) {
            if (is_half_type(cx->c, dst_ty)) {
                LirVReg smask = emit_const(cx, LT_I16, 0x8000u);
                emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = LT_I16, .dst = val, .a = a, .b = smask });
            } else if (is_float_lir(dst_lt))
                emit_inst(cx, (LirInst){ .op = LI_FNEG, .ty = (uint8_t)dst_lt, .dst = val, .a = a });
            else
                emit_inst(cx, (LirInst){ .op = LI_NEG, .ty = (uint8_t)dst_lt,
                                         .cond = (rv->flags & KRF_CHECKED) ? 1 : 0, .dst = val, .a = a });
        } else if (rv->op == UOP_BITNOT) {
            emit_inst(cx, (LirInst){ .op = LI_NOT, .ty = (uint8_t)dst_lt, .dst = val, .a = a });
        } else if (rv->op == UOP_NOT) {
            LirVReg one = emit_const(cx, LT_I8, 1);
            emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = LT_I8, .dst = val, .a = a, .b = one });
        } else if (rv->op == UOP_COUNT_ONES || rv->op == UOP_LEADING_ZEROS ||
                   rv->op == UOP_TRAILING_ZEROS || rv->op == UOP_SWAP_BYTES) {
            const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
            LirType slt = scalar_lir_type(cx->c, o0->type);
            if (rv->op == UOP_LEADING_ZEROS) {
                emit_inst(cx, (LirInst){ .op = LI_CLZ, .ty = LT_I32, .src_ty = (uint8_t)slt, .dst = val, .a = a });
            } else if (rv->op == UOP_TRAILING_ZEROS) {
                emit_inst(cx, (LirInst){ .op = LI_CTZ, .ty = LT_I32, .src_ty = (uint8_t)slt, .dst = val, .a = a });
            } else {
                uint32_t bits = lir_type_bits(slt);
                LirVReg a64 = a;
                if (bits < 64) {
                    a64 = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = (uint8_t)slt, .dst = a64, .a = a });
                }
                if (rv->op == UOP_COUNT_ONES) {
                    uint8_t t = LT_I64;
                    emit_call(cx, LT_I32, val, "bhop_popcnt64_fn", &a64, &t, 1);
                } else {
                    LirVReg args[2] = { a64, emit_const(cx, LT_I32, bits) };
                    uint8_t ts[2] = { LT_I64, LT_I32 };
                    emit_call(cx, dst_lt, val, "bhop_bswap_fn", args, ts, 2);
                }
            }
        } else {
            lower_fail(cx, "unsupported unary op");
            return;
        }
        break;
    }
    case KR_BINARY: {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        const KirOperand *o1 = &cx->kb->operands.items[rv->first_op + 1];
        if (is_wide_integer(type_underlying(cx->c, o0->type)) && rv->op >= BOP_EQ && rv->op <= BOP_GE) {
            LirVReg pa = wide_operand_addr(cx, o0), pb = wide_operand_addr(cx, o1);
            if (cx->failed) return;
            WideInt a = load_wide_int(cx, pa), b = load_wide_int(cx, pb);
            val = compare_wide_int(cx, (BinaryOp)rv->op, is_signed_type(cx->c, o0->type), a, b);
            break;
        }
        {
            TypeKind k0 = type_kind(cx->c, type_underlying(cx->c, o0->type));
            if ((k0 == TY_VECTOR || k0 == TY_MATRIX || k0 == TY_COMPLEX) &&
                (rv->op == BOP_EQ || rv->op == BOP_NE)) {
                LirVReg pa = materialize_agg_addr(cx, o0);
                LirVReg pb = materialize_agg_addr(cx, o1);
                if (cx->failed) return;
                val = emit_simd_eq(cx, o0->type, pa, pb);
                if (rv->op == BOP_NE) {
                    LirVReg ne = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = LT_I8, .dst = ne, .a = val,
                                             .b = emit_const(cx, LT_I8, 1) });
                    val = ne;
                }
                break;
            }
        }
        if (type_kind(cx->c, type_underlying(cx->c, o0->type)) == TY_STR) {
            LirVReg p0 = 0, p1 = 0;
            if (o0->kind == KO_COPY || o0->kind == KO_MOVE) {
                p0 = lower_place_addr(cx, &o0->place, NULL);
            } else {
                LirSlotId s0 = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 24, .align = 8, .offset = 0 }));
                p0 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = p0, .slot = s0 });
                store_operand_into(cx, p0, o0->type, o0);
            }
            if (o1->kind == KO_COPY || o1->kind == KO_MOVE) {
                p1 = lower_place_addr(cx, &o1->place, NULL);
            } else {
                LirSlotId s1 = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 24, .align = 8, .offset = 0 }));
                p1 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = p1, .slot = s1 });
                store_operand_into(cx, p1, o1->type, o1);
            }
            if (cx->failed) return;
            LirVReg args[2] = { p0, p1 };
            uint8_t ts[2] = { LT_PTR, LT_PTR };
            if (rv->op == BOP_EQ || rv->op == BOP_NE) {
                LirVReg eqv = new_vreg(cx);
                emit_call(cx, LT_I8, eqv, "__bhop_str_eq", args, ts, 2);
                LirBlock *curb = &cx->lf->blocks.items[cx->cur_bb];
                if (curb->insts.len > 0 && curb->insts.items[curb->insts.len - 1].op == LI_CALL)
                    curb->insts.items[curb->insts.len - 1].cond |= LCF_READONLY;
                if (rv->op == BOP_EQ) {
                    val = eqv;
                } else {
                    val = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = LT_I8, .dst = val,
                                             .a = eqv, .b = emit_const(cx, LT_I8, 1) });
                }
            } else {
                LirVReg cmp = new_vreg(cx);
                emit_call(cx, LT_I32, cmp, "bhop_str_cmp_fn", args, ts, 2);
                LirBlock *curb = &cx->lf->blocks.items[cx->cur_bb];
                if (curb->insts.len > 0 && curb->insts.items[curb->insts.len - 1].op == LI_CALL)
                    curb->insts.items[curb->insts.len - 1].cond |= LCF_READONLY;
                LirCond cond = rv->op == BOP_LT ? LC_SLT : rv->op == BOP_LE ? LC_SLE
                             : rv->op == BOP_GT ? LC_SGT : LC_SGE;
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I32,
                                         .cond = (uint8_t)cond, .dst = val, .a = cmp, .b = emit_const(cx, LT_I32, 0) });
            }
            break;
        }
        LirVReg a = lower_operand_scalar(cx, o0);
        LirVReg b = lower_operand_scalar(cx, o1);
        if (cx->failed) return;
        TypeId left = type_underlying(cx->c, o0->type);
        if (type_kind(cx->c, left) == TY_PTR && (rv->op == BOP_ADD || rv->op == BOP_SUB)) {
            uint64_t stride, align;
            if (!type_layout(cx->c, type_elem(cx->c, left), &stride, &align)) {
                lower_fail(cx, "pointer arithmetic element layout");
                return;
            }
            LirVReg step = emit_const(cx, LT_I64, stride);
            if (type_kind(cx->c, type_underlying(cx->c, o1->type)) == TY_PTR) {
                LirVReg bytes = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = bytes, .a = a, .b = b });
                val = new_vreg(cx);
                if (stride)
                    emit_inst(cx, (LirInst){ .op = LI_SDIV, .ty = LT_I64, .dst = val, .a = bytes, .b = step });
                else
                    val = step;
            } else {
                LirVReg bytes = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = bytes, .a = b, .b = step });
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = rv->op == BOP_ADD ? LI_ADD : LI_SUB, .ty = LT_PTR,
                                         .dst = val, .a = a, .b = bytes });
            }
            break;
        }
        if ((rv->flags & KRF_TOTAL) && (is_half_type(cx->c, o0->type) || is_float_lir(scalar_lir_type(cx->c, o0->type))) &&
            rv->op >= BOP_EQ && rv->op <= BOP_GE) {
            LirType op_lt = scalar_lir_type(cx->c, o0->type);
            LirType klt = LT_I32;
            LirVReg ka = emit_float_total_key(cx, a, o0->type, op_lt, &klt);
            LirVReg kb = emit_float_total_key(cx, b, o1->type, op_lt, &klt);
            LirCond cond = rv->op == BOP_EQ ? LC_EQ : rv->op == BOP_NE ? LC_NE
                         : rv->op == BOP_LT ? LC_SLT : rv->op == BOP_LE ? LC_SLE
                         : rv->op == BOP_GT ? LC_SGT : LC_SGE;
            val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)klt,
                                     .cond = (uint8_t)cond, .dst = val, .a = ka, .b = kb });
            break;
        }
        if (is_half_type(cx->c, o0->type)) {
            bool is_f16 = (type_kind(cx->c, type_underlying(cx->c, o0->type)) == TY_F16);
            uint8_t widen_op = is_f16 ? LI_F16_TO_F32 : LI_BF16_TO_F32;
            uint8_t narrow_op = is_f16 ? LI_F32_TO_F16 : LI_F32_TO_BF16;
            LirVReg af = new_vreg(cx), bf = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = widen_op, .ty = LT_F32, .dst = af, .a = a });
            emit_inst(cx, (LirInst){ .op = widen_op, .ty = LT_F32, .dst = bf, .a = b });
            val = new_vreg(cx);
            switch ((BinaryOp)rv->op) {
            case BOP_ADD: case BOP_SUB: case BOP_MUL: case BOP_DIV: {
                LirVReg rf = new_vreg(cx);
                uint8_t fop = rv->op == BOP_ADD ? LI_FADD : rv->op == BOP_SUB ? LI_FSUB
                            : rv->op == BOP_MUL ? LI_FMUL : LI_FDIV;
                emit_inst(cx, (LirInst){ .op = fop, .ty = LT_F32, .dst = rf, .a = af, .b = bf });
                emit_inst(cx, (LirInst){ .op = narrow_op, .ty = LT_I16, .dst = val, .a = rf });
                break;
            }
            case BOP_EQ: case BOP_NE: case BOP_LT: case BOP_LE: case BOP_GT: case BOP_GE: {
                LirCond cond = rv->op == BOP_EQ ? LC_EQ : rv->op == BOP_NE ? LC_NE
                             : rv->op == BOP_LT ? LC_SLT : rv->op == BOP_LE ? LC_SLE
                             : rv->op == BOP_GT ? LC_SGT : LC_SGE;
                emit_inst(cx, (LirInst){ .op = LI_FCMP, .ty = LT_I8, .src_ty = LT_F32,
                                         .cond = (uint8_t)cond, .dst = val, .a = af, .b = bf });
                break;
            }
            default:
                lower_fail(cx, "unsupported half-float binary op");
                return;
            }
            break;
        }
        LirType op_lt = scalar_lir_type(cx->c, o0->type);
        bool flt = is_float_lir(op_lt);
        bool sgn = is_signed_type(cx->c, o0->type);
        bool chk = (rv->flags & KRF_CHECKED) != 0;
        val = new_vreg(cx);
        switch ((BinaryOp)rv->op) {
        case BOP_ADD:
            emit_inst(cx, (LirInst){ .op = flt ? LI_FADD : (chk ? LI_ADD_OVF : LI_ADD),
                                     .ty = (uint8_t)op_lt, .cond = sgn ? 1 : 0, .dst = val, .a = a, .b = b });
            break;
        case BOP_ADD_WRAP:
            emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = (uint8_t)op_lt, .dst = val, .a = a, .b = b });
            break;
        case BOP_SUB:
            emit_inst(cx, (LirInst){ .op = flt ? LI_FSUB : (chk ? LI_SUB_OVF : LI_SUB),
                                     .ty = (uint8_t)op_lt, .cond = sgn ? 1 : 0, .dst = val, .a = a, .b = b });
            break;
        case BOP_SUB_WRAP:
            emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = (uint8_t)op_lt, .dst = val, .a = a, .b = b });
            break;
        case BOP_MUL:
            emit_inst(cx, (LirInst){ .op = flt ? LI_FMUL : (chk ? LI_MUL_OVF : LI_MUL),
                                     .ty = (uint8_t)op_lt, .cond = sgn ? 1 : 0, .dst = val, .a = a, .b = b });
            break;
        case BOP_MUL_WRAP:
            emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = (uint8_t)op_lt, .dst = val, .a = a, .b = b });
            break;
        case BOP_DIV:
            emit_inst(cx, (LirInst){ .op = flt ? LI_FDIV : (sgn ? LI_SDIV : LI_UDIV),
                                     .ty = (uint8_t)op_lt, .dst = val, .a = a, .b = b });
            break;
        case BOP_REM:
            if (flt) {
                uint8_t tys[] = {op_lt, op_lt};
                LirVReg args[] = {a, b};
                emit_call(cx, op_lt, val, op_lt == LT_F32 ? "fmodf" : "fmod", args, tys, 2);
                break;
            }
            emit_inst(cx, (LirInst){ .op = sgn ? LI_SREM : LI_UREM, .ty = (uint8_t)op_lt, .dst = val, .a = a, .b = b });
            break;
        case BOP_BIT_AND: emit_inst(cx, (LirInst){ .op = LI_AND, .ty = (uint8_t)op_lt, .dst = val, .a = a, .b = b }); break;
        case BOP_BIT_OR:  emit_inst(cx, (LirInst){ .op = LI_OR,  .ty = (uint8_t)op_lt, .dst = val, .a = a, .b = b }); break;
        case BOP_BIT_XOR: emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = (uint8_t)op_lt, .dst = val, .a = a, .b = b }); break;
        case BOP_SHL: {
            LirVReg sh = emit_shift_check(cx, b, o1->type, op_lt, chk, st->span);
            emit_inst(cx, (LirInst){ .op = LI_SHL, .ty = (uint8_t)op_lt, .dst = val, .a = a, .b = sh });
            break;
        }
        case BOP_SHR: {
            LirVReg sh = emit_shift_check(cx, b, o1->type, op_lt, chk, st->span);
            emit_inst(cx, (LirInst){ .op = sgn ? LI_ASHR : LI_LSHR, .ty = (uint8_t)op_lt, .dst = val, .a = a, .b = sh });
            break;
        }
        case BOP_ROTATE_LEFT:
        case BOP_ROTATE_RIGHT: {
            bool left = rv->op == BOP_ROTATE_LEFT;
            if (op_lt == LT_I32 || op_lt == LT_I64) {
                emit_inst(cx, (LirInst){
                    .op = left ? LI_ROL : LI_ROR,
                    .ty = (uint8_t)op_lt,
                    .dst = val,
                    .a = a,
                    .b = b,
                });
                break;
            }
            uint32_t bits = lir_type_bits(op_lt);
            LirVReg a64 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = (uint8_t)op_lt, .dst = a64, .a = a });
            LirVReg b64 = new_vreg(cx), r = new_vreg(cx), inv0 = new_vreg(cx), inv = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = LT_I32, .dst = b64, .a = b });
            emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I64, .dst = r, .a = b64, .b = emit_const(cx, LT_I64, bits - 1) });
            emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = inv0, .a = emit_const(cx, LT_I64, bits), .b = r });
            emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I64, .dst = inv, .a = inv0, .b = emit_const(cx, LT_I64, bits - 1) });
            LirVReg p1 = new_vreg(cx), p2 = new_vreg(cx), r64 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = left ? LI_SHL : LI_LSHR, .ty = LT_I64, .dst = p1, .a = a64, .b = r });
            emit_inst(cx, (LirInst){ .op = left ? LI_LSHR : LI_SHL, .ty = LT_I64, .dst = p2, .a = a64, .b = inv });
            emit_inst(cx, (LirInst){ .op = LI_OR, .ty = LT_I64, .dst = r64, .a = p1, .b = p2 });
            emit_inst(cx, (LirInst){ .op = LI_TRUNC, .ty = (uint8_t)op_lt, .src_ty = LT_I64, .dst = val, .a = r64 });
            break;
        }
        case BOP_EQ: case BOP_NE: case BOP_LT: case BOP_LE: case BOP_GT: case BOP_GE: {
            LirCond cond = LC_EQ;
            switch ((BinaryOp)rv->op) {
            case BOP_EQ: cond = LC_EQ; break;
            case BOP_NE: cond = LC_NE; break;
            case BOP_LT: cond = (flt || sgn) ? LC_SLT : LC_ULT; break;
            case BOP_LE: cond = (flt || sgn) ? LC_SLE : LC_ULE; break;
            case BOP_GT: cond = (flt || sgn) ? LC_SGT : LC_UGT; break;
            case BOP_GE: cond = (flt || sgn) ? LC_SGE : LC_UGE; break;
            default: break;
            }
            emit_inst(cx, (LirInst){ .op = flt ? LI_FCMP : LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)op_lt,
                                     .cond = (uint8_t)cond, .dst = val, .a = a, .b = b });
            break;
        }
        default:
            lower_fail(cx, "unsupported binary op");
            return;
        }
        break;
    }
    case KR_CAST: {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        TypeId ou = type_underlying(cx->c, o0->type);
        if (type_kind(cx->c, ou) == TY_SLICE) {
            LirVReg saddr = 0;
            if (o0->kind == KO_COPY || o0->kind == KO_MOVE) {
                saddr = lower_place_addr(cx, &o0->place, NULL);
            } else {
                LirSlotId ts = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 16, .align = 8, .offset = 0 }));
                saddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = saddr, .slot = ts });
                store_operand_into(cx, saddr, o0->type, o0);
            }
            if (cx->failed) return;
            val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = val, .a = saddr });
            break;
        }
        if (is_wide_integer(ou)) {
            if (dst_u == TY_F32 || dst_u == TY_F64) {
                LirVReg saddr = wide_operand_addr(cx, o0);
                if (cx->failed) return;
                LirVReg args[] = { saddr, emit_const(cx, LT_I8, ou == TY_I128) };
                const uint8_t types[] = { LT_PTR, LT_I8 };
                val = new_vreg(cx);
                emit_call(cx, dst_u == TY_F32 ? LT_F32 : LT_F64, val,
                          dst_u == TY_F32 ? "bhop_native_wide_to_f32" : "bhop_native_wide_to_f64",
                          args, types, 2);
                break;
            }
            TypeId enum_base = type_c_enum_int(cx->c, dst_u);
            TypeId dst_int = enum_base ? enum_base : dst_u;
            if (!type_is_integer(dst_int) && dst_int != TY_CHAR) {
                lower_fail(cx, "cast of a 128-bit integer to a non-integer type");
                return;
            }
            LirVReg saddr = wide_operand_addr(cx, o0);
            if (cx->failed) return;
            WideInt value = load_wide_int(cx, saddr);
            if (rv->op != KC_BITS) {
                bool src_signed = ou == TY_I128, dst_signed = is_signed_type(cx->c, dst_int);
                unsigned __int128 bound = (unsigned __int128)1 << (lir_type_bits(dst_lt) - dst_signed);
                WideInt max = const_wide_int(cx, bound - 1);
                LirVReg ok = compare_wide_int(cx, BOP_LE, src_signed, value, max);
                if (src_signed) {
                    WideInt min = const_wide_int(cx, dst_signed ? -bound : 0);
                    LirVReg above_min = compare_wide_int(cx, BOP_GE, true, value, min);
                    ok = combine_bool(cx, LI_AND, ok, above_min);
                }
                if (dst_int == TY_CHAR) {
                    LirVReg fits = compare_i64(cx, LC_ULE, value.lo, emit_const(cx, LT_I64, 0x10ffff));
                    LirVReg before = compare_i64(cx, LC_ULT, value.lo, emit_const(cx, LT_I64, 0xd800));
                    LirVReg after = compare_i64(cx, LC_UGT, value.lo, emit_const(cx, LT_I64, 0xdfff));
                    ok = combine_bool(cx, LI_AND, ok, fits);
                    ok = combine_bool(cx, LI_AND, ok, combine_bool(cx, LI_OR, before, after));
                } else if (enum_base) {
                    DeclId did = type_decl(cx->c, dst_u);
                    const Decl *decl = decl_get(cx->c, did);
                    LirVReg known = emit_const(cx, LT_I8, 0);
                    for (uint32_t vi = 0; vi < decl->count; vi++) {
                        WideInt tag = const_wide_int(cx, (unsigned __int128)decl_variant(cx->c, did, vi)->value);
                        LirVReg matches = compare_wide_int(cx, BOP_EQ, false, value, tag);
                        known = combine_bool(cx, LI_OR, known, matches);
                    }
                    ok = combine_bool(cx, LI_AND, ok, known);
                }
                check_cast(cx, ok, st->span, "value out of range for the type");
            }
            val = value.lo;
            if (lir_type_bits(dst_lt) < 64) {
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_TRUNC, .ty = (uint8_t)dst_lt, .src_ty = LT_I64,
                                         .dst = val, .a = value.lo });
            }
            break;
        }
        if (rv->op == KC_BITS && scalar_lir_type(cx->c, o0->type) == LT_VOID) {
            LirVReg saddr = 0;
            if (o0->kind == KO_COPY || o0->kind == KO_MOVE) {
                saddr = lower_place_addr(cx, &o0->place, NULL);
            } else {
                uint64_t osz = 0, oal = 1;
                type_layout(cx->c, o0->type, &osz, &oal);
                LirSlotId ts = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){
                    .size = (uint32_t)(osz ? osz : 1), .align = (uint32_t)oal, .offset = 0,
                }));
                saddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = saddr, .slot = ts });
                store_operand_into(cx, saddr, o0->type, o0);
            }
            if (cx->failed) return;
            val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)dst_lt, .dst = val, .a = saddr });
            break;
        }
        LirVReg a = lower_operand_scalar(cx, o0);
        if (cx->failed) return;
        LirType src_lt = scalar_lir_type(cx->c, o0->type);
        if (rv->op == KC_BITS) {
            bool sf_b = is_float_lir(src_lt), df_b = is_float_lir(dst_lt);
            if (sf_b != df_b) {
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_BITCAST, .ty = (uint8_t)dst_lt, .src_ty = (uint8_t)src_lt, .dst = val, .a = a });
            } else {
                val = a;
            }
            break;
        }
        bool sh = is_half_type(cx->c, o0->type);
        bool dh = is_half_type(cx->c, dst_ty);
        if (sh || dh) {
            TypeKind sk = type_kind(cx->c, ou);
            TypeKind dk = type_kind(cx->c, type_underlying(cx->c, dst_ty));
            if (sk == dk) {
                val = a;
            } else if (sh && dh) {
                LirVReg f32 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = sk == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = f32, .a = a });
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = dk == TY_F16 ? LI_F32_TO_F16 : LI_F32_TO_BF16, .ty = LT_I16, .dst = val, .a = f32 });
            } else if (sh && dk == TY_F32) {
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = sk == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = val, .a = a });
            } else if (sh && dk == TY_F64) {
                LirVReg f32 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = sk == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = f32, .a = a });
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_FEXT, .ty = LT_F64, .src_ty = LT_F32, .dst = val, .a = f32 });
            } else if (sh) {
                /* f16/bf16 -> integer (with NaN + destination range check) */
                LirVReg f32 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = sk == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = f32, .a = a });
                val = emit_checked_ftoi(cx, f32, LT_F32, dst_ty, dst_lt, st->span);
            } else if (dh && sk == TY_F32) {
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = dk == TY_F16 ? LI_F32_TO_F16 : LI_F32_TO_BF16, .ty = LT_I16, .dst = val, .a = a });
            } else if (dh && sk == TY_F64) {
                val = new_vreg(cx);
                uint8_t ct = LT_F64;
                emit_call(cx, LT_I16, val, dk == TY_F16 ? "bhop_rt_f64_to_f16" : "bhop_rt_f64_to_bf16", &a, &ct, 1);
            } else {
                /* integer -> f16/bf16 via f64 -> bhop_rt_f64_to_{f16,bf16} */
                LirVReg f64 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ITOF, .ty = LT_F64, .src_ty = (uint8_t)src_lt,
                                         .cond = is_signed_type(cx->c, o0->type) ? 1 : 0, .dst = f64, .a = a });
                val = new_vreg(cx);
                uint8_t ct = LT_F64;
                emit_call(cx, LT_I16, val, dk == TY_F16 ? "bhop_rt_f64_to_f16" : "bhop_rt_f64_to_bf16", &f64, &ct, 1);
            }
            break;
        }
        bool sf = is_float_lir(src_lt), df = is_float_lir(dst_lt);
        if (sf && df) {
            if (src_lt == dst_lt) { val = a; }
            else {
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = dst_lt == LT_F64 ? LI_FEXT : LI_FTRUNC,
                                         .ty = (uint8_t)dst_lt, .src_ty = (uint8_t)src_lt, .dst = val, .a = a });
            }
        } else if (!sf && df) {
            val = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ITOF, .ty = (uint8_t)dst_lt, .src_ty = (uint8_t)src_lt,
                                     .cond = is_signed_type(cx->c, o0->type) ? 1 : 0, .dst = val, .a = a });
        } else if (sf && !df) {
            val = emit_checked_ftoi(cx, a, src_lt, dst_ty, dst_lt, st->span);
        } else {
            if (rv->flags & KRF_CHECKED)
                check_scalar_cast(cx, a, ou, dst_u, src_lt, dst_lt, st->span);
            TypeId enum_base = type_c_enum_int(cx->c, ou);
            uint32_t sb = lir_type_bits(src_lt), db = lir_type_bits(dst_lt);
            if (sb == db) {
                val = a;
            } else if (db < sb) {
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_TRUNC, .ty = (uint8_t)dst_lt, .src_ty = (uint8_t)src_lt, .dst = val, .a = a });
            } else {
                val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = is_signed_type(cx->c, enum_base ? enum_base : ou) ? LI_SEXT : LI_ZEXT,
                                         .ty = (uint8_t)dst_lt, .src_ty = (uint8_t)src_lt, .dst = val, .a = a });
            }
        }
        break;
    }
    default:
        lower_fail(cx, "unsupported rvalue kind in M2");
        return;
    }

    if (cx->failed) return;
    LirVReg dst_addr = lower_place_addr(cx, &st->place, NULL);
    if (cx->failed) return;
    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)dst_lt, .a = dst_addr, .b = val });
}

static uint32_t lir_debug_type_for(LowerCx *cx, TypeId t, int depth)
{
    if (depth > 8)
        return LDT_NONE;
    TypeId ut = type_underlying(cx->c, t);
    switch (type_kind(cx->c, ut)) {
    case TY_I8:    return LDT_I8;
    case TY_I16:   return LDT_I16;
    case TY_I32:   return LDT_I32;
    case TY_I64:
    case TY_ISIZE: return LDT_I64;
    case TY_U8:    return LDT_U8;
    case TY_U16:   return LDT_U16;
    case TY_U32:   return LDT_U32;
    case TY_U64:
    case TY_USIZE: return LDT_U64;
    case TY_F32:   return LDT_F32;
    case TY_F64:   return LDT_F64;
    case TY_BOOL:  return LDT_BOOL;
    case TY_CHAR:  return LDT_CHAR;
    case TY_STR:   return LDT_STR;
    case TY_CSTR:
    case TY_PTR:
    case TY_BORROW: return LDT_PTR;
    case TY_BUF: {
        for (uint32_t i = 0; i < cx->lp->debug_types.len; i++) {
            if (cx->lp->debug_types.items[i].bhop_type == ut)
                return (uint32_t)LDT_COUNT + i;
        }
        uint32_t idx = cx->lp->debug_types.len;
        vec_push(&cx->c->arena, &cx->lp->debug_types, ((LirDebugCompType){
            .bhop_type = ut,
            .kind = LDTK_PTR,
            .name = NULL,
            .size = 8,
            .elem_type = LDT_NONE,
        }));
        TypeId et = type_get(cx->c, ut)->a;
        uint32_t elem_dt = lir_debug_type_for(cx, et, depth + 1);
        cx->lp->debug_types.items[idx].elem_type = elem_dt;
        return (uint32_t)LDT_COUNT + idx;
    }
    case TY_SLICE: {
        for (uint32_t i = 0; i < cx->lp->debug_types.len; i++) {
            if (cx->lp->debug_types.items[i].bhop_type == ut)
                return (uint32_t)LDT_COUNT + i;
        }
        uint32_t idx = cx->lp->debug_types.len;
        const char *tname = type_name(cx->c, ut);
        vec_push(&cx->c->arena, &cx->lp->debug_types, ((LirDebugCompType){
            .bhop_type = ut,
            .kind = LDTK_SLICE,
            .name = tname ? tname : "slice",
            .size = 16,
            .elem_type = LDT_NONE,
        }));
        TypeId et = type_get(cx->c, ut)->a;
        uint32_t elem_dt = lir_debug_type_for(cx, et, depth + 1);
        cx->lp->debug_types.items[idx].elem_type = elem_dt;
        return (uint32_t)LDT_COUNT + idx;
    }
    case TY_STRUCT: {
        for (uint32_t i = 0; i < cx->lp->debug_types.len; i++) {
            if (cx->lp->debug_types.items[i].bhop_type == ut)
                return (uint32_t)LDT_COUNT + i;
        }
        uint64_t sz = 0, al = 1;
        if (!type_layout(cx->c, ut, &sz, &al) || sz == 0 || sz > UINT32_MAX)
            return LDT_NONE;
        const Type *ty = type_get(cx->c, ut);
        Decl *d = decl_get(cx->c, ty->a);
        if (!d || d->recursive)
            return LDT_NONE;
        uint32_t idx = cx->lp->debug_types.len;
        const char *tname = type_name(cx->c, ut);
        vec_push(&cx->c->arena, &cx->lp->debug_types, ((LirDebugCompType){
            .bhop_type = ut,
            .kind = LDTK_STRUCT,
            .name = tname ? tname : "struct",
            .size = (uint32_t)sz,
        }));
        if (d->count > 0) {
            LirDebugField *tmp = malloc(d->count * sizeof *tmp);
            uint32_t nf = 0;
            if (tmp) {
                for (uint32_t fi = 0; fi < d->count; fi++) {
                    Field *fld = decl_field(cx->c, ty->a, fi);
                    uint64_t foff = 0;
                    TypeId fty = 0;
                    if (!fld || !type_struct_field_offset(cx->c, ut, fi, &foff, &fty) || foff > UINT32_MAX)
                        continue;
                    uint32_t fdt = lir_debug_type_for(cx, fty, depth + 1);
                    if (fdt == LDT_NONE)
                        continue;
                    const char *fname = sym_text(&cx->c->names, fld->name);
                    if (!fname || !*fname)
                        continue;
                    tmp[nf++] = (LirDebugField){ .name = fname, .offset = (uint32_t)foff, .dbg_type = fdt };
                }
                if (nf > 0) {
                    uint32_t first = cx->lp->debug_fields.len;
                    for (uint32_t k = 0; k < nf; k++)
                        vec_push(&cx->c->arena, &cx->lp->debug_fields, tmp[k]);
                    cx->lp->debug_types.items[idx].first_field = first;
                    cx->lp->debug_types.items[idx].nfields = nf;
                }
                free(tmp);
            }
        }
        return (uint32_t)LDT_COUNT + idx;
    }
    default:
        return LDT_NONE;
    }
}

static void lower_body(LowerCx *cx, const KirBody *kb)
{
    cx->kb = kb;
    cx->block_bindings = NULL;
    LirFunc *lf = arena_alloc(&cx->c->arena, sizeof *lf);
    memset(lf, 0, sizeof *lf);
    lf->name = inst_sym_name(cx->c, cx->kp, kb->inst);
    lf->exported = false;
    const KirInstance *in = &cx->kp->instances.items[kb->inst];
    if (in->fn && (decl_get(cx->c, in->fn)->attrs & DA_EXPORT))
        lf->exported = true;
    if (!lf->exported)
        lf->debug_sym = kir_inst_sym(cx->c, cx->kp, kb->inst);
    if ((in->kind == KI_FN || in->kind == KI_CLOSURE) && !in->aux) {
        const Decl *fd = in->fn ? decl_get(cx->c, in->fn) : NULL;
        if (in->kind == KI_CLOSURE || in->ntargs || !fd || !file_in_std(cx->c, fd->file))
            lf->keep = true;
    }
    lf->ret_ty = (uint8_t)scalar_lir_type(cx->c, kb->locals.items[0].type);
    cx->lf = lf;
    cx->sret_slot = UINT32_MAX;
    cx->sret_size = 0;
    cx->ret_abi = abi_classify_ret(cx->c, kb->locals.items[0].type);
    bool arm64_c = lf->exported && cx->target->arch == TARGET_ARCH_AARCH64;
    if (arm64_c) {
        cx->ret_abi = arm64_c_record(cx->c, kb->locals.items[0].type, cx->ret_abi, true);
        if (cx->ret_abi.hfa.count)
            arm64_hfa_signature(cx->c, &lf->arm64_hfas, kb->nparams * 3 + 1)->result = cx->ret_abi.hfa;
        lf->arm64_indirect_result = cx->ret_abi.kind == ABI_INDIRECT;
    }
    if (lf->exported && cx->target->abi == TARGET_ABI_SYSV_AMD64) {
        lf->c_signature = new_c_signature(cx->c, kb->nparams);
        if (lf->ret_ty == LT_VOID && cx->ret_abi.kind != ABI_VOID) {
            lf->c_signature->result = kb->locals.items[0].type;
            cx->ret_abi.kind = ABI_INDIRECT;
        }
    }
    uint64_t ret_sz = cx->ret_abi.size, ret_al = cx->ret_abi.align;
    bool reg_agg = (cx->ret_abi.kind == ABI_REG_PAIR);
    bool agg_ret = (cx->ret_abi.kind == ABI_INDIRECT);
    if (kb->nparams + (agg_ret ? 1u : 0u) > 32) {
        lower_fail(cx, "function with >32 parameters");
        return;
    }

    cx->local_slot = arena_alloc(&cx->c->arena, kb->locals.len * sizeof *cx->local_slot);
    cx->param_is_ro_ptr = arena_alloc(&cx->c->arena, kb->locals.len * sizeof *cx->param_is_ro_ptr);
    memset(cx->param_is_ro_ptr, 0, kb->locals.len * sizeof *cx->param_is_ro_ptr);
    cx->param_slice_ptr_slot = arena_alloc(&cx->c->arena, kb->locals.len * sizeof *cx->param_slice_ptr_slot);
    cx->param_slice_len_slot = arena_alloc(&cx->c->arena, kb->locals.len * sizeof *cx->param_slice_len_slot);
    for (uint32_t i = 0; i < kb->locals.len; i++) {
        cx->param_slice_ptr_slot[i] = UINT32_MAX;
        cx->param_slice_len_slot[i] = UINT32_MAX;
    }

    /* Detect read-only aggregate params, loops, calls (for leaf bhop_frec elision), and slice .ptr/.len uses. */
    bool param_mutated[33];
    bool param_uses_ptr[33];
    bool param_uses_len[33];
    memset(param_mutated, 0, sizeof param_mutated);
    memset(param_uses_ptr, 0, sizeof param_uses_ptr);
    memset(param_uses_len, 0, sizeof param_uses_len);
    cx->local_escaped = arena_alloc(&cx->c->arena, (kb->locals.len + 1) * sizeof *cx->local_escaped);
    memset(cx->local_escaped, 0, (kb->locals.len + 1) * sizeof *cx->local_escaped);
    bool has_intrinsic = false;
    bool has_loop = false;
    bool fn_has_call = false;
    for (uint32_t bi = 0; bi < kb->blocks.len; bi++) {
        const KirBlock *kbb = &kb->blocks.items[bi];
        if ((kbb->term.kind == KT_GOTO && kbb->term.target <= bi) ||
            (kbb->term.kind == KT_BRANCH && (kbb->term.target <= bi || kbb->term.other <= bi)))
            has_loop = true;
        for (uint32_t si = 0; si < kbb->stmts.len; si++) {
            const KirStmt *st = &kbb->stmts.items[si];
            if (st->kind == KS_RUNTIME || st->kind == KS_PANIC || st->kind == KS_FORMAT)
                fn_has_call = true;
            if (st->kind == KS_RUNTIME && !strncmp(sym_text(&cx->c->names, st->format), "bhop_x:", 7))
                has_intrinsic = true;
            if ((st->kind == KS_ASSIGN || st->kind == KS_DROP) &&
                st->place.base_kind == KB_LOCAL && st->place.base <= kb->nparams && st->place.base < 33) {
                param_mutated[st->place.base] = true;
            }
            if (st->kind == KS_ASSIGN &&
                (st->rv.kind == KR_REF || st->rv.kind == KR_SLICE ||
                 (st->rv.kind == KR_VIEW && st->rv.op == KV_OF_ARRAY)) &&
                st->rv.place.base_kind == KB_LOCAL && st->rv.place.base < kb->locals.len) {
                cx->local_escaped[st->rv.place.base] = true;
            }
            if (st->kind == KS_ASSIGN && st->rv.kind == KR_REF && (st->rv.flags & KRF_MUT) &&
                st->rv.place.base_kind == KB_LOCAL && st->rv.place.base <= kb->nparams && st->rv.place.base < 33) {
                param_mutated[st->rv.place.base] = true;
            }
            if (st->kind == KS_ASSIGN) {
                if (st->rv.kind == KR_CALL || st->rv.kind == KR_DYN_CALL)
                    fn_has_call = true;
                if (st->rv.kind == KR_LEN && st->rv.nops > 0) {
                    const KirOperand *o0 = &kb->operands.items[st->rv.first_op];
                    if ((o0->kind == KO_COPY || o0->kind == KO_MOVE) &&
                        o0->place.base_kind == KB_LOCAL && o0->place.nproj == 0 &&
                        o0->place.base <= kb->nparams && o0->place.base < 33)
                        param_uses_len[o0->place.base] = true;
                } else if (st->rv.kind == KR_SLICE && st->rv.place.base_kind == KB_LOCAL &&
                           st->rv.place.nproj == 0 && st->rv.place.base <= kb->nparams && st->rv.place.base < 33) {
                    param_uses_ptr[st->rv.place.base] = true;
                } else if (st->rv.kind == KR_LANES && st->rv.op == KL_LOAD && st->rv.nops > 0) {
                    const KirOperand *o0 = &kb->operands.items[st->rv.first_op];
                    if ((o0->kind == KO_COPY || o0->kind == KO_MOVE) &&
                        o0->place.base_kind == KB_LOCAL && o0->place.nproj == 0 &&
                        o0->place.base <= kb->nparams && o0->place.base < 33)
                        param_uses_ptr[o0->place.base] = true;
                }
                for (uint32_t oi = 0; oi < st->rv.nops; oi++) {
                    const KirOperand *op = &kb->operands.items[st->rv.first_op + oi];
                    if ((op->kind == KO_COPY || op->kind == KO_MOVE) &&
                        op->place.base_kind == KB_LOCAL && op->place.nproj > 0 &&
                        kb->projs.items[op->place.first_proj].kind == KP_INDEX &&
                        op->place.base <= kb->nparams && op->place.base < 33)
                        param_uses_ptr[op->place.base] = true;
                }
            }
        }
    }
    /* Slot layout must match arm64_emit.c's parameter spilling:
     *   - if scalar ret_ty != LT_VOID: slot 0 is _0 (return value)
     *   - next slots (1 per non-void param in param_tys) receive incoming register args!
     *   - remaining slots hold _0 (if agg_ret), aggregate param value copies, and body locals. */
    if (lf->ret_ty != LT_VOID) {
        uint64_t rsz = 0, ral = 1;
        type_layout(cx->c, kb->locals.items[0].type, &rsz, &ral);
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = (uint32_t)rsz, .align = (uint32_t)ral, .offset = 0 }));
        cx->local_slot[0] = 0;
    } else {
        cx->local_slot[0] = UINT32_MAX;
    }

    if (agg_ret) {
        cx->sret_slot = lf->slots.len;
        cx->sret_size = ret_sz;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
        vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)LT_PTR);
    }

    /* Reserve incoming register-spill slots for parameters 1..nparams. */
    LirSlotId agg_param_ptr_slot[32];
    uint64_t agg_param_sz[32];
    uint32_t nagg_params = 0;
    uint32_t agg_param_lid[32];
    LirSlotId sl_param_ptr_slot[32];
    LirSlotId sl_param_len_slot[32];
    uint32_t sl_param_lid[32];
    uint32_t nsl_params = 0;
    uint32_t ipcp_lid[8];
    LirType ipcp_lt[8];
    uint64_t ipcp_cval[8];
    uint32_t nipcp = 0;
    for (uint32_t i = 1; i <= kb->nparams; i++) {
        const KirLocal *kl = &kb->locals.items[i];
        AbiClass pa = abi_classify_param(cx->c, kl->type, kl->by_pointer, kl->by_ref);
        if (arm64_c && !kl->by_pointer) {
            pa = arm64_c_record(cx->c, kl->type, pa, true);
            if (pa.hfa.count)
                arm64_hfa_signature(cx->c, &lf->arm64_hfas, kb->nparams * 3 + 1)->args[lf->param_tys.len] = pa.hfa;
        }
        if (arm64_pad_record(cx->target, pa, lf->param_tys.items, lf->arm64_indirect_result, lf->param_tys.len, lf->arm64_hfas)) {
            vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 8, .align = 8 }));
            vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)LT_I64);
        }
        if (lf->c_signature && pa.kind != ABI_VOID && pa.kind != ABI_SCALAR) {
            lf->c_signature->args[lf->param_tys.len] = kl->type;
            pa.kind = ABI_INDIRECT;
        }
        if (pa.kind == ABI_VOID) {
            cx->local_slot[i] = UINT32_MAX;
            vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)LT_VOID);
        } else if (pa.kind == ABI_SCALAR) {
            LirSlotId sid = lf->slots.len;
            vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = (uint32_t)pa.size, .align = (uint32_t)pa.align, .offset = 0 }));
            cx->local_slot[i] = sid;
            vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)pa.lt0);
            if (!cx->c->opt_debug && i <= 8 && !param_mutated[i] && !cx->local_escaped[i] &&
                cx->inst_call_cnt && cx->inst_call_cnt[kb->inst] > 0 &&
                cx->inst_call_cnt[kb->inst] != UINT32_MAX &&
                cx->ipcp_state && cx->ipcp_state[(size_t)kb->inst * 8u + (i - 1u)] == IPCP_SCALAR &&
                (pa.lt0 == LT_I8 || pa.lt0 == LT_I16 || pa.lt0 == LT_I32 || pa.lt0 == LT_I64)) {
                ipcp_lid[nipcp] = i;
                ipcp_lt[nipcp] = pa.lt0;
                ipcp_cval[nipcp] = cx->ipcp_val[(size_t)kb->inst * 8u + (i - 1u)];
                nipcp++;
            }
        } else if (pa.kind == ABI_REG_PAIR) {
            LirSlotId ptr_sid = lf->slots.len;
            vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)pa.lt0);
            LirSlotId len_sid = UINT32_MAX;
            if (pa.lt1 != LT_VOID) {
                len_sid = lf->slots.len;
                vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 8, .align = 8 }));
                vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)pa.lt1);
            }
            if (!cx->c->opt_debug && i < 33 && !param_mutated[i] && type_kind(cx->c, type_underlying(cx->c, kl->type)) == TY_SLICE) {
                cx->param_slice_ptr_slot[i] = ptr_sid;
                cx->param_slice_len_slot[i] = len_sid;
            }
            sl_param_ptr_slot[nsl_params] = ptr_sid;
            sl_param_len_slot[nsl_params] = len_sid;
            sl_param_lid[nsl_params] = i;
            nsl_params++;
            cx->local_slot[i] = UINT32_MAX;
        } else if (i < 33 && !param_mutated[i]) {
            LirSlotId ptr_sid = lf->slots.len;
            vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)LT_PTR);
            cx->local_slot[i] = ptr_sid;
            cx->param_is_ro_ptr[i] = true;
        } else {
            LirSlotId ptr_sid = lf->slots.len;
            vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)LT_PTR);
            agg_param_ptr_slot[nagg_params] = ptr_sid;
            agg_param_sz[nagg_params] = pa.size;
            agg_param_lid[nagg_params] = i;
            nagg_params++;
            cx->local_slot[i] = UINT32_MAX;
        }
    }

    cx->tc_file_slot = UINT32_MAX;
    cx->tc_line_slot = UINT32_MAX;
    cx->tc_col_slot = UINT32_MAX;
    if (!kb->closure && inst_tracks_caller(cx->c, cx->kp, kb->inst)) {
        cx->tc_file_slot = lf->slots.len;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
        vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)LT_PTR);
        cx->tc_line_slot = lf->slots.len;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 4, .align = 4, .offset = 0 }));
        vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)LT_I32);
        cx->tc_col_slot = lf->slots.len;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 4, .align = 4, .offset = 0 }));
        vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)LT_I32);
    }

    if (agg_ret) {
        if (!has_intrinsic) {
            /* Direct sret: write _0 directly through incoming x0 pointer, zero return memcpy! */
            cx->local_slot[0] = cx->sret_slot;
            cx->param_is_ro_ptr[0] = true;
        } else {
            LirSlotId sid = lf->slots.len;
            vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = (uint32_t)ret_sz, .align = (uint32_t)ret_al, .offset = 0 }));
            cx->local_slot[0] = sid;
        }
    } else if (reg_agg) {
        /* Allocate _0 after param slots so SROA (Pass 0) can decompose it into scalar registers! */
        LirSlotId sid = lf->slots.len;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = (uint32_t)ret_sz, .align = (uint32_t)(ret_al < 8 ? 8 : ret_al), .offset = 0 }));
        cx->local_slot[0] = sid;
    }
    for (uint32_t k = 0; k < nagg_params; k++) {
        uint32_t lid = agg_param_lid[k];
        uint64_t sz = 0, al = 1;
        type_layout(cx->c, kb->locals.items[lid].type, &sz, &al);
        LirSlotId sid = lf->slots.len;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = (uint32_t)sz, .align = (uint32_t)al, .offset = 0 }));
        cx->local_slot[lid] = sid;
    }
    for (uint32_t k = 0; k < nsl_params; k++) {
        uint32_t lid = sl_param_lid[k];
        LirSlotId sid = lf->slots.len;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 16, .align = 8, .offset = 0 }));
        cx->local_slot[lid] = sid;
    }
    bool known_length[32] = {0};
    for (uint32_t k = 0; k < nsl_params; k++) {
        uint32_t lid = sl_param_lid[k];
        if (lid > 8 || cx->param_slice_len_slot[lid] == UINT32_MAX ||
            !cx->inst_call_cnt[kb->inst] || cx->inst_call_cnt[kb->inst] == UINT32_MAX ||
            cx->ipcp_state[(size_t)kb->inst * 8 + lid - 1] != IPCP_SLICE_LEN) continue;
        known_length[k] = true;
        sl_param_len_slot[k] = cx->param_slice_len_slot[lid] = lf->slots.len;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){.size = 8, .align = 8}));
    }
    /* Redirect IPCP-constant scalar params to dedicated single-write temp slots so
     * Pass 1b constant propagation, Pass 3 branch folding, and prove fold them away. */
    for (uint32_t k = 0; k < nipcp; k++) {
        uint32_t lid = ipcp_lid[k];
        uint32_t sz = (ipcp_lt[k] == LT_I8) ? 1u : (ipcp_lt[k] == LT_I16) ? 2u : (ipcp_lt[k] == LT_I32) ? 4u : 8u;
        LirSlotId csid = lf->slots.len;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = sz, .align = sz, .offset = 0 }));
        cx->local_slot[lid] = csid;
    }

    /* NRVO (Named Return Value Optimization): for direct-sret functions, if every write
     * to _0 is `_0 = move nrvo_lid` (same type, non-param local) and _0 is never read,
     * alias nrvo_lid directly onto cx->sret_slot to eliminate the return memcpy! */
    LocalId nrvo_lid = 0;
    if (agg_ret && !has_intrinsic && !(cx->has_concurrency && fn_has_call)) {
        bool nrvo_ok = true;
        for (uint32_t bi = 0; bi < kb->blocks.len && nrvo_ok; bi++) {
            const KirBlock *kbb = &kb->blocks.items[bi];
            for (uint32_t si = 0; si < kbb->stmts.len && nrvo_ok; si++) {
                const KirStmt *st = &kbb->stmts.items[si];
                if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && st->place.base == 0) {
                    if (st->place.nproj == 0 && st->rv.kind == KR_USE && st->rv.nops == 1 &&
                        !(st->rv.flags & KRF_RETAIN)) {
                        const KirOperand *uop = &kb->operands.items[st->rv.first_op];
                        if (uop->kind == KO_MOVE && uop->place.base_kind == KB_LOCAL &&
                            uop->place.nproj == 0 && uop->place.base > kb->nparams &&
                            uop->place.base < kb->locals.len &&
                            !kb->locals.items[uop->place.base].by_pointer &&
                            !kb->locals.items[uop->place.base].by_ref &&
                            kb->locals.items[uop->place.base].type == kb->locals.items[0].type) {
                            if (nrvo_lid == 0) nrvo_lid = uop->place.base;
                            else if (nrvo_lid != uop->place.base) nrvo_ok = false;
                            continue;
                        }
                    }
                    nrvo_ok = false;
                }
                if (st->kind == KS_ASSIGN && st->rv.kind == KR_REF &&
                    st->rv.place.base_kind == KB_LOCAL && st->rv.place.base == 0)
                    nrvo_ok = false;
                if (st->kind == KS_DROP && st->place.base_kind == KB_LOCAL && st->place.base == 0)
                    nrvo_ok = false;
            }
        }
        for (uint32_t oi = 0; oi < kb->operands.len && nrvo_ok; oi++) {
            const KirOperand *op = &kb->operands.items[oi];
            if ((op->kind == KO_COPY || op->kind == KO_MOVE) &&
                op->place.base_kind == KB_LOCAL && op->place.base == 0)
                nrvo_ok = false;
        }
        if (!nrvo_ok) nrvo_lid = 0;
    }

    /* Read-only aggregate local aliasing: when KIR inlining binds an immutable aggregate
     * parameter via `tmp = self.field` (single KS_ASSIGN from a pure field projection of an
     * immutable param_is_ro_ptr, never mutated or dropped), keep `tmp` as an 8-byte pointer
     * alias instead of emitting a large stack slot + LI_MEMCPY. */
    bool *ro_local = arena_alloc(&cx->c->arena, kb->locals.len * sizeof *ro_local);
    memset(ro_local, 0, kb->locals.len * sizeof *ro_local);
    {
        uint32_t *ro_cnt = arena_alloc(&cx->c->arena, kb->locals.len * sizeof *ro_cnt);
        bool *ro_bad = arena_alloc(&cx->c->arena, kb->locals.len * sizeof *ro_bad);
        memset(ro_cnt, 0, kb->locals.len * sizeof *ro_cnt);
        memset(ro_bad, 0, kb->locals.len * sizeof *ro_bad);
        for (uint32_t bi = 0; bi < kb->blocks.len; bi++) {
            const KirBlock *kbb = &kb->blocks.items[bi];
            for (uint32_t si = 0; si < kbb->stmts.len; si++) {
                const KirStmt *st = &kbb->stmts.items[si];
                if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL &&
                    st->place.base > kb->nparams && st->place.base < kb->locals.len) {
                    LocalId lid = st->place.base;
                    if (st->place.nproj == 0 && st->rv.kind == KR_USE && st->rv.nops == 1 &&
                        !(st->rv.flags & KRF_RETAIN)) {
                        const KirOperand *uop = &kb->operands.items[st->rv.first_op];
                        bool src_ok = false;
                        if ((uop->kind == KO_COPY || uop->kind == KO_MOVE) &&
                            uop->place.base_kind == KB_LOCAL &&
                            uop->place.base >= 1 && uop->place.base <= kb->nparams &&
                            cx->param_is_ro_ptr[uop->place.base]) {
                            src_ok = true;
                            for (uint32_t pi = 0; pi < uop->place.nproj; pi++) {
                                KirProjKind pk = kb->projs.items[uop->place.first_proj + pi].kind;
                                if (pk != KP_FIELD) { src_ok = false; break; }
                            }
                        }
                        if (src_ok) ro_cnt[lid]++;
                        else ro_bad[lid] = true;
                    } else {
                        ro_bad[lid] = true;
                    }
                }
                if ((st->kind == KS_DROP || st->kind == KS_FORMAT) &&
                    st->place.base_kind == KB_LOCAL &&
                    st->place.base > kb->nparams && st->place.base < kb->locals.len) {
                    ro_bad[st->place.base] = true;
                }
                if (st->kind == KS_ASSIGN && (st->rv.kind == KR_REF || st->rv.kind == KR_SLICE) &&
                    (st->rv.flags & KRF_MUT) && st->rv.place.base_kind == KB_LOCAL &&
                    st->rv.place.base > kb->nparams && st->rv.place.base < kb->locals.len) {
                    ro_bad[st->rv.place.base] = true;
                }
            }
        }
        for (uint32_t i = kb->nparams + 1; i < kb->locals.len; i++) {
            if (i == nrvo_lid || ro_bad[i] || ro_cnt[i] != 1) continue;
            const KirLocal *kl = &kb->locals.items[i];
            if (kl->by_pointer || kl->by_ref) continue;
            if (scalar_lir_type(cx->c, kl->type) != LT_VOID) continue;
            uint64_t sz = 0, al = 1;
            if (type_layout(cx->c, kl->type, &sz, &al) && sz > 16)
                ro_local[i] = true;
        }
    }

    for (uint32_t i = kb->nparams + 1; i < kb->locals.len; i++) {
        if (nrvo_lid && i == nrvo_lid) {
            cx->local_slot[i] = cx->sret_slot;
            cx->param_is_ro_ptr[i] = true;
            continue;
        }
        if (ro_local[i]) {
            LirSlotId sid = lf->slots.len;
            vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            cx->local_slot[i] = sid;
            cx->param_is_ro_ptr[i] = true;
            continue;
        }
        const KirLocal *kl = &kb->locals.items[i];
        uint64_t sz = 0, al = 1;
        if (kl->by_pointer || kl->by_ref) {
            sz = 8; al = 8;
        } else if (!type_layout(cx->c, kl->type, &sz, &al) || sz == 0) {
            cx->local_slot[i] = UINT32_MAX;
            continue;
        }
        LirSlotId sid = lf->slots.len;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = (uint32_t)sz, .align = (uint32_t)al, .offset = 0 }));
        cx->local_slot[i] = sid;
    }

    /* Record DWARF debug info for named parameters and user locals. */
    for (uint32_t i = 1; i < kb->locals.len; i++) {
        const KirLocal *kl = &kb->locals.items[i];
        if (!kl->name || cx->local_slot[i] == UINT32_MAX)
            continue;
        const char *vname = sym_text(&cx->c->names, kl->name);
        if (!vname || !*vname || vname[0] == '_')
            continue;
        uint32_t dt = lir_debug_type_for(cx, kl->type, 0);
        if (dt == LDT_NONE)
            continue;
        bool by_ptr = kl->by_pointer || kl->by_ref || cx->param_is_ro_ptr[i];
        vec_push(&cx->c->arena, &lf->debug_vars, ((LirDebugVar){
            .name = vname,
            .slot = cx->local_slot[i],
            .dbg_type = dt,
            .is_param = (i <= kb->nparams),
            .by_ptr = by_ptr,
        }));
    }

    (void)has_loop; (void)param_uses_ptr; (void)param_uses_len;

    for (uint32_t bi = 0; bi < kb->blocks.len; bi++)
        (void)new_block(cx);

    /* Collect flagged droppable locals for stack-threaded cancellation cleanup (bhop_frec).
     * Only needed when the program uses structured concurrency AND this function can
     * transitively reach a cancellation point (non-cancelling helpers pay zero overhead!). */
    typedef struct FrecEntry { LocalId obj; LocalId flag; uint32_t drop_id; } FrecEntry;
    FrecEntry frecs[64];
    uint32_t nfrecs = 0;
    bool need_frec = cx->has_concurrency && fn_has_call &&
                     (!cx->inst_can_cancel || cx->inst_can_cancel[kb->inst]);
    for (uint32_t bi = 0; need_frec && bi < kb->blocks.len; bi++) {
        const KirBlock *kbb = &kb->blocks.items[bi];
        for (uint32_t si = 0; si < kbb->stmts.len; si++) {
            const KirStmt *st = &kbb->stmts.items[si];
            if (st->kind == KS_DROP && st->local && st->rv.op != KDROP_BOX &&
                st->place.base_kind == KB_LOCAL && st->place.nproj == 0 && st->aux) {
                LocalId ol = st->place.base, fl = st->local;
                if (cx->local_slot[ol] == UINT32_MAX || cx->local_slot[fl] == UINT32_MAX) continue;
                bool dup = false;
                for (uint32_t k = 0; k < nfrecs; k++) {
                    if (frecs[k].obj == ol && frecs[k].flag == fl) { dup = true; break; }
                }
                if (!dup && nfrecs < 64) {
                    frecs[nfrecs++] = (FrecEntry){ .obj = ol, .flag = fl, .drop_id = st->aux };
                    require_drop(cx, st->aux);
                }
            }
        }
    }

    cx->frec_slot = UINT32_MAX;
    const char *frec_fn_name = NULL;
    if (nfrecs > 0) {
        cx->frec_slot = lf->slots.len;
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){
            .size = 24u + 16u * nfrecs, .align = 8, .offset = 0,
        }));
        char fbuf[64];
        snprintf(fbuf, sizeof fbuf, "kfrec_%u", ++cx->next_helper_id);
        frec_fn_name = arena_strndup(&cx->c->arena, fbuf, strlen(fbuf));
    }

    /* Initialize fallback 16B slots for register-pair slice params (SROA+DSE removes if unused)
     * and copy mutable aggregate params at entry of bb0. */
    cx->cur_bb = 0;
    LirVReg export_token = 0;
    if (lf->exported) {
        export_token = new_vreg(cx);
        emit_call(cx, LT_I32, export_token, "bhop_export_enter", NULL, NULL, 0);
    }
    for (uint32_t k = 0; k < nipcp; k++) {
        LirVReg ca = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ca, .slot = cx->local_slot[ipcp_lid[k]] });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)ipcp_lt[k], .a = ca,
                                 .b = emit_const(cx, ipcp_lt[k], ipcp_cval[k]) });
    }
    for (uint32_t k = 0; k < nsl_params; k++) {
        LirVReg pa = new_vreg(cx), pv = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = sl_param_ptr_slot[k] });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = pv, .a = pa });
        LirVReg lv = 0;
        if (sl_param_len_slot[k] != UINT32_MAX) {
            LirVReg la = new_vreg(cx);
            lv = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = la, .slot = sl_param_len_slot[k] });
            if (known_length[k]) {
                uint64_t length = cx->ipcp_val[(size_t)kb->inst * 8 + sl_param_lid[k] - 1];
                emit_inst(cx, (LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = lv, .imm = length });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = la, .b = lv });
            } else emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = lv, .a = la });
        }
        LirVReg dst = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = dst, .slot = cx->local_slot[sl_param_lid[k]] });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = dst, .b = pv });
        if (lv)
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, dst, 8), .b = lv });
    }
    for (uint32_t k = 0; k < nagg_params; k++) {
        LirVReg pslot = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pslot, .slot = agg_param_ptr_slot[k] });
        LirVReg src_ptr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = src_ptr, .a = pslot });
        LirVReg dst_ptr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = dst_ptr, .slot = cx->local_slot[agg_param_lid[k]] });
        emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = dst_ptr, .b = src_ptr, .imm = agg_param_sz[k] });
    }

    init_drop_flags(cx);

    /* Initialize and push stack-threaded cancellation cleanup frame if needed. */
    if (cx->frec_slot != UINT32_MAX) {
        LirVReg faddr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = faddr, .slot = cx->frec_slot });
        LirVReg fp = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_FRAME_ADDR, .ty = LT_PTR, .dst = fp });
        LirVReg fn_p = emit_sym_addr(cx, frec_fn_name);
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, faddr, 8), .b = fn_p });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, faddr, 16), .b = fp });
        for (uint32_t k = 0; k < nfrecs; k++) {
            LirVReg oaddr = new_vreg(cx), fladdr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = oaddr, .slot = cx->local_slot[frecs[k].obj] });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = fladdr, .slot = cx->local_slot[frecs[k].flag] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, faddr, 24u + 16u * k), .b = oaddr });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, faddr, 32u + 16u * k), .b = fladdr });
        }
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, "bhop_frec_push", &faddr, &at, 1);
    }

    /* Mark loop blocks in kb so the cost-model inliner knows which call sites are hot. */
    bool *kb_in_loop = arena_alloc(&cx->c->arena, (kb->blocks.len + 1) * sizeof *kb_in_loop);
    memset(kb_in_loop, 0, (kb->blocks.len + 1) * sizeof *kb_in_loop);
    for (uint32_t bi = 0; bi < kb->blocks.len; bi++) {
        const KirTerm *kt = &kb->blocks.items[bi].term;
        if ((kt->kind == KT_GOTO || kt->kind == KT_BRANCH) && kt->target <= bi) {
            for (uint32_t b = kt->target; b <= bi; b++) kb_in_loop[b] = true;
        }
        if (kt->kind == KT_BRANCH && kt->other <= bi) {
            for (uint32_t b = kt->other; b <= bi; b++) kb_in_loop[b] = true;
        }
    }

    for (uint32_t bi = 0; bi < kb->blocks.len && !cx->failed; bi++) {
        cx->cur_bb = bi;
        cx->caller_in_loop = kb_in_loop[bi];
        const KirBlock *kbb = &kb->blocks.items[bi];
        bool intrinsic_ret = false;
        for (uint32_t si = 0; si < kbb->stmts.len && !cx->failed; si++) {
            const KirStmt *st = &kbb->stmts.items[si];
            set_debug_span(cx, st->span);
            switch (st->kind) {
            case KS_ASSIGN:
                lower_assign(cx, st);
                break;
            case KS_STORAGE_DEAD:
                break;
            case KS_TRACE:
                lower_error_trace(cx, st);
                break;
            case KS_DROP:
                lower_drop_stmt(cx, st);
                break;
            case KS_FORMAT: {
                LirVReg paddr = lower_place_addr(cx, &st->place, NULL);
                LirVReg fp = lower_operand_scalar(cx, &kb->operands.items[st->first_op]);
                if (cx->failed) break;
                LirVReg fa[2] = { paddr, fp };
                uint8_t ft[2] = { LT_PTR, LT_PTR };
                emit_call(cx, LT_VOID, 0, get_or_emit_fmt(cx, st->aux), fa, ft, 2);
                break;
            }
            case KS_KPRINT:
                lir_lower_kprint(cx, st);
                break;
            case KS_PANIC: {
                const char *pk = st->format ? sym_text(&cx->c->names, st->format) : "explicit";
                uint64_t pk_off = add_rodata(cx, pk, strlen(pk), true);

                LirSlotId ms = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 24, .align = 8, .offset = 0 }));
                LirVReg maddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = maddr, .slot = ms });
                store_operand_into(cx, maddr, kb->operands.items[st->first_op].type, &kb->operands.items[st->first_op]);
                LirVReg pa[5] = { emit_rodata_addr(cx, pk_off), maddr };
                emit_panic_site(cx, st->span, pa + 2);
                uint8_t pt[5] = { LT_PTR, c_string_arg(cx), LT_PTR, LT_I32, LT_I32 };
                emit_call(cx, LT_VOID, 0, "bhop_panic_str", pa, pt, 5);
                emit_inst(cx, (LirInst){ .op = LI_TRAP });
                break;
            }
            case KS_CHECK_SOME: {
                LirVReg tag = lower_operand_scalar(cx, &kb->operands.items[st->first_op]);
                if (cx->failed) break;
                if (cx->tc_file_slot != UINT32_MAX) {
                    emit_panic_if_false(cx, tag, st->span, "unwrap-null", "unwrapped a null optional with `!`");
                } else {
                    emit_inst(cx, (LirInst){ .op = LI_CHECK_SOME, .ty = LT_VOID, .a = tag });
                }
                break;
            }
            case KS_CHECK_BOUNDS: {
                LirVReg idx = lower_operand_scalar(cx, &kb->operands.items[st->first_op]);
                LirVReg len = lower_operand_scalar(cx, &kb->operands.items[st->first_op + 1]);
                if (cx->failed) break;
                if (cx->tc_file_slot != UINT32_MAX) {
                    LirVReg ok = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULT,
                                             .dst = ok, .a = idx, .b = len });
                    emit_panic_if_false(cx, ok, st->span, "index-out-of-bounds", "index out of bounds");
                } else {
                    emit_inst(cx, (LirInst){ .op = LI_CHECK_BOUNDS, .ty = LT_VOID, .a = idx, .b = len });
                }
                break;
            }
            case KS_RUNTIME:
                if (lir_lower_runtime_stmt(cx, st))
                    intrinsic_ret = true;
                break;
            case KS_BARRIER:
                break;
            case KS_ONCE: {
                DeclId d = st->aux;
                uint32_t goff = u32map_lookup(&cx->global_off, d);
                if (!goff) {
                    TypeId gty = decl_get(cx->c, d)->type;
                    uint64_t gsz = 0, gal = 1;
                    if (type_layout(cx->c, gty, &gsz, &gal) && gsz > 0) {
                        add_data_align(cx, (uint32_t)(gal < 8 ? 8 : gal));
                        uint32_t off = cx->lp->data.len;
                        for (uint64_t b = 0; b < gsz; b++)
                            vec_push(&cx->c->arena, &cx->lp->data, 0);
                        u32map_put(&cx->c->arena, &cx->global_off, d, off + 1u);
                        goff = off + 1u;
                    }
                }
                uint32_t ooff = u32map_lookup(&cx->once_off, d);
                if (!ooff) {
                    add_data_align(cx, 8);
                    uint32_t off = cx->lp->data.len;
                    for (uint32_t b = 0; b < 48; b++)
                        vec_push(&cx->c->arena, &cx->lp->data, 0);
                    u32map_put(&cx->c->arena, &cx->once_off, d, off + 1u);
                    ooff = off + 1u;
                }
                uint32_t init_inst = 0;
                if (!u32map_get(&cx->kp->plain_inst, d, &init_inst)) {
                    lower_fail(cx, "once let without initializer");
                    break;
                }
                require_inst(cx, init_inst);
                LirVReg ko_ptr = emit_data_addr(cx, ooff - 1u);
                LirVReg st_val = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = st_val, .a = ko_ptr });
                LirVReg not_done = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I32, .cond = LC_NE,
                                         .dst = not_done, .a = st_val, .b = emit_const(cx, LT_I32, 2) });
                LirBlockId init_bb = new_block(cx);
                LirBlockId run_bb = new_block(cx);
                LirBlockId done_bb = new_block(cx);
                lf->blocks.items[cx->cur_bb].term = (LirTerm){
                    .kind = LTERM_BR, .val = not_done, .target = init_bb, .other = done_bb,
                };
                cx->cur_bb = init_bb;

                LirVReg ba[4] = { ko_ptr };
                emit_panic_site(cx, st->span, ba + 1);
                uint8_t bt[4] = { LT_PTR, LT_PTR, LT_I32, LT_I32 };
                LirVReg should_run = new_vreg(cx);
                emit_call(cx, LT_I8, should_run, "bhop_once_begin", ba, bt, 4);
                lf->blocks.items[cx->cur_bb].term = (LirTerm){
                    .kind = LTERM_BR, .val = should_run, .target = run_bb, .other = done_bb,
                };
                cx->cur_bb = run_bb;
                TypeId gty = decl_get(cx->c, d)->type;
                AbiClass gabi = abi_classify_ret(cx->c, gty);
                const char *ifn = inst_sym_name(cx->c, cx->kp, init_inst);
                if (gabi.kind == ABI_SCALAR && goff) {
                    LirVReg r = new_vreg(cx);
                    emit_call(cx, gabi.lt0, r, ifn, NULL, NULL, 0);
                    LirVReg g_ptr = emit_data_addr(cx, goff - 1u);
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)gabi.lt0, .a = g_ptr, .b = r });
                } else if (gabi.kind == ABI_REG_PAIR && goff) {
                    LirVReg r0 = new_vreg(cx);
                    emit_call(cx, gabi.lt0, r0, ifn, NULL, NULL, 0);
                    LirVReg r1 = emit_abi_get_ret1(cx, gabi);
                    LirVReg g_ptr = emit_data_addr(cx, goff - 1u);
                    emit_abi_store_pair(cx, g_ptr, r0, r1, gabi);
                } else if (goff) {
                    LirVReg g_ptr = emit_data_addr(cx, goff - 1u);
                    uint8_t gt = LT_PTR;
                    emit_call(cx, LT_VOID, 0, ifn, &g_ptr, &gt, 1);
                } else {
                    emit_call(cx, LT_VOID, 0, ifn, NULL, NULL, 0);
                }
                uint8_t et = LT_PTR;
                emit_call(cx, LT_VOID, 0, "bhop_once_end", &ko_ptr, &et, 1);
                const char *trace = trace_symbol(cx, gty);
                if (goff && trace) {
                    LirVReg args[] = {emit_data_addr(cx, goff - 1u), emit_sym_addr(cx, trace)};
                    emit_call(cx, LT_VOID, 0, "bhop_once_reach", args, (uint8_t[]){LT_PTR, LT_PTR}, 2);
                }
                lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
                cx->cur_bb = done_bb;
                break;
            }
            default: {
                char msg[96];
                snprintf(msg, sizeof msg, "unsupported KIR statement kind %u in M2", (unsigned)st->kind);
                lower_fail(cx, msg);
                break;
            }
            }
        }
        if (cx->failed) break;

        const KirTerm *kt = &kbb->term;
        uint8_t tk = intrinsic_ret ? (uint8_t)KT_RETURN : kt->kind;
        switch (tk) {
        case KT_GOTO:
            lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = kt->target };
            break;
        case KT_BRANCH: {
            LirVReg cond = lower_operand_scalar(cx, &kb->operands.items[kt->first_op]);
            if (cx->failed) break;
            lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = cond, .target = kt->target, .other = kt->other,
            };
            break;
        }
        case KT_SWITCH: {
            const KirOperand *scrut = &kb->operands.items[kt->first_op];
            LirVReg sv = lower_operand_scalar(cx, scrut);
            if (cx->failed) break;
            LirType slt = scalar_lir_type(cx->c, scrut->type);
            emit_switch_cases(cx, sv, slt, kt, NULL, kt->other);
            break;
        }
        case KT_RETURN: {
            if (cx->frec_slot != UINT32_MAX) {
                LirVReg faddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = faddr, .slot = cx->frec_slot });
                uint8_t at = LT_PTR;
                emit_call(cx, LT_VOID, 0, "bhop_frec_pop", &faddr, &at, 1);
            }
            if (export_token) {
                uint8_t ty = LT_I32;
                emit_call(cx, LT_VOID, 0, "bhop_export_leave", &export_token, &ty, 1);
            }
            LirVReg rval = 0, rval2 = 0;
            if (cx->ret_abi.kind == ABI_REG_PAIR && cx->local_slot[0] != UINT32_MAX) {
                LirVReg raddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = raddr, .slot = cx->local_slot[0] });
                emit_abi_load_pair(cx, raddr, cx->ret_abi, &rval, &rval2);
            } else if (cx->sret_slot != UINT32_MAX && cx->local_slot[0] != UINT32_MAX && !cx->param_is_ro_ptr[0]) {
                LirVReg sslot = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sslot, .slot = cx->sret_slot });
                LirVReg sptr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sptr, .a = sslot });
                LirVReg raddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = raddr, .slot = cx->local_slot[0] });
                emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = sptr, .b = raddr, .imm = cx->sret_size });
            } else if (lf->ret_ty != LT_VOID && cx->local_slot[0] != UINT32_MAX) {
                LirVReg raddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = raddr, .slot = cx->local_slot[0] });
                rval = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = lf->ret_ty, .dst = rval, .a = raddr });
            }
            lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_RET, .val = rval, .val2 = rval2 };
            break;
        }
        case KT_UNREACHABLE:
            lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_UNREACHABLE };
            break;
        default:
            lower_fail(cx, "unknown KIR terminator");
            break;
        }
    }

    cx->cur_file_id = 0;
    cx->cur_line = 0;
    cx->cur_col = 0;
    cx->tc_file_slot = UINT32_MAX;
    cx->tc_line_slot = UINT32_MAX;
    cx->tc_col_slot = UINT32_MAX;
    if (!cx->failed)
        vec_push(&cx->c->arena, &cx->lp->funcs, lf);

    /* Emit the kfrec_<N>(bhop_frec *r) cancellation cleanup helper for this function. */
    if (!cx->failed && nfrecs > 0) {
        LirFunc *ff = arena_alloc(&cx->c->arena, sizeof *ff);
        memset(ff, 0, sizeof *ff);
        ff->name = frec_fn_name;
        ff->exported = false;
        ff->ret_ty = LT_VOID;
        vec_push(&cx->c->arena, &ff->param_tys, (uint8_t)LT_PTR);
        vec_push(&cx->c->arena, &ff->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
        cx->lf = ff;
        cx->cur_bb = new_block(cx);
        LirVReg rslot = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = rslot, .slot = 0 });
        LirVReg rptr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = rptr, .a = rslot });
        for (int32_t k = (int32_t)nfrecs - 1; k >= 0; k--) {
            LirVReg flptr = new_vreg(cx), flag = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = flptr,
                                     .a = emit_add_off(cx, rptr, 32u + 16u * (uint32_t)k) });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = flag, .a = flptr });
            LirBlockId do_bb = new_block(cx), next_bb = new_block(cx);
            ff->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = flag, .target = do_bb, .other = next_bb,
            };
            cx->cur_bb = do_bb;
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = flptr, .b = emit_const(cx, LT_I8, 0) });
            LirVReg optr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = optr,
                                     .a = emit_add_off(cx, rptr, 24u + 16u * (uint32_t)k) });
            uint8_t at = LT_PTR;
            emit_call(cx, LT_VOID, 0, drop_sym_name(cx->c, frecs[k].drop_id), &optr, &at, 1);
            ff->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = next_bb };
            cx->cur_bb = next_bb;
        }
        ff->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_RET, .val = 0 };
        vec_push(&cx->c->arena, &cx->lp->funcs, ff);
    }
}

static void emit_drop_or_inline(LowerCx *cx, LirVReg addr, TypeId ty, uint32_t gid, uint32_t depth);

static void lower_drop_stmt(LowerCx *cx, const KirStmt *st)
{
    LirFunc *lf = cx->lf;
    LirBlockId skip_bb = 0;
    if (st->local) {
        LirVReg faddr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = faddr,
                                 .slot = cx->local_slot[st->local] });
        LirVReg flag = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = flag, .a = faddr });
        LirBlockId do_bb = new_block(cx);
        skip_bb = new_block(cx);
        lf->blocks.items[cx->cur_bb].term = (LirTerm){
            .kind = LTERM_BR, .val = flag, .target = do_bb, .other = skip_bb,
        };
        cx->cur_bb = do_bb;
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = faddr, .b = emit_const(cx, LT_I8, 0) });
    }
    bool is_boxed = false, is_errbox = false;
    LirVReg paddr = lower_place_addr_ex(cx, &st->place, NULL, true, &is_boxed, &is_errbox);
    if (!cx->failed) {
        uint8_t at = LT_PTR;
        if (st->rv.op == KDROP_BOX) {
            emit_call(cx, LT_VOID, 0, "bhop_box_free", &paddr, &at, 1);
        } else if (is_errbox) {
            emit_call(cx, LT_VOID, 0, "bhop_errbox_drop", &paddr, &at, 1);
        } else if (is_boxed) {
            LirVReg bp = new_vreg(cx), nz = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = bp, .a = paddr });
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                     .dst = nz, .a = bp, .b = emit_const(cx, LT_PTR, 0) });
            LirBlockId bd_bb = new_block(cx), bdone_bb = new_block(cx);
            lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = nz, .target = bd_bb, .other = bdone_bb,
            };
            cx->cur_bb = bd_bb;
            if (st->aux) {
                require_drop(cx, st->aux);
                emit_call(cx, LT_VOID, 0, drop_sym_name(cx->c, st->aux), &bp, &at, 1);
            }
            emit_call(cx, LT_VOID, 0, "bhop_box_free", &paddr, &at, 1);
            lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = bdone_bb };
            cx->cur_bb = bdone_bb;
        } else if (st->aux) {
            emit_drop_or_inline(cx, paddr, cx->kp->drops.items[st->aux].type, st->aux, 0);
        }
    }
    if (st->local) {
        lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = skip_bb };
        cx->cur_bb = skip_bb;
    }
}

static void emit_drop_parts_depth(LowerCx *cx, LirVReg addr, TypeId ty, uint32_t depth);

static bool variant_needs_drop(LowerCx *cx, TypeId enum_u, DeclId did, uint32_t vi)
{
    const Variant *v = decl_variant(cx->c, did, vi);
    for (uint32_t fi = 0; fi < v->field_count; fi++) {
        uint64_t foff = 0; TypeId fty = 0;
        if (!type_variant_field_offset(cx->c, enum_u, vi, fi, &foff, &fty)) continue;
        const Field *fp = &cx->c->prog->fields.items[v->first_field + fi];
        if (fp->indirect || u32map_lookup(&cx->kp->drop_by_type, fty))
            return true;
    }
    return false;
}

static bool can_inline_drop_glue(LowerCx *cx, uint32_t gid, uint32_t depth)
{
    if (depth >= 2) return false;
    const KirDropGlue *cdg = &cx->kp->drops.items[gid];
    if (cdg->inst != 0) return false;
    TypeId u = type_underlying(cx->c, cdg->type);
    TypeKind k = type_kind(cx->c, u);
    if (k == TY_STR || k == TY_OPTIONAL) return true;
    if (k == TY_ENUM) {
        DeclId did = type_get(cx->c, u)->a;
        Decl *d = decl_get(cx->c, did);
        if (d->base) return false;
        uint32_t ndrop = 0;
        for (uint32_t vi = 0; vi < d->count; vi++) {
            if (variant_needs_drop(cx, u, did, vi)) ndrop++;
        }
        return ndrop <= 2;
    }
    return false;
}

static void emit_drop_or_inline(LowerCx *cx, LirVReg addr, TypeId ty, uint32_t gid, uint32_t depth)
{
    if (can_inline_drop_glue(cx, gid, depth)) {
        emit_drop_parts_depth(cx, addr, ty, depth + 1);
    } else {
        require_drop(cx, gid);
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, drop_sym_name(cx->c, gid), &addr, &at, 1);
    }
}

/* Emits drop code for a value's own parts (reverse order) at `addr`. */
static void emit_drop_parts_depth(LowerCx *cx, LirVReg addr, TypeId ty, uint32_t depth)
{
    TypeId u = type_underlying(cx->c, ty);
    TypeKind k = type_kind(cx->c, u);
    if (k == TY_ANYERROR) {
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, "bhop_error_drop", &addr, &at, 1);
        return;
    }
    if (k == TY_STR) {
        LirVReg buf = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = buf, .a = emit_add_off(cx, addr, 16) });
        LirSlotId bslot = cx->lf->slots.len;
        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
        LirVReg ba = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ba, .slot = bslot });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = ba, .b = buf });
        LirVReg nz = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                 .dst = nz, .a = buf, .b = emit_const(cx, LT_PTR, 0) });
        LirBlockId rel_bb = new_block(cx), done_bb = new_block(cx);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
            .kind = LTERM_BR, .val = nz, .target = rel_bb, .other = done_bb,
        };
        cx->cur_bb = rel_bb;
        LirVReg ba2 = new_vreg(cx), bp = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ba2, .slot = bslot });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = bp, .a = ba2 });
        if (!cx->has_concurrency) {
            /* Single-threaded fast path: if buf->count > 1, decrement non-atomically;
             * only call bhop_str_release_buf on the cold rc == 1 free path. */
            LirVReg cnt = new_vreg(cx), gt1 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = cnt, .a = bp });
            LirSlotId cslot = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            LirVReg ca = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ca, .slot = cslot });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = ca, .b = cnt });
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGT,
                                     .dst = gt1, .a = cnt, .b = emit_const(cx, LT_I64, 1) });
            LirBlockId dec_bb = new_block(cx), slow_bb = new_block(cx);
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = gt1, .target = dec_bb, .other = slow_bb,
            };
            cx->cur_bb = dec_bb;
            LirVReg ba3 = new_vreg(cx), bp3 = new_vreg(cx), ca3 = new_vreg(cx), c3 = new_vreg(cx), nc3 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ba3, .slot = bslot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = bp3, .a = ba3 });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ca3, .slot = cslot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = c3, .a = ca3 });
            emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = nc3, .a = c3, .b = emit_const(cx, LT_I64, 1) });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = bp3, .b = nc3 });
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
            cx->cur_bb = slow_bb;
            LirVReg ba4 = new_vreg(cx), bp4 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ba4, .slot = bslot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = bp4, .a = ba4 });
            uint8_t at = LT_PTR;
            emit_call(cx, LT_VOID, 0, "bhop_str_release_buf", &bp4, &at, 1);
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
            cx->cur_bb = done_bb;
            return;
        }
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, "bhop_str_release_buf", &bp, &at, 1);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = done_bb;
        return;
    }
    if (k == TY_SHARED && !is_shared_wide(cx->c, u)) {
        LirVReg ptr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = addr });
        if (!cx->has_concurrency) {
            /* Single-threaded fast path: skip null & BHOP_RF_IMMORTAL, decrement non-atomically if count > 1. */
            LirSlotId pslot = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            LirVReg pa = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = pslot });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = pa, .b = ptr });
            LirVReg nz = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                     .dst = nz, .a = ptr, .b = emit_const(cx, LT_PTR, 0) });
            LirBlockId chk_bb = new_block(cx), cnt_bb = new_block(cx),
                       dec_bb = new_block(cx), slow_bb = new_block(cx), done_bb = new_block(cx);
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = nz, .target = chk_bb, .other = done_bb,
            };
            cx->cur_bb = chk_bb;
            LirVReg pa2 = new_vreg(cx), p2 = new_vreg(cx), fa = new_vreg(cx), fl = new_vreg(cx),
                    imm_b = new_vreg(cx), is_mut = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa2, .slot = pslot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = p2, .a = pa2 });
            emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_PTR, .dst = fa, .a = p2, .b = emit_const(cx, LT_I64, 16) });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = fl, .a = fa });
            emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I32, .dst = imm_b, .a = fl, .b = emit_const(cx, LT_I32, 1) });
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I32, .cond = LC_EQ,
                                     .dst = is_mut, .a = imm_b, .b = emit_const(cx, LT_I32, 0) });
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = is_mut, .target = cnt_bb, .other = done_bb,
            };
            cx->cur_bb = cnt_bb;
            LirVReg pa3 = new_vreg(cx), p3 = new_vreg(cx), ca = new_vreg(cx), cnt = new_vreg(cx), gt1 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa3, .slot = pslot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = p3, .a = pa3 });
            emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_PTR, .dst = ca, .a = p3, .b = emit_const(cx, LT_I64, 32) });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = cnt, .a = ca });
            LirSlotId cslot = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
            LirVReg csa = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = csa, .slot = cslot });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = csa, .b = cnt });
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGT,
                                     .dst = gt1, .a = cnt, .b = emit_const(cx, LT_I64, 1) });
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = gt1, .target = dec_bb, .other = slow_bb,
            };
            cx->cur_bb = dec_bb;
            LirVReg pa4 = new_vreg(cx), p4 = new_vreg(cx), ca4 = new_vreg(cx),
                    csa4 = new_vreg(cx), c4 = new_vreg(cx), nc4 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa4, .slot = pslot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = p4, .a = pa4 });
            emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_PTR, .dst = ca4, .a = p4, .b = emit_const(cx, LT_I64, 32) });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = csa4, .slot = cslot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = c4, .a = csa4 });
            emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = nc4, .a = c4, .b = emit_const(cx, LT_I64, 1) });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = ca4, .b = nc4 });
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
            cx->cur_bb = slow_bb;
            LirVReg pa5 = new_vreg(cx), p5 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa5, .slot = pslot });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = p5, .a = pa5 });
            uint8_t at = LT_PTR;
            emit_call(cx, LT_VOID, 0, "bhop_ref_release", &p5, &at, 1);
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
            cx->cur_bb = done_bb;
            return;
        }
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, "bhop_ref_release", &ptr, &at, 1);
        return;
    }
    if (k == TY_ONCE_FN || (k == TY_SHARED && is_shared_wide(cx->c, u))) {
        uint64_t roff = (k == TY_SHARED && type_kind(cx->c, type_elem(cx->c, u)) == TY_DYN) ? 0u : 8u;
        LirVReg ptr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = emit_add_off(cx, addr, roff) });
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, "bhop_ref_release", &ptr, &at, 1);
        return;
    }
    if (k == TY_PAYLOAD) {
        const Type *ty_p = type_get(cx->c, u);
        const Variant *v = decl_variant(cx->c, ty_p->a, (uint32_t)ty_p->n);
        for (int32_t fi = (int32_t)v->field_count - 1; fi >= 0; fi--) {
            uint64_t foff = 0; TypeId fty = 0;
            if (!type_variant_field_offset(cx->c, u, 0, (uint32_t)fi, &foff, &fty)) continue;
            const Field *fp = &cx->c->prog->fields.items[v->first_field + fi];
            uint32_t gid = u32map_lookup(&cx->kp->drop_by_type, fty);
            if (fp->indirect) {
                LirVReg slot_p = emit_add_off(cx, addr, foff);
                LirVReg bp = new_vreg(cx), nz = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = bp, .a = slot_p });
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                         .dst = nz, .a = bp, .b = emit_const(cx, LT_PTR, 0) });
                LirBlockId bd_bb = new_block(cx), bdone_bb = new_block(cx);
                cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                    .kind = LTERM_BR, .val = nz, .target = bd_bb, .other = bdone_bb,
                };
                cx->cur_bb = bd_bb;
                if (gid) emit_drop_or_inline(cx, bp, fty, gid, depth);
                uint8_t at = LT_PTR;
                emit_call(cx, LT_VOID, 0, "bhop_box_free", &slot_p, &at, 1);
                cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = bdone_bb };
                cx->cur_bb = bdone_bb;
            } else if (gid) {
                emit_drop_or_inline(cx, emit_add_off(cx, addr, foff), fty, gid, depth);
            } else {
                emit_drop_parts_depth(cx, emit_add_off(cx, addr, foff), fty, depth);
            }
        }
        return;
    }
    if (k == TY_STRUCT) {
        Decl *d = decl_get(cx->c, type_get(cx->c, u)->a);
        uint32_t saved_file = cx->cur_file_id, saved_line = cx->cur_line, saved_col = cx->cur_col;
        if (d->node && d->file < cx->c->asts.len && cx->c->asts.items[d->file])
            set_debug_span(cx, ast_span(cx->c->asts.items[d->file], d->node));
        for (int32_t i = (int32_t)d->count - 1; i >= 0; i--) {
            uint64_t off = 0; TypeId fty = 0;
            if (!type_struct_field_offset(cx->c, u, (uint32_t)i, &off, &fty)) continue;
            uint32_t gid = u32map_lookup(&cx->kp->drop_by_type, fty);
            if (gid) {
                emit_drop_or_inline(cx, emit_add_off(cx, addr, off), fty, gid, depth);
            } else {
                emit_drop_parts_depth(cx, emit_add_off(cx, addr, off), fty, depth);
            }
        }
        cx->cur_file_id = saved_file;
        cx->cur_line = saved_line;
        cx->cur_col = saved_col;
        return;
    }
    if (k == TY_TUPLE) {
        uint32_t n = type_list_len(cx->c, u);
        for (int32_t i = (int32_t)n - 1; i >= 0; i--) {
            uint64_t off = 0; TypeId ety = 0;
            if (!type_tuple_elem_offset(cx->c, u, (uint32_t)i, &off, &ety)) continue;
            uint32_t gid = u32map_lookup(&cx->kp->drop_by_type, ety);
            if (gid) {
                emit_drop_or_inline(cx, emit_add_off(cx, addr, off), ety, gid, depth);
            } else {
                emit_drop_parts_depth(cx, emit_add_off(cx, addr, off), ety, depth);
            }
        }
        return;
    }
    if (k == TY_OPTIONAL) {
        TypeId inner = type_elem(cx->c, u);
        uint32_t gid = u32map_lookup(&cx->kp->drop_by_type, inner);
        if (!gid && type_kind(cx->c, type_underlying(cx->c, inner)) != TY_STR &&
            type_kind(cx->c, type_underlying(cx->c, inner)) != TY_SHARED)
            return;
        if (type_opt_niche(cx->c, u)) {
            LirVReg ptr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ptr, .a = addr });
            LirVReg nz = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                     .dst = nz, .a = ptr, .b = emit_const(cx, LT_PTR, 0) });
            LirBlockId some_bb = new_block(cx), done_bb = new_block(cx);
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = nz, .target = some_bb, .other = done_bb,
            };
            cx->cur_bb = some_bb;
            if (gid) {
                emit_drop_or_inline(cx, addr, inner, gid, depth);
            } else {
                emit_drop_parts_depth(cx, addr, inner, depth);
            }
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
            cx->cur_bb = done_bb;
            return;
        }
        uint64_t voff = 0;
        if (!type_opt_layout(cx->c, u, &voff)) return;
        LirVReg tag = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = tag, .a = addr });
        LirBlockId some_bb = new_block(cx), done_bb = new_block(cx);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
            .kind = LTERM_BR, .val = tag, .target = some_bb, .other = done_bb,
        };
        cx->cur_bb = some_bb;
        LirVReg va = emit_add_off(cx, addr, voff);
        if (gid) {
            emit_drop_or_inline(cx, va, inner, gid, depth);
        } else {
            emit_drop_parts_depth(cx, va, inner, depth);
        }
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = done_bb;
        return;
    }
    if (k == TY_ERRUNION) {
        uint64_t poff = 0;
        if (!type_err_layout(cx->c, u, &poff)) return;
        TypeId vty = type_elem(cx->c, u), ety = type_err(cx->c, u);
        bool boxed_err = type_error_boxed(cx->c, ety);
        uint32_t vgid = u32map_lookup(&cx->kp->drop_by_type, vty);
        uint32_t egid = boxed_err ? 0 : u32map_lookup(&cx->kp->drop_by_type, ety);
        if (!vgid && !egid && !boxed_err) return;
        LirVReg is_err = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = is_err, .a = addr });
        LirBlockId err_bb = new_block(cx), ok_bb = new_block(cx), done_bb = new_block(cx);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
            .kind = LTERM_BR, .val = is_err, .target = err_bb, .other = ok_bb,
        };
        LirVReg pa = emit_add_off(cx, addr, poff);
        uint8_t at = LT_PTR;
        cx->cur_bb = err_bb;
        if (boxed_err) emit_call(cx, LT_VOID, 0, "bhop_errbox_drop", &pa, &at, 1);
        else if (egid) emit_drop_or_inline(cx, pa, ety, egid, depth);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = ok_bb;
        if (vgid) emit_drop_or_inline(cx, pa, vty, vgid, depth);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = done_bb;
        return;
    }
    if (k == TY_ARRAY) {
        TypeId ety = type_elem(cx->c, u);
        uint32_t gid = u32map_lookup(&cx->kp->drop_by_type, ety);
        uint64_t n = type_get(cx->c, u)->n;
        uint64_t esz = 0, eal = 1;
        if (!gid || n == 0 || !type_layout(cx->c, ety, &esz, &eal)) return;
        require_drop(cx, gid);
        LirSlotId idx_slot = cx->lf->slots.len;
        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
        LirVReg islot = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = islot, .slot = idx_slot });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = islot, .b = emit_const(cx, LT_I64, n) });
        LirBlockId hdr_bb = new_block(cx), body_bb = new_block(cx), done_bb = new_block(cx);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = hdr_bb };
        cx->cur_bb = hdr_bb;
        LirVReg cur = new_vreg(cx), gt = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = cur, .a = islot });
        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGT,
                                 .dst = gt, .a = cur, .b = emit_const(cx, LT_I64, 0) });
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
            .kind = LTERM_BR, .val = gt, .target = body_bb, .other = done_bb,
        };
        cx->cur_bb = body_bb;
        LirVReg nxt = new_vreg(cx), boff = new_vreg(cx), ea = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = nxt, .a = cur, .b = emit_const(cx, LT_I64, 1) });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = islot, .b = nxt });
        emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = boff, .a = nxt, .b = emit_const(cx, LT_I64, esz) });
        emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = ea, .a = addr, .b = boff });
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, drop_sym_name(cx->c, gid), &ea, &at, 1);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = hdr_bb };
        cx->cur_bb = done_bb;
        return;
    }
    if (k == TY_ENUM) {
        DeclId did = type_get(cx->c, u)->a;
        Decl *d = decl_get(cx->c, did);
        TypeId tag_ty = 0; uint64_t poff = 0;
        if (d->base || !type_enum_layout(cx->c, u, &tag_ty, &poff)) return;
        LirType tlt = scalar_lir_type(cx->c, tag_ty);
        LirVReg tag = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)tlt, .dst = tag, .a = addr });
        LirBlockId done_bb = new_block(cx);
        for (uint32_t vi = 0; vi < d->count; vi++) {
            if (!variant_needs_drop(cx, u, did, vi)) continue;
            const Variant *v = decl_variant(cx->c, did, vi);
            LirVReg eq = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)tlt, .cond = LC_EQ,
                                     .dst = eq, .a = tag, .b = emit_const(cx, tlt, vi) });
            LirBlockId hit_bb = new_block(cx), next_bb = new_block(cx);
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                .kind = LTERM_BR, .val = eq, .target = hit_bb, .other = next_bb,
            };
            cx->cur_bb = hit_bb;
            for (int32_t fi = (int32_t)v->field_count - 1; fi >= 0; fi--) {
                uint64_t foff = 0; TypeId fty = 0;
                if (!type_variant_field_offset(cx->c, u, vi, (uint32_t)fi, &foff, &fty)) continue;
                const Field *fp = &cx->c->prog->fields.items[v->first_field + (uint32_t)fi];
                uint32_t gid = u32map_lookup(&cx->kp->drop_by_type, fty);
                LirVReg fa = emit_add_off(cx, addr, poff + foff);
                uint8_t at = LT_PTR;
                if (fp->indirect) {
                    LirVReg bp = new_vreg(cx), nz = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = bp, .a = fa });
                    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_NE,
                                             .dst = nz, .a = bp, .b = emit_const(cx, LT_PTR, 0) });
                    LirBlockId bdrop_bb = new_block(cx), bdone_bb = new_block(cx);
                    cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
                        .kind = LTERM_BR, .val = nz, .target = bdrop_bb, .other = bdone_bb,
                    };
                    cx->cur_bb = bdrop_bb;
                    if (gid) {
                        emit_drop_or_inline(cx, bp, fty, gid, depth);
                    }
                    emit_call(cx, LT_VOID, 0, "bhop_box_free", &fa, &at, 1);
                    cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = bdone_bb };
                    cx->cur_bb = bdone_bb;
                } else if (gid) {
                    emit_drop_or_inline(cx, fa, fty, gid, depth);
                }
            }
            cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
            cx->cur_bb = next_bb;
        }
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = done_bb;
        return;
    }
}

static void emit_drop_parts(LowerCx *cx, LirVReg addr, TypeId ty)
{
    emit_drop_parts_depth(cx, addr, ty, 0);
}

/* Native counterparts of the C backend's shared-reference visitors. Only
 * owned storage is walked. The runtime deals with cycles between shared
 * objects and the different rules for immortal and leak-report walks. */
static LirVReg trace_load(LowerCx *cx, LirVReg addr, LirType ty)
{
    LirVReg r = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = ty, .dst = r, .a = addr });
    return r;
}

static void trace_jump(LowerCx *cx, LirBlockId to)
{
    cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = to };
}

/* Continue in the nonzero branch, returning the block after the visit. */
static LirBlockId trace_if(LowerCx *cx, LirVReg test)
{
    LirBlockId visit = new_block(cx), done = new_block(cx);
    cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){
        .kind = LTERM_BR, .val = test, .target = visit, .other = done };
    cx->cur_bb = visit;
    return done;
}

static LirVReg trace_nonnull(LowerCx *cx, LirVReg p)
{
    LirVReg test = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR,
                             .cond = LC_NE, .dst = test, .a = p, .b = emit_const(cx, LT_PTR, 0) });
    return test;
}

static void trace_child(LowerCx *cx, LirVReg addr, TypeId ty, uint64_t off, bool indirect, LirVReg visitor)
{
    const char *fn = trace_symbol(cx, ty);
    if (!fn) return;
    LirVReg p = emit_add_off(cx, addr, off);
    LirBlockId done = 0;
    if (indirect) {
        p = trace_load(cx, p, LT_PTR);
        done = trace_if(cx, trace_nonnull(cx, p));
    }
    emit_call(cx, LT_VOID, 0, fn, (LirVReg[]){p, visitor}, (uint8_t[]){LT_PTR, LT_PTR}, 2);
    if (indirect) {
        trace_jump(cx, done);
        cx->cur_bb = done;
    }
}

static void trace_elements(LowerCx *cx, LirVReg base, LirVReg count, TypeId elem, LirVReg visitor)
{
    uint64_t size, align;
    const char *fn = trace_symbol(cx, elem);
    if (!fn) return;
    if (!type_layout(cx->c, elem, &size, &align)) {
        lower_fail(cx, "shared-reference element layout");
        return;
    }
    LirVReg args[] = { base, count, emit_const(cx, LT_I64, size), emit_sym_addr(cx, fn), visitor };
    uint8_t tys[] = { LT_PTR, LT_I64, LT_I64, LT_PTR, LT_PTR };
    emit_call(cx, LT_VOID, 0, "bhop_trace_elements", args, tys, 5);
}

static void trace_fields(LowerCx *cx, TypeId ty, uint32_t vi, LirVReg addr, LirVReg visitor)
{
    Compiler *c = cx->c;
    Variant *v = decl_variant(c, type_get(c, ty)->a, vi);
    for (unsigned i = 0; i < v->field_count; i++) {
        uint64_t off;
        TypeId field;
        if (!type_variant_field_offset(c, ty, vi, i, &off, &field)) {
            lower_fail(cx, "shared-reference variant layout");
            return;
        }
        trace_child(cx, addr, field, off, c->prog->fields.items[v->first_field + i].indirect, visitor);
    }
}

static void emit_trace_body(LowerCx *cx, TypeId ty, LirVReg addr, LirVReg visitor)
{
    Compiler *c = cx->c;
    TypeKind kind = type_kind(c, ty);
    if (kind == TY_SHARED || kind == TY_ONCE_FN) {
        bool env = kind == TY_ONCE_FN || type_kind(c, type_underlying(c, type_elem(c, ty))) == TY_FN;
        LirVReg p = trace_load(cx, emit_add_off(cx, addr, env ? 8 : 0), LT_PTR);
        LirBlockId done = trace_if(cx, trace_nonnull(cx, p));
        emit_call_indirect(cx, LT_VOID, 0, trace_load(cx, visitor, LT_PTR),
                           (LirVReg[]){visitor, p}, (uint8_t[]){LT_PTR, LT_PTR}, 2);
        trace_jump(cx, done);
        cx->cur_bb = done;
    } else if (kind == TY_STRUCT || kind == TY_TUPLE) {
        KirTraceContainer container = kir_trace_container(c, ty);
        if (container == KTRACE_LIST || container == KTRACE_MAP) {
            TypeId elem = type_elem(c, decl_field(c, type_decl(c, ty), 0)->type);
            if (container == KTRACE_MAP) trace_child(cx, addr, elem, 0, true, visitor);
            else {
                uint64_t off;
                TypeId len;
                if (!type_struct_field_offset(c, ty, 1, &off, &len)) {
                    lower_fail(cx, "shared-reference list layout");
                    return;
                }
                LirVReg base = trace_load(cx, addr, LT_PTR);
                trace_elements(cx, base, trace_load(cx, emit_add_off(cx, addr, off), LT_I64), elem, visitor);
            }
            return;
        }
        unsigned n = kind == TY_TUPLE ? type_list_len(c, ty) : decl_get(c, type_decl(c, ty))->count;
        for (unsigned i = 0; i < n; i++) {
            uint64_t off;
            TypeId field;
            bool ok = kind == TY_TUPLE ? type_tuple_elem_offset(c, ty, i, &off, &field)
                                       : type_struct_field_offset(c, ty, i, &off, &field);
            if (!ok) { lower_fail(cx, "shared-reference field layout"); return; }
            trace_child(cx, addr, field, off, false, visitor);
        }
    } else if (kind == TY_ARRAY) {
        trace_elements(cx, addr, emit_const(cx, LT_I64, type_get(c, ty)->n), type_elem(c, ty), visitor);
    } else if (kind == TY_PAYLOAD) {
        trace_fields(cx, ty, type_get(c, ty)->n, addr, visitor);
    } else if (kind == TY_ENUM) {
        TypeId tag_ty;
        uint64_t off;
        if (!type_enum_layout(c, ty, &tag_ty, &off)) { lower_fail(cx, "shared-reference enum layout"); return; }
        LirType lt = scalar_lir_type(c, tag_ty);
        LirVReg tag = trace_load(cx, addr, lt), payload = emit_add_off(cx, addr, off);
        unsigned n = decl_get(c, type_decl(c, ty))->count;
        LirBlockId done = new_block(cx);
        for (unsigned vi = 0; vi < n; vi++) {
            if (!decl_variant(c, type_decl(c, ty), vi)->payload) continue;
            LirVReg hit = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = lt, .cond = LC_EQ,
                                    .dst = hit, .a = tag, .b = emit_const(cx, lt, vi) });
            LirBlockId next = trace_if(cx, hit);
            trace_fields(cx, ty, vi, payload, visitor);
            trace_jump(cx, done);
            cx->cur_bb = next;
        }
        trace_jump(cx, done);
        cx->cur_bb = done;
    } else if (kind == TY_OPTIONAL) {
        uint64_t off;
        if (!type_opt_layout(c, ty, &off)) { lower_fail(cx, "shared-reference optional layout"); return; }
        LirBlockId done = trace_if(cx, trace_load(cx, addr, LT_I8));
        trace_child(cx, addr, type_elem(c, ty), off, false, visitor);
        trace_jump(cx, done);
        cx->cur_bb = done;
    } else if (kind == TY_ERRUNION) {
        uint64_t off;
        if (!type_err_layout(c, ty, &off)) { lower_fail(cx, "shared-reference error layout"); return; }
        LirBlockId done = new_block(cx), ok = trace_if(cx, trace_load(cx, addr, LT_I8));
        TypeId err = type_err(c, ty);
        trace_child(cx, addr, err, off, type_error_boxed(c, err), visitor);
        trace_jump(cx, done);
        cx->cur_bb = ok;
        trace_child(cx, addr, type_elem(c, ty), off, false, visitor);
        trace_jump(cx, done);
        cx->cur_bb = done;
    }
}

static void emit_trace_glue(LowerCx *cx, uint32_t id)
{
    TypeId ty = type_underlying(cx->c, cx->kp->drops.items[id].type);
    LirFunc *lf = arena_alloc(&cx->c->arena, sizeof *lf);
    lf->name = cx->trace_names[id];
    lf->ret_ty = LT_VOID;
    cx->lf = lf;
    cx->cur_bb = new_block(cx);
    LirVReg args[2];
    for (unsigned i = 0; i < 2; i++) {
        vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)LT_PTR);
        vec_push(&cx->c->arena, &lf->slots, ((LirSlot){.size = 8, .align = 8}));
        LirVReg slot = new_vreg(cx);
        emit_inst(cx, (LirInst){.op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = slot, .slot = i});
        args[i] = trace_load(cx, slot, LT_PTR);
    }
    if (type_opt_niche(cx->c, ty)) ty = type_underlying(cx->c, type_elem(cx->c, ty));
    emit_trace_body(cx, ty, args[0], args[1]);
    lf->blocks.items[cx->cur_bb].term = (LirTerm){.kind = LTERM_RET};
    vec_push(&cx->c->arena, &cx->lp->funcs, lf);
}

static void emit_drop_glue(LowerCx *cx, uint32_t drop_id)
{
    const KirDropGlue *dg = &cx->kp->drops.items[drop_id];
    LirFunc *lf = arena_alloc(&cx->c->arena, sizeof *lf);
    memset(lf, 0, sizeof *lf);
    lf->name = drop_sym_name(cx->c, drop_id);
    lf->exported = false;
    lf->ret_ty = LT_VOID;
    vec_push(&cx->c->arena, &lf->param_tys, (uint8_t)LT_PTR);
    vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
    cx->lf = lf;
    cx->cur_bb = new_block(cx);

    LirVReg pslot = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pslot, .slot = 0 });
    LirVReg p = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = p, .a = pslot });

    if (dg->inst) {
        require_inst(cx, dg->inst);
        if (cx->has_concurrency)
            emit_call(cx, LT_VOID, 0, "bhop_cleanup_enter_fn", NULL, NULL, 0);
        uint8_t at = LT_PTR;
        emit_call(cx, LT_VOID, 0, inst_sym_name(cx->c, cx->kp, dg->inst), &p, &at, 1);
        if (cx->has_concurrency)
            emit_call(cx, LT_VOID, 0, "bhop_cleanup_leave_fn", NULL, NULL, 0);
    }
    emit_drop_parts(cx, p, dg->type);
    lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_RET, .val = 0 };
    vec_push(&cx->c->arena, &cx->lp->funcs, lf);
}

static const KirBody *find_body(const KirProgram *kp, InstId inst)
{
    for (uint32_t i = 0; i < kp->bodies.len; i++) {
        if (kp->bodies.items[i]->inst == inst)
            return kp->bodies.items[i];
    }
    return NULL;
}

static void emit_kee_main_wrapper(LowerCx *cx)
{
    if (!cx->kp->main)
        return;
    const KirBody *main_body = find_body(cx->kp, cx->kp->main);
    if (!main_body)
        return;
    LirFunc *lf = arena_alloc(&cx->c->arena, sizeof *lf);
    memset(lf, 0, sizeof *lf);
    lf->name = "bhop_main";
    lf->exported = true;
    lf->ret_ty = LT_I32;
    cx->lf = lf;
    cx->cur_bb = new_block(cx);

    TypeId main_ret_ty = main_body->locals.items[0].type;
    LirType main_rt = scalar_lir_type(cx->c, main_ret_ty);
    const char *callee = inst_sym_name(cx->c, cx->kp, cx->kp->main);
    if (main_rt == LT_I32) {
        LirVReg r = new_vreg(cx);
        emit_call(cx, LT_I32, r, callee, NULL, NULL, 0);
        lf->blocks.items[0].term = (LirTerm){ .kind = LTERM_RET, .val = r };
    } else if (main_rt == LT_VOID) {
        AbiClass mabi = abi_classify_ret(cx->c, main_ret_ty);
        if (mabi.kind == ABI_REG_PAIR || mabi.kind == ABI_INDIRECT) {
            LirSlotId rsid = lf->slots.len;
            vec_push(&cx->c->arena, &lf->slots, ((LirSlot){ .size = (uint32_t)mabi.size, .align = (uint32_t)(mabi.align < 8 ? 8 : mabi.align), .offset = 0 }));
            LirVReg rptr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = rptr, .slot = rsid });
            if (mabi.kind == ABI_REG_PAIR) {
                LirVReg r0 = new_vreg(cx);
                emit_call(cx, mabi.lt0, r0, callee, NULL, NULL, 0);
                LirVReg r1 = emit_abi_get_ret1(cx, mabi);
                emit_abi_store_pair(cx, rptr, r0, r1, mabi);
            } else {
                uint8_t at = LT_PTR;
                emit_call(cx, LT_VOID, 0, callee, &rptr, &at, 1);
            }
            if (type_kind(cx->c, type_underlying(cx->c, main_ret_ty)) == TY_ERRUNION) {
                uint64_t off;
                if (!type_err_layout(cx->c, main_ret_ty, &off)) {
                    lower_fail(cx, "main error result layout");
                    return;
                }
                TypeId et = type_err(cx->c, main_ret_ty);
                LirVReg payload = emit_add_off(cx, rptr, off);
                LirVReg err = trace_load(cx, rptr, LT_I8);
                LirBlockId report = new_block(cx), success = new_block(cx);
                lf->blocks.items[0].term = (LirTerm){ .kind = LTERM_BR, .val = err,
                                                      .target = report, .other = success };
                cx->cur_bb = report;
                LirVReg value = type_error_boxed(cx->c, et) ? trace_load(cx, payload, LT_PTR) : payload;
                LirVReg trace = trace_load(cx, emit_add_off(cx, rptr, 4), LT_I32);
                if (et == TY_ANYERROR) {
                    LirVReg args[] = { value, trace };
                    uint8_t tys[] = { LT_PTR, LT_I32 };
                    emit_call(cx, LT_VOID, 0, "bhop_main_error", args, tys, 2);
                } else {
                    const char *fmt = cx->kp->main_error_fmt ? get_or_emit_fmt(cx, cx->kp->main_error_fmt)
                                                            : get_or_emit_type_fmt(cx, et);
                    LirVReg args[] = { value, emit_sym_addr(cx, fmt), trace };
                    uint8_t tys[] = { LT_PTR, LT_PTR, LT_I32 };
                    emit_call(cx, LT_VOID, 0, "bhop_main_error_fmt", args, tys, 3);
                }
                lf->blocks.items[report].term = (LirTerm){ .kind = LTERM_RET,
                                                          .val = emit_const(cx, LT_I32, 1) };
                cx->cur_bb = success;
                LirVReg status = type_elem(cx->c, main_ret_ty) == TY_I32
                                 ? trace_load(cx, payload, LT_I32) : emit_const(cx, LT_I32, 0);
                lf->blocks.items[success].term = (LirTerm){ .kind = LTERM_RET, .val = status };
            } else {
                LirVReg zero = emit_const(cx, LT_I32, 0);
                lf->blocks.items[0].term = (LirTerm){ .kind = LTERM_RET, .val = zero };
            }
        } else {
            emit_call(cx, LT_VOID, 0, callee, NULL, NULL, 0);
            LirVReg zero = emit_const(cx, LT_I32, 0);
            lf->blocks.items[0].term = (LirTerm){ .kind = LTERM_RET, .val = zero };
        }
    } else {
        lower_fail(cx, "main() returning unsupported type");
        return;
    }
    vec_push(&cx->c->arena, &cx->lp->funcs, lf);
}

/* Recover the length of a slice constructed in this block. Cross only
 * copies and slice constructions into plain locals: a call, indirect write,
 * or control-flow boundary ends the proof. Only the length is propagated. */
static bool known_slice_length(Compiler *c, const KirBody *kb, const KirBlock *bb,
                               uint32_t before, const KirOperand *arg, uint64_t *length)
{
    if (type_kind(c, type_underlying(c, arg->type)) != TY_SLICE) return false;
    while (before && (arg->kind == KO_COPY || arg->kind == KO_MOVE) &&
           arg->place.base_kind == KB_LOCAL && !arg->place.nproj) {
        const KirStmt *st = &bb->stmts.items[--before];
        if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj ||
            kb->locals.items[st->place.base].by_ref || kb->locals.items[st->place.base].by_pointer ||
            type_kind(c, type_underlying(c, st->place.type)) != TY_SLICE ||
            (st->rv.kind != KR_SLICE && st->rv.kind != KR_USE)) return false;
        if (st->place.base != arg->place.base) continue;
        const KirOperand *ops = kb->operands.items + st->rv.first_op;
        if (st->rv.kind == KR_USE && st->rv.nops == 1) { arg = ops; continue; }
        if (st->rv.kind != KR_SLICE || st->rv.nops != 2 ||
            ops[0].kind != KO_CONST || ops[1].kind != KO_CONST) return false;
        const ConstValue *lo = &kb->consts.items[ops[0].konst], *hi = &kb->consts.items[ops[1].konst];
        if (lo->kind != CV_INT || hi->kind != CV_INT) return false;
        uint64_t start = const_to_u64(lo), end = const_to_u64(hi);
        if (end < start) return false;
        *length = end - start;
        return true;
    }
    return false;
}

/* Keep all task-local initializers together so a task can copy the entire
 * image once. Data relocations in that image are resolved by the linker. */
static void allocate_globals(LowerCx *cx, bool task_local)
{
    Compiler *c = cx->c;
    const KirProgram *kp = cx->kp;
    for (uint32_t gi = 0; gi < kp->globals.len; gi++) {
        DeclId gd = kp->globals.items[gi];
        const Decl *decl = decl_get(c, gd);
        if ((decl->kind == DK_TASK_LOCAL) != task_local) continue;
        TypeId gty = decl->type;
        uint64_t gsz = 0, gal = 1;
        if (!type_layout(c, gty, &gsz, &gal) || gsz == 0)
            continue;
        if (task_local && gal > cx->task_local_align) cx->task_local_align = (uint32_t)gal;
        add_data_align(cx, (uint32_t)(gal < 8 ? 8 : gal));
        uint32_t off = cx->lp->data.len;
        for (uint64_t b = 0; b < gsz; b++)
            vec_push(&c->arena, &cx->lp->data, 0);
        if (gi < kp->global_init.len)
            write_const_into_data(cx, off, gty, &kp->global_init.items[gi]);
        u32map_put(&c->arena, &cx->global_off, gd, off + 1u);
    }
}

LirProgram *lir_lower_program(Compiler *c, const KirProgram *kp, const TargetSpec *tgt)
{
    LirProgram *lp = arena_alloc(&c->arena, sizeof *lp);
    memset(lp, 0, sizeof *lp);
    LowerCx cx = {
        .target = tgt, .c = c, .kp = kp, .lp = lp,
        .tc_file_slot = UINT32_MAX, .tc_line_slot = UINT32_MAX, .tc_col_slot = UINT32_MAX,
    };

    cx.trace_query = (KirTraceQuery){.c = c, .kp = kp};
    cx.trace_names = arena_alloc(&c->arena, (kp->drops.len + 1) * sizeof *cx.trace_names);
    cx.seen_inst = arena_alloc(&c->arena, (kp->instances.len + 1) * sizeof *cx.seen_inst);
    memset(cx.seen_inst, 0, (kp->instances.len + 1) * sizeof *cx.seen_inst);
    cx.need_drop = arena_alloc(&c->arena, (kp->drops.len + 1) * sizeof *cx.need_drop);
    memset(cx.need_drop, 0, (kp->drops.len + 1) * sizeof *cx.need_drop);

    /* Detect whether this program uses structured concurrency (spawn/scope/select);
     * sequential programs never unwind bhop_frec cancellation frames. */
    for (uint32_t i = 0; i < kp->bodies.len && !cx.has_concurrency; i++) {
        const KirBody *kb = kp->bodies.items[i];
        for (uint32_t bi = 0; bi < kb->blocks.len && !cx.has_concurrency; bi++) {
            const KirBlock *bb = &kb->blocks.items[bi];
            for (uint32_t si = 0; si < bb->stmts.len; si++) {
                const KirStmt *st = &bb->stmts.items[si];
                if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL && (st->rv.flags & KRF_SPAWN)) {
                    cx.has_concurrency = true;
                    break;
                }
                if (st->kind == KS_RUNTIME) {
                    const char *rn = sym_text(&c->names, st->format);
                    if (!strcmp(rn, "bhop_task_scope_begin") || !strcmp(rn, "bhop_task_select")) {
                        cx.has_concurrency = true;
                        break;
                    }
                }
            }
        }
    }

    /* Transitive cancellation-point reachability over the call graph:
     * only functions that can reach a blocking/runtime/extern/dynamic call need bhop_frec! */
    if (cx.has_concurrency) {
        cx.inst_can_cancel = arena_alloc(&c->arena, (kp->instances.len + 1) * sizeof *cx.inst_can_cancel);
        memset(cx.inst_can_cancel, 0, (kp->instances.len + 1) * sizeof *cx.inst_can_cancel);
        for (uint32_t i = 0; i < kp->bodies.len; i++) {
            const KirBody *kb = kp->bodies.items[i];
            for (uint32_t bi = 0; bi < kb->blocks.len && !cx.inst_can_cancel[kb->inst]; bi++) {
                const KirBlock *bb = &kb->blocks.items[bi];
                for (uint32_t si = 0; si < bb->stmts.len; si++) {
                    const KirStmt *st = &bb->stmts.items[si];
                    if (st->kind == KS_RUNTIME) {
                        cx.inst_can_cancel[kb->inst] = true;
                        break;
                    }
                    if (st->kind == KS_ASSIGN && st->rv.kind == KR_DYN_CALL) {
                        cx.inst_can_cancel[kb->inst] = true;
                        break;
                    }
                    if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL && st->rv.nops > 0) {
                        const KirOperand *fn_op = &kb->operands.items[st->rv.first_op];
                        if (fn_op->kind != KO_FN || !find_body(kp, fn_op->inst)) {
                            cx.inst_can_cancel[kb->inst] = true;
                            break;
                        }
                    }
                }
            }
        }
        for (int iter = 0; iter < 64; iter++) {
            bool changed = false;
            for (uint32_t i = 0; i < kp->bodies.len; i++) {
                const KirBody *kb = kp->bodies.items[i];
                if (cx.inst_can_cancel[kb->inst]) continue;
                for (uint32_t bi = 0; bi < kb->blocks.len && !cx.inst_can_cancel[kb->inst]; bi++) {
                    const KirBlock *bb = &kb->blocks.items[bi];
                    for (uint32_t si = 0; si < bb->stmts.len; si++) {
                        const KirStmt *st = &bb->stmts.items[si];
                        if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL && st->rv.nops > 0) {
                            const KirOperand *fn_op = &kb->operands.items[st->rv.first_op];
                            if (fn_op->kind == KO_FN && cx.inst_can_cancel[fn_op->inst]) {
                                cx.inst_can_cancel[kb->inst] = true;
                                changed = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (!changed) break;
        }
    }

    /* Whole-program KIR summary pass (zero-serialization LTO):
     * 1) inst_call_cnt: direct call-site count per InstId (UINT32_MAX if externally reachable
     *    or address-taken) for zero-bloat single-caller inlining.
     * 2) inst_is_readonly: greatest-fixed-point memory-readonly analysis over the KIR call graph
     *    so DomLoad, LICM, and Pass 5 CSE preserve cached loads across readonly calls. */
    cx.inst_call_cnt = arena_alloc(&c->arena, (kp->instances.len + 1) * sizeof *cx.inst_call_cnt);
    memset(cx.inst_call_cnt, 0, (kp->instances.len + 1) * sizeof *cx.inst_call_cnt);
    cx.inst_is_readonly = arena_alloc(&c->arena, (kp->instances.len + 1) * sizeof *cx.inst_is_readonly);
    memset(cx.inst_is_readonly, 0, (kp->instances.len + 1) * sizeof *cx.inst_is_readonly);
    cx.inst_is_argmemonly = arena_alloc(&c->arena, (kp->instances.len + 1) * sizeof *cx.inst_is_argmemonly);
    memset(cx.inst_is_argmemonly, 0, (kp->instances.len + 1) * sizeof *cx.inst_is_argmemonly);
    cx.inst_is_argshallow = arena_alloc(&c->arena, (kp->instances.len + 1) * sizeof *cx.inst_is_argshallow);
    memset(cx.inst_is_argshallow, 0, (kp->instances.len + 1) * sizeof *cx.inst_is_argshallow);
    cx.ipcp_state = arena_alloc(&c->arena, ((size_t)kp->instances.len + 1u) * 8u * sizeof *cx.ipcp_state);
    memset(cx.ipcp_state, 0, ((size_t)kp->instances.len + 1u) * 8u * sizeof *cx.ipcp_state);
    cx.ipcp_val = arena_alloc(&c->arena, ((size_t)kp->instances.len + 1u) * 8u * sizeof *cx.ipcp_val);
    memset(cx.ipcp_val, 0, ((size_t)kp->instances.len + 1u) * 8u * sizeof *cx.ipcp_val);

    if (kp->main) cx.inst_call_cnt[kp->main] = UINT32_MAX;
    for (uint32_t i = 0; i < kp->bodies.len; i++) {
        InstId id = kp->bodies.items[i]->inst;
        const KirInstance *in = &kp->instances.items[id];
        if (in->fn && (decl_get(c, in->fn)->attrs & DA_EXPORT))
            cx.inst_call_cnt[id] = UINT32_MAX;
    }
    for (uint32_t d = 0; d < kp->drops.len; d++) {
        if (kp->drops.items[d].inst)
            cx.inst_call_cnt[kp->drops.items[d].inst] = UINT32_MAX;
    }
    for (uint32_t s = 0; s < kp->slots.len; s++) {
        if (kp->slots.items[s].kind == KSL_METHOD && kp->slots.items[s].id <= kp->instances.len)
            cx.inst_call_cnt[kp->slots.items[s].id] = UINT32_MAX;
    }
    for (uint32_t i = 0; i < kp->bodies.len; i++) {
        const KirBody *kb = kp->bodies.items[i];
        bool ro = true;
        bool amo = true;
        bool ash = true;
        /* Count direct call sites and detect address-taken KO_FN operands. */
        bool *op_is_direct_callee = arena_alloc(&c->arena, (kb->operands.len + 1) * sizeof *op_is_direct_callee);
        memset(op_is_direct_callee, 0, (kb->operands.len + 1) * sizeof *op_is_direct_callee);
        for (uint32_t bi = 0; bi < kb->blocks.len; bi++) {
            const KirBlock *bb = &kb->blocks.items[bi];
            for (uint32_t si = 0; si < bb->stmts.len; si++) {
                const KirStmt *st = &bb->stmts.items[si];
                if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL && st->rv.nops > 0 &&
                    !(st->rv.flags & KRF_SPAWN)) {
                    const KirOperand *fn_op = &kb->operands.items[st->rv.first_op];
                    if (fn_op->kind == KO_FN) {
                        op_is_direct_callee[st->rv.first_op] = true;
                        if (cx.inst_call_cnt[fn_op->inst] < UINT32_MAX - 1u)
                            cx.inst_call_cnt[fn_op->inst]++;
                        /* IPCP lattice meet over scalar constant arguments at direct call sites. */
                        uint32_t na = st->rv.nops - 1u;
                        for (uint32_t p = 0; p < na && p < 8u; p++) {
                            size_t idx = (size_t)fn_op->inst * 8u + p;
                            if (cx.ipcp_state[idx] == IPCP_VARYING) continue;
                            const KirOperand *aop = &kb->operands.items[st->rv.first_op + 1u + p];
                            uint8_t fact = IPCP_VARYING;
                            uint64_t val = 0;
                            if (aop->kind == KO_CONST) {
                                const ConstValue *cv = &kb->consts.items[aop->konst];
                                if (cv->kind == CV_INT || cv->kind == CV_BOOL || cv->kind == CV_CHAR) {
                                    fact = IPCP_SCALAR;
                                    val = const_to_u64(cv);
                                }
                            } else if (known_slice_length(c, kb, bb, si, aop, &val)) {
                                fact = IPCP_SLICE_LEN;
                            }
                            if (cx.ipcp_state[idx] == IPCP_UNSEEN) {
                                cx.ipcp_state[idx] = fact;
                                cx.ipcp_val[idx] = val;
                            } else if (cx.ipcp_state[idx] != fact || cx.ipcp_val[idx] != val) {
                                cx.ipcp_state[idx] = IPCP_VARYING;
                            }
                        }
                    }
                }
                if (!ro && !amo && !ash) continue;
                if (st->kind == KS_CHECK_BOUNDS || st->kind == KS_CHECK_SOME ||
                    st->kind == KS_STORAGE_DEAD)
                    continue;
                if (st->kind == KS_PANIC) { ro = false; continue; }
                if (st->kind != KS_ASSIGN) { ro = false; amo = false; ash = false; continue; }
                if (st->place.base_kind != KB_LOCAL) { ro = false; amo = false; ash = false; continue; }
                bool base_is_ptr_param = (st->place.base >= 1 && st->place.base <= kb->nparams &&
                                          (kb->locals.items[st->place.base].by_pointer ||
                                           kb->locals.items[st->place.base].by_ref));
                if (base_is_ptr_param) ro = false;
                for (uint32_t pi = 0; pi < st->place.nproj; pi++) {
                    uint8_t pk = kb->projs.items[st->place.first_proj + pi].kind;
                    if (pk == KP_DEREF) {
                        ro = false;
                        if (!(pi == 0 && base_is_ptr_param)) ash = false;
                    } else if (pk == KP_INDEX) {
                        ro = false;
                        ash = false;
                    }
                }
                if (st->rv.flags & KRF_RETAIN) { ro = false; amo = false; ash = false; continue; }
                if (st->rv.kind == KR_DYN_CALL || st->rv.kind == KR_MANAGED || st->rv.kind == KR_TO_ERROR) {
                    ro = false; amo = false; ash = false; continue;
                }
                if (st->rv.kind == KR_BUF) {
                    ro = false; ash = false;
                    /* A device register is no argument's memory (13.1). */
                    if (st->rv.op == KB_VOLATILE_LOAD || st->rv.op == KB_VOLATILE_STORE) amo = false;
                }
                if (st->rv.kind == KR_GPU_OP ||
                    (st->rv.kind == KR_LANES && st->rv.op == KL_STORE)) {
                    ro = false; amo = false; ash = false;
                }
                if (st->rv.kind == KR_CALL) {
                    if ((st->rv.flags & KRF_SPAWN) || st->rv.nops == 0) {
                        ro = false; amo = false; ash = false; continue;
                    }
                    const KirOperand *fn_op = &kb->operands.items[st->rv.first_op];
                    if (fn_op->kind != KO_FN || !find_body(kp, fn_op->inst)) {
                        ro = false; amo = false; ash = false; continue;
                    }
                }
            }
        }
        for (uint32_t oi = 0; oi < kb->operands.len; oi++) {
            if (kb->operands.items[oi].kind == KO_FN && !op_is_direct_callee[oi])
                cx.inst_call_cnt[kb->operands.items[oi].inst] = UINT32_MAX;
        }
        cx.inst_is_readonly[kb->inst] = ro;
        cx.inst_is_argmemonly[kb->inst] = amo;
        cx.inst_is_argshallow[kb->inst] = ash;
    }
    /* Propagate !readonly / !argmemonly / !argshallow backward along direct call edges to fixed point. */
    for (int iter = 0; iter < 64; iter++) {
        bool changed = false;
        for (uint32_t i = 0; i < kp->bodies.len; i++) {
            const KirBody *kb = kp->bodies.items[i];
            if (!cx.inst_is_readonly[kb->inst] && !cx.inst_is_argmemonly[kb->inst] &&
                !cx.inst_is_argshallow[kb->inst])
                continue;
            for (uint32_t bi = 0; bi < kb->blocks.len; bi++) {
                const KirBlock *bb = &kb->blocks.items[bi];
                for (uint32_t si = 0; si < bb->stmts.len; si++) {
                    const KirStmt *st = &bb->stmts.items[si];
                    if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL && st->rv.nops > 0) {
                        const KirOperand *fn_op = &kb->operands.items[st->rv.first_op];
                        if (fn_op->kind != KO_FN) {
                            if (cx.inst_is_readonly[kb->inst]) { cx.inst_is_readonly[kb->inst] = false; changed = true; }
                            if (cx.inst_is_argmemonly[kb->inst]) { cx.inst_is_argmemonly[kb->inst] = false; changed = true; }
                            if (cx.inst_is_argshallow[kb->inst]) { cx.inst_is_argshallow[kb->inst] = false; changed = true; }
                        } else {
                            if (cx.inst_is_readonly[kb->inst] && !cx.inst_is_readonly[fn_op->inst]) {
                                cx.inst_is_readonly[kb->inst] = false; changed = true;
                            }
                            if (cx.inst_is_argmemonly[kb->inst] && !cx.inst_is_argmemonly[fn_op->inst]) {
                                cx.inst_is_argmemonly[kb->inst] = false; changed = true;
                            }
                            if (cx.inst_is_argshallow[kb->inst] && !cx.inst_is_argshallow[fn_op->inst]) {
                                cx.inst_is_argshallow[kb->inst] = false; changed = true;
                            }
                        }
                    }
                }
            }
        }
        if (!changed) break;
    }

    allocate_globals(&cx, true);
    cx.task_local_size = lp->data.len;
    allocate_globals(&cx, false);

    if (kp->main)
        require_inst(&cx, kp->main);
    for (uint32_t i = 0; i < kp->bodies.len; i++) {
        const KirBody *kb = kp->bodies.items[i];
        InstId id = kb->inst;
        const KirInstance *in = &kp->instances.items[id];
        if (in->fn && (decl_get(c, in->fn)->attrs & DA_EXPORT)) {
            require_inst(&cx, id);
            continue;
        }
        /* Keep user-module function symbols even when every call was inlined
         * at --opt=2/--opt=3 (test-contract 1, "Debugging and profiling"). */
        if (in->kind == KI_FN && in->fn && !in->aux && kb->nparams <= 30) {
            const Decl *fd = decl_get(c, in->fn);
            if (!(fd->attrs & DA_EXTERN) && !file_in_std(c, fd->file)) {
                bool has_block = false;
                for (uint32_t p = 1; p <= kb->nparams; p++) {
                    TypeId pt = type_underlying(c, kb->locals.items[p].type);
                    if (type_kind(c, pt) == TY_FN && (type_get(c, pt)->flags & TYF_BLOCK)) {
                        has_block = true;
                        break;
                    }
                }
                if (!has_block)
                    require_inst(&cx, id);
            }
        }
    }

    if (kp->main_error_fmt)
        get_or_emit_fmt(&cx, kp->main_error_fmt);
    uint32_t wi = 0, di = 0;
    while (!cx.failed && (wi < cx.work_inst.len || di < cx.work_drop.len)) {
        while (wi < cx.work_inst.len && !cx.failed) {
            const KirBody *kb = find_body(kp, cx.work_inst.items[wi++]);
            if (!kb) continue;
            lower_body(&cx, kb);
        }
        while (di < cx.work_drop.len && !cx.failed) {
            emit_drop_glue(&cx, cx.work_drop.items[di++]);
        }
    }
    if (!cx.failed)
        emit_kee_main_wrapper(&cx);
    cx.cur_file_id = cx.cur_line = cx.cur_col = 0;
    for (unsigned i = 0; !cx.failed && i < cx.work_trace.len; i++)
        emit_trace_glue(&cx, cx.work_trace.items[i]);
    return cx.failed ? NULL : lp;
}

static const char *ltype_name(uint8_t t)
{
    static const char *const n[] = { "void", "i8", "i16", "i32", "i64", "f32", "f64", "ptr" };
    return t < 8 ? n[t] : "?";
}

void lir_dump(const LirProgram *lp, FILE *out)
{
    if (lp->rodata.len > 0)
        fprintf(out, "; rodata: %u bytes\n", lp->rodata.len);
    for (uint32_t fi = 0; fi < lp->funcs.len; fi++) {
        const LirFunc *f = lp->funcs.items[fi];
        fprintf(out, "%sfn %s(", f->exported ? "export " : "", f->name);
        for (uint32_t pi = 0; pi < f->param_tys.len; pi++) {
            if (pi) fputs(", ", out);
            fprintf(out, "%s", ltype_name(f->param_tys.items[pi]));
        }
        fprintf(out, ") -> %s {\n", ltype_name(f->ret_ty));
        for (uint32_t si = 0; si < f->slots.len; si++)
            fprintf(out, "  slot s%u: size=%u align=%u\n", si, f->slots.items[si].size, f->slots.items[si].align);
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            fprintf(out, "bb%u:\n", bi);
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                fprintf(out, "  ");
                if (in->dst) fprintf(out, "v%u:%s = ", in->dst, ltype_name(in->ty));
                switch (in->op) {
                case LI_CONST: fprintf(out, "const %" PRIu64 "\n", in->imm); break;
                case LI_ROR_IMM: fprintf(out, "ror v%u, %" PRIu64 "\n", in->a, in->imm); break;
                case LI_BSWAP: fprintf(out, "bswap v%u\n", in->a); break;
                case LI_PHI:
                    fprintf(out, "phi");
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        const LirPhiArg *pa = &f->phi_args.items[in->first_arg + k];
                        fprintf(out, "%s [bb%u: v%u]", k ? "," : "", pa->pred, pa->val);
                    }
                    fprintf(out, "\n");
                    break;
                case LI_ROL: fprintf(out, "rol v%u, v%u\n", in->a, in->b); break;
                case LI_ROR: fprintf(out, "ror v%u, v%u\n", in->a, in->b); break;
                case LI_RODATA_ADDR: fprintf(out, "rodata_addr +%" PRIu64 "\n", in->imm); break;
                case LI_SLOT_ADDR: fprintf(out, "slot_addr s%u + %" PRIu64 "\n", in->slot, in->imm); break;
                case LI_LOAD: fprintf(out, "load v%u\n", in->a); break;
                case LI_STORE: fprintf(out, "store.%s *v%u = v%u\n", ltype_name(in->ty), in->a, in->b); break;
                case LI_CALL: case LI_CALL_INDIRECT:
                    if (in->op == LI_CALL) fprintf(out, "call %s(", in->callee);
                    else fprintf(out, "call_indirect v%u(", in->a);
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        if (k) fputs(", ", out);
                        fprintf(out, "v%u", f->call_args.items[in->first_arg + k]);
                    }
                    fputs(")\n", out);
                    break;
                case LI_MEMCPY: fprintf(out, "memcpy v%u, v%u, %" PRIu64 "\n", in->a, in->b, in->imm); break;
                case LI_MEMZERO: fprintf(out, "memzero v%u, %" PRIu64 "\n", in->a, in->imm); break;
                case LI_CHECK_BOUNDS: fprintf(out, "check_bounds v%u, v%u\n", in->a, in->b); break;
                case LI_CHECK_SOME: fprintf(out, "check_some v%u\n", in->a); break;
                case LI_TRAP: fputs("trap\n", out); break;
                default: fprintf(out, "op%u v%u, v%u\n", in->op, in->a, in->b); break;
                }
            }
            const LirTerm *t = &bb->term;
            switch (t->kind) {
            case LTERM_JMP: fprintf(out, "  jmp bb%u\n", t->target); break;
            case LTERM_BR: fprintf(out, "  br v%u ? bb%u : bb%u\n", t->val, t->target, t->other); break;
            case LTERM_RET:
                if (t->val) fprintf(out, "  ret v%u\n", t->val);
                else fputs("  ret\n", out);
                break;
            case LTERM_UNREACHABLE: fputs("  unreachable\n", out); break;
            default: break;
            }
        }
        fputs("}\n\n", out);
    }
}
