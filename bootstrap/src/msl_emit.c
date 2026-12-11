/* KIR -> Metal Shading Language (MSL) kernel emitter. */
#include "msl_emit.h"
#include "check_internal.h"
#include "types.h"

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef struct StrBuf {
    char *data;
    size_t len, cap;
} StrBuf;

static void sb_reserve(StrBuf *sb, size_t extra)
{
    if (sb->len + extra + 1 <= sb->cap)
        return;
    size_t nc = sb->cap ? sb->cap * 2 : 1024;
    while (nc < sb->len + extra + 1)
        nc *= 2;
    sb->data = realloc(sb->data, nc);
    sb->cap = nc;
}

static void sb_puts(StrBuf *sb, const char *s)
{
    size_t n = strlen(s);
    sb_reserve(sb, n);
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_printf(StrBuf *sb, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        sb_reserve(sb, (size_t)n);
        vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap2);
        sb->len += (size_t)n;
    }
    va_end(ap2);
}

static void sb_free(StrBuf *sb)
{
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

/* ---- Type helpers ----------------------------------------------------------- */

static TypeId unwrap_distinct(Compiler *c, TypeId t)
{
    while (t && type_get(c, t)->kind == TY_DISTINCT) {
        DeclId d = type_decl(c, t);
        t = decl_get(c, d)->base;
    }
    return t;
}

static bool is_grid_coord_scalar(Compiler *c, TypeId t)
{
    t = unwrap_distinct(c, t);
    return t == TY_USIZE || t == TY_U32;
}

/* Returns 1, 2, or 3 if `t` is a valid trailing grid-coordinate parameter
 * (`usize`/`u32`, `(usize, usize)`, or `(usize, usize, usize)`), else 0. */
static uint32_t grid_dims_of_type(Compiler *c, TypeId t)
{
    t = unwrap_distinct(c, t);
    if (is_grid_coord_scalar(c, t))
        return 1;
    const Type *ty = type_get(c, t);
    if (ty->kind == TY_TUPLE) {
        uint32_t n = type_list_len(c, t);
        if (n == 2 || n == 3) {
            const TypeId *es = type_list(c, t);
            for (uint32_t i = 0; i < n; i++) {
                if (!is_grid_coord_scalar(c, es[i]))
                    return 0;
            }
            return n;
        }
    }
    return 0;
}

static const char *msl_scalar_type(Compiler *c, TypeId t)
{
    t = unwrap_distinct(c, t);
    switch (type_get(c, t)->kind) {
    case TY_VOID:  return "void";
    case TY_BOOL:  return "bool";
    case TY_CHAR:  return "uint";
    case TY_I8:    return "char";
    case TY_U8:    return "uchar";
    case TY_I16:   return "short";
    case TY_U16:   return "ushort";
    case TY_I32:   return "int";
    case TY_U32:   return "uint";
    case TY_I64:   return "long";
    case TY_U64:   return "ulong";
    /* Keep 64-bit usize/isize semantics identical to host and PTX so large
     * offsets/strides never silently truncate before bounds checks. */
    case TY_ISIZE: return "long";
    case TY_USIZE: return "ulong";
    case TY_F16:   return "half";
    case TY_BF16:  return "bfloat";
    case TY_F32:   return "float";
    case TY_F64:   return "float";
    default:       return NULL;
    }
}

typedef struct MslWgLocal {
    InstId inst;
    LocalId local;
    TypeId type;
} MslWgLocal;

typedef struct MslCtx {
    Compiler *c;
    const KirProgram *kp;
    StrBuf defs;       /* struct / tuple / array typedefs */
    StrBuf funcs;      /* helper device functions */
    U32Map emitted_types;
    U32Map emitted_fns;
    U32Map wg_reduce_memo; /* InstId -> 1 (false) | 2 (true) */
    Vec(MslWgLocal) wg_helpers; /* `@workgroup var`s hoisted from called helpers */
    bool need_tg_id;
    bool need_tid;
    bool need_tid_idx;
    bool need_tg_size;
    bool need_simd_lane;
    bool need_simd_group;
    bool need_simd_groups;
    bool need_simd_size;
    bool need_block_sum;
    bool need_tile_stg;
    bool need_tile_bounds;
    bool need_broadcast;
} MslCtx;

static void msl_type_name(MslCtx *m, TypeId t, StrBuf *out);

/* Host-ABI MSL type for `_KeeArgs_*` struct fields (`usize`/`isize` are 64-bit on host). */
static void msl_arg_type_name(MslCtx *m, TypeId t, StrBuf *out)
{
    TypeId ut = unwrap_distinct(m->c, t);
    if (type_get(m->c, ut)->kind == TY_USIZE) { sb_puts(out, "ulong"); return; }
    if (type_get(m->c, ut)->kind == TY_ISIZE) { sb_puts(out, "long"); return; }
    msl_type_name(m, t, out);
}

static void ensure_type_def(MslCtx *m, TypeId t)
{
    t = unwrap_distinct(m->c, t);
    const Type *ty = type_get(m->c, t);
    if (ty->kind == TY_SLICE || ty->kind == TY_BORROW) {
        ensure_type_def(m, ty->a);
        return;
    }
    if (ty->kind == TY_VECTOR) {
        ensure_type_def(m, ty->a);
        if (ty->n <= 4)
            return;
        uint32_t seen;
        if (u32map_get(&m->emitted_types, t, &seen))
            return;
        u32map_put(&m->c->arena, &m->emitted_types, t, 1);
        StrBuf eb = { 0 };
        msl_type_name(m, ty->a, &eb);
        sb_printf(&m->defs, "struct _kv_%u { %s v[%llu]; };\n",
                  t, eb.data, (unsigned long long)ty->n);
        sb_free(&eb);
        return;
    }
    if (ty->kind == TY_ARRAY) {
        ensure_type_def(m, ty->a);
        uint32_t seen;
        if (u32map_get(&m->emitted_types, t, &seen))
            return;
        u32map_put(&m->c->arena, &m->emitted_types, t, 1);
        StrBuf eb = { 0 };
        msl_type_name(m, ty->a, &eb);
        uint64_t n = ty->n ? ty->n : 1;
        sb_printf(&m->defs, "struct _ka_%u { %s v[%llu]; };\n",
                  t, eb.data, (unsigned long long)n);
        sb_free(&eb);
        return;
    }
    if (ty->kind == TY_TILE) {
        uint32_t seen;
        if (u32map_get(&m->emitted_types, t, &seen))
            return;
        u32map_put(&m->c->arena, &m->emitted_types, t, 1);
        const char *es = (ty->a == TY_F16 || ty->a == TY_I8) ? "half" : "float";
        uint32_t bm = type_tile_rows(m->c, t) / 8u;
        uint32_t bn = type_tile_cols(m->c, t) / 8u;
        sb_printf(&m->defs, "struct _ktile_%u { simdgroup_matrix<%s, 8, 8> s[%u]; };\n",
                  t, es, bm * bn);
        return;
    }
    if (ty->kind == TY_TUPLE) {
        uint32_t seen;
        if (u32map_get(&m->emitted_types, t, &seen))
            return;
        uint32_t n = type_list_len(m->c, t);
        const TypeId *es = type_list(m->c, t);
        for (uint32_t i = 0; i < n; i++)
            ensure_type_def(m, es[i]);
        u32map_put(&m->c->arena, &m->emitted_types, t, 1);
        sb_printf(&m->defs, "struct _kt_%u { ", t);
        for (uint32_t i = 0; i < n; i++) {
            StrBuf eb = { 0 };
            msl_type_name(m, es[i], &eb);
            sb_printf(&m->defs, "%s f%u; ", eb.data, i);
            sb_free(&eb);
        }
        sb_puts(&m->defs, "};\n");
        return;
    }
    if (ty->kind == TY_STRUCT) {
        uint32_t seen;
        if (u32map_get(&m->emitted_types, t, &seen))
            return;
        DeclId d = type_decl(m->c, t);
        uint32_t nf = decl_get(m->c, d)->count;
        for (uint32_t i = 0; i < nf; i++) {
            uint64_t off = 0;
            TypeId ft = TY_NONE;
            if (type_struct_field_offset(m->c, t, i, &off, &ft))
                ensure_type_def(m, ft);
        }
        u32map_put(&m->c->arena, &m->emitted_types, t, 1);
        sb_printf(&m->defs, "struct _ks_%u { ", t);
        if (nf == 0) {
            sb_puts(&m->defs, "uchar _empty; ");
        } else {
            for (uint32_t i = 0; i < nf; i++) {
                uint64_t off = 0;
                TypeId ft = TY_NONE;
                if (type_struct_field_offset(m->c, t, i, &off, &ft)) {
                    StrBuf fb = { 0 };
                    msl_type_name(m, ft, &fb);
                    sb_printf(&m->defs, "%s f%u; ", fb.data, i);
                    sb_free(&fb);
                }
            }
        }
        sb_puts(&m->defs, "};\n");
        return;
    }
    if (ty->kind == TY_RANGE) {
        ensure_type_def(m, ty->a);
        uint32_t seen;
        if (u32map_get(&m->emitted_types, t, &seen))
            return;
        u32map_put(&m->c->arena, &m->emitted_types, t, 1);
        StrBuf eb = { 0 };
        msl_type_name(m, ty->a, &eb);
        sb_printf(&m->defs, "struct _kr_%u { %s start; %s end; bool inclusive; };\n",
                  t, eb.data, eb.data);
        sb_free(&eb);
        return;
    }
}

static void msl_type_name(MslCtx *m, TypeId t, StrBuf *out)
{
    t = unwrap_distinct(m->c, t);
    const char *sc = msl_scalar_type(m->c, t);
    if (sc) {
        sb_puts(out, sc);
        return;
    }
    const Type *ty = type_get(m->c, t);
    switch (ty->kind) {
    case TY_VECTOR: {
        const char *es = msl_scalar_type(m->c, ty->a);
        if (es && ty->n >= 2 && ty->n <= 4) {
            sb_printf(out, "%s%llu", es, (unsigned long long)ty->n);
            return;
        }
        ensure_type_def(m, t);
        sb_printf(out, "_kv_%u", t);
        return;
    }
    case TY_ARRAY:
        ensure_type_def(m, t);
        sb_printf(out, "_ka_%u", t);
        return;
    case TY_TILE:
        ensure_type_def(m, t);
        sb_printf(out, "_ktile_%u", t);
        return;
    case TY_TUPLE:
        ensure_type_def(m, t);
        sb_printf(out, "_kt_%u", t);
        return;
    case TY_STRUCT:
        ensure_type_def(m, t);
        sb_printf(out, "_ks_%u", t);
        return;
    case TY_RANGE:
        ensure_type_def(m, t);
        sb_printf(out, "_kr_%u", t);
        return;
    case TY_SLICE: {
        StrBuf eb = { 0 };
        msl_type_name(m, ty->a, &eb);
        if (ty->flags & TYF_MUT)
            sb_printf(out, "device %s *", eb.data);
        else
            sb_printf(out, "device const %s *", eb.data);
        sb_free(&eb);
        return;
    }
    case TY_BORROW: {
        StrBuf eb = { 0 };
        msl_type_name(m, ty->a, &eb);
        if (ty->flags & TYF_MUT)
            sb_printf(out, "thread %s *", eb.data);
        else
            sb_printf(out, "thread const %s *", eb.data);
        sb_free(&eb);
        return;
    }
    default:
        sb_puts(out, "ulong");
        return;
    }
}

/* ---- Expressions & Places --------------------------------------------------- */

static void emit_const(MslCtx *m, TypeId t, ConstValue cv, StrBuf *out)
{
    t = unwrap_distinct(m->c, t);
    switch (cv.kind) {
    case CV_BOOL:
        sb_puts(out, cv.mag ? "true" : "false");
        return;
    case CV_CHAR:
        sb_printf(out, "%uu", (unsigned)cv.mag);
        return;
    case CV_INT: {
        StrBuf tb = { 0 };
        msl_type_name(m, t, &tb);
        if (cv.neg) {
            if (cv.mag == ((unsigned __int128)1 << 63))
                sb_printf(out, "(%s)(-9223372036854775807LL - 1LL)", tb.data);
            else
                sb_printf(out, "(%s)(-%lluLL)", tb.data, (unsigned long long)cv.mag);
        } else {
            sb_printf(out, "(%s)(%lluULL)", tb.data, (unsigned long long)cv.mag);
        }
        sb_free(&tb);
        return;
    }
    case CV_FLOAT: {
        StrBuf tb = { 0 };
        msl_type_name(m, t, &tb);
        if (isnan(cv.f))
            sb_printf(out, "(%s)(0.0f / 0.0f)", tb.data);
        else if (isinf(cv.f))
            sb_printf(out, "(%s)(%s1.0f / 0.0f)", tb.data, cv.f < 0 ? "-" : "");
        else
            sb_printf(out, "(%s)(%.17g)", tb.data, cv.f);
        sb_free(&tb);
        return;
    }
    case CV_AGGREGATE: {
        StrBuf tb = { 0 };
        msl_type_name(m, t, &tb);
        if (cv.nelems == 0) {
            sb_printf(out, "%s{}", tb.data);
        } else {
            const Type *ty = type_get(m->c, t);
            if (ty->kind == TY_VECTOR && ty->n <= 4) {
                sb_printf(out, "%s(", tb.data);
                for (uint32_t i = 0; i < cv.nelems; i++) {
                    if (i) sb_puts(out, ", ");
                    emit_const(m, ty->a, cv.elems[i], out);
                }
                sb_puts(out, ")");
            } else {
                sb_printf(out, "%s{", tb.data);
                if (ty->kind == TY_ARRAY || ty->kind == TY_VECTOR)
                    sb_puts(out, "{");
                for (uint32_t i = 0; i < cv.nelems; i++) {
                    if (i) sb_puts(out, ", ");
                    TypeId et = TY_NONE;
                    if (ty->kind == TY_ARRAY || ty->kind == TY_VECTOR) et = ty->a;
                    else if (ty->kind == TY_TUPLE) et = type_list(m->c, t)[i];
                    else if (ty->kind == TY_STRUCT) {
                        uint64_t off = 0;
                        type_struct_field_offset(m->c, t, i, &off, &et);
                    }
                    emit_const(m, et, cv.elems[i], out);
                }
                if (ty->kind == TY_ARRAY || ty->kind == TY_VECTOR)
                    sb_puts(out, "}");
                sb_puts(out, "}");
            }
        }
        sb_free(&tb);
        return;
    }
    default:
        sb_puts(out, "0");
        return;
    }
}

static void emit_place(MslCtx *m, const KirBody *b, KirPlace p, StrBuf *out)
{
    StrBuf cur = { 0 };
    TypeId cur_ty = TY_NONE;
    if (p.base_kind == KB_LOCAL) {
        sb_printf(&cur, "_%u", p.base);
        cur_ty = b->locals.items[p.base].type;
    } else {
        sb_puts(&cur, "0");
    }

    for (uint32_t i = 0; i < p.nproj; i++) {
        KirProj pr = b->projs.items[p.first_proj + i];
        TypeId ut = unwrap_distinct(m->c, cur_ty);
        const Type *ty = type_get(m->c, ut);
        StrBuf next = { 0 };
        switch (pr.kind) {
        case KP_DEREF:
            sb_printf(&next, "(*(%s))", cur.data);
            cur_ty = ty->a;
            break;
        case KP_FIELD:
            if (ty->kind == TY_RANGE) {
                const char *fn = pr.a == 0 ? "start" : (pr.a == 1 ? "end" : "inclusive");
                sb_printf(&next, "(%s).%s", cur.data, fn);
                cur_ty = pr.a < 2 ? ty->a : TY_BOOL;
            } else {
                sb_printf(&next, "(%s).f%u", cur.data, pr.a);
                uint64_t off = 0;
                TypeId ft = TY_NONE;
                if (type_struct_field_offset(m->c, ut, pr.a, &off, &ft))
                    cur_ty = ft;
            }
            break;
        case KP_TUPLE:
            sb_printf(&next, "(%s).f%u", cur.data, pr.a);
            cur_ty = type_list(m->c, ut)[pr.a];
            break;
        case KP_INDEX:
            if (ty->kind == TY_SLICE) {
                sb_printf(&next, "(%s)[_%u]", cur.data, pr.a);
            } else if (ty->kind == TY_ARRAY) {
                sb_printf(&next, "(%s).v[_%u]", cur.data, pr.a);
            } else if (ty->kind == TY_VECTOR) {
                if (ty->n <= 4)
                    sb_printf(&next, "(%s)[_%u]", cur.data, pr.a);
                else
                    sb_printf(&next, "(%s).v[_%u]", cur.data, pr.a);
            } else {
                sb_printf(&next, "(%s)[_%u]", cur.data, pr.a);
            }
            cur_ty = ty->a;
            break;
        case KP_LANE:
            if (ty->kind == TY_VECTOR && ty->n <= 4) {
                static const char lanes[4] = { 'x', 'y', 'z', 'w' };
                sb_printf(&next, "(%s).%c", cur.data, lanes[pr.a & 3u]);
            } else {
                sb_printf(&next, "(%s).v[%u]", cur.data, pr.a);
            }
            cur_ty = ty->a;
            break;
        default:
            sb_puts(&next, cur.data);
            break;
        }
        sb_free(&cur);
        cur = next;
    }
    sb_puts(out, cur.data);
    sb_free(&cur);
}

static void emit_operand(MslCtx *m, const KirBody *b, KirOperand op, StrBuf *out)
{
    switch (op.kind) {
    case KO_COPY:
    case KO_MOVE:
        emit_place(m, b, op.place, out);
        return;
    case KO_CONST:
        emit_const(m, op.type, b->consts.items[op.konst], out);
        return;
    default:
        sb_puts(out, "0");
        return;
    }
}

/* Maps `std/math` kernel functions to MSL built-in functions. */
static const char *map_std_math_call(Compiler *c, DeclId fn, TypeId ret_ty)
{
    const Decl *dp = decl_get(c, fn);
    const Module *mod = c->prog->modules.items[dp->module];
    if (!mod || !mod->path)
        return NULL;
    const char *mp = sym_text(&c->names, mod->path);
    if (strcmp(mp, "std/math") != 0)
        return NULL;
    const char *nm = sym_text(&c->names, dp->name);
    bool is_flt = type_is_float(ret_ty);
    if (strcmp(nm, "sqrt") == 0)     return "sqrt";
    if (strcmp(nm, "rsqrt") == 0)    return "rsqrt";
    if (strcmp(nm, "exp") == 0)      return "exp";
    if (strcmp(nm, "exp2") == 0)     return "exp2";
    if (strcmp(nm, "log") == 0)      return "log";
    if (strcmp(nm, "log2") == 0)     return "log2";
    if (strcmp(nm, "log10") == 0)    return "log10";
    if (strcmp(nm, "sin") == 0)      return "sin";
    if (strcmp(nm, "cos") == 0)      return "cos";
    if (strcmp(nm, "tan") == 0)      return "tan";
    if (strcmp(nm, "asin") == 0)     return "asin";
    if (strcmp(nm, "acos") == 0)     return "acos";
    if (strcmp(nm, "atan") == 0)     return "atan";
    if (strcmp(nm, "atan2") == 0)    return "atan2";
    if (strcmp(nm, "sinh") == 0)     return "sinh";
    if (strcmp(nm, "cosh") == 0)     return "cosh";
    if (strcmp(nm, "tanh") == 0)     return "tanh";
    if (strcmp(nm, "fma") == 0)      return "fma";
    if (strcmp(nm, "abs") == 0)      return is_flt ? "fabs" : "abs";
    if (strcmp(nm, "min") == 0)      return is_flt ? "fmin" : "min";
    if (strcmp(nm, "max") == 0)      return is_flt ? "fmax" : "max";
    if (strcmp(nm, "floor") == 0)    return "floor";
    if (strcmp(nm, "ceil") == 0)     return "ceil";
    if (strcmp(nm, "trunc") == 0)    return "trunc";
    if (strcmp(nm, "round") == 0)    return "round";
    if (strcmp(nm, "pow") == 0)      return "pow";
    if (strcmp(nm, "copysign") == 0) return "copysign";
    if (strcmp(nm, "hypot") == 0)    return "_bhop_hypot";
    return NULL;
}

static const KirBody *find_body_by_inst(const KirProgram *kp, InstId inst)
{
    for (uint32_t i = 0; i < kp->bodies.len; i++) {
        if (kp->bodies.items[i]->inst == inst)
            return kp->bodies.items[i];
    }
    return NULL;
}

enum {
    MREQ_TG_ID       = 1u << 0,
    MREQ_TID         = 1u << 1,
    MREQ_TID_IDX     = 1u << 2,
    MREQ_TG_SIZE     = 1u << 3,
    MREQ_SIMD_LANE   = 1u << 4,
    MREQ_SIMD_GROUP  = 1u << 5,
    MREQ_SIMD_GROUPS = 1u << 6,
    MREQ_SIMD_SIZE   = 1u << 7,
    MREQ_BLOCK_SUM   = 1u << 8,
    MREQ_TILE_STG    = 1u << 9,
    MREQ_TILE_BOUNDS = 1u << 10,
};

static uint32_t msl_gpu_op_reqs(uint16_t op)
{
    switch ((KirGpuOp)op) {
    case KG_WORKGROUP_SUM:
    case KG_WORKGROUP_MAX:
    case KG_WORKGROUP_MIN:
        return MREQ_BLOCK_SUM | MREQ_SIMD_LANE | MREQ_SIMD_GROUP | MREQ_SIMD_GROUPS;
    case KG_WG_ID_X: case KG_WG_ID_Y: case KG_WG_ID_Z:
        return MREQ_TG_ID;
    case KG_WG_LOCAL_ID_X: case KG_WG_LOCAL_ID_Y: case KG_WG_LOCAL_ID_Z:
        return MREQ_TID;
    case KG_WG_LOCAL_INDEX:
        return MREQ_TID_IDX;
    case KG_WG_SIZE_X: case KG_WG_SIZE_Y: case KG_WG_SIZE_Z:
        return MREQ_TG_SIZE;
    case KG_SG_LANE:
        return MREQ_SIMD_LANE;
    case KG_SG_INDEX:
        return MREQ_SIMD_GROUP;
    case KG_WG_SUBGROUP_COUNT:
        return MREQ_SIMD_GROUPS;
    case KG_SG_SIZE:
        return MREQ_SIMD_SIZE;
    case KG_TILE_LOAD: case KG_TILE_STORE:
        return MREQ_TILE_BOUNDS;
    case KG_TILE_LOAD_T: case KG_TILE_LOAD_OR: case KG_TILE_LOAD_T_OR:
    case KG_TILE_LOAD_PACKED: case KG_TILE_LOAD_T_PACKED:
    case KG_TILE_STORE_BOUNDS:
        return MREQ_TILE_STG | MREQ_SIMD_LANE | MREQ_SIMD_GROUP | MREQ_TILE_BOUNDS;
    case KG_TILE_ROW_MAX: case KG_TILE_ROW_SUM:
    case KG_TILE_SCALE: case KG_TILE_SUB_ROWS: case KG_TILE_MUL_ROWS:
    case KG_TILE_MUL_COLS: case KG_TILE_MUL_ROWS_SLICE: case KG_TILE_MUL_COLS_SLICE: case KG_TILE_ADD:
    case KG_TILE_EXP: case KG_TILE_MASK_CAUSAL: case KG_TILE_CAST_F32: case KG_TILE_CAST_F16:
        return MREQ_TILE_STG | MREQ_SIMD_LANE | MREQ_SIMD_GROUP;
    default:
        return 0;
    }
}

static uint32_t msl_body_reqs_dfs(MslCtx *m, const KirBody *b, uint8_t *vis, uint32_t nvis)
{
    if (!b || b->inst >= nvis)
        return 0;
    uint32_t memo;
    if (u32map_get(&m->wg_reduce_memo, b->inst, &memo))
        return memo - 1u;
    if (vis[b->inst])
        return 0;
    vis[b->inst] = 1;
    uint32_t req = 0;
    for (uint32_t bi = 0; bi < b->blocks.len; bi++) {
        const KirBlock *blk = &b->blocks.items[bi];
        for (uint32_t si = 0; si < blk->stmts.len; si++) {
            const KirStmt *st = &blk->stmts.items[si];
            if (st->kind != KS_ASSIGN)
                continue;
            if (st->rv.kind == KR_GPU_OP)
                req |= msl_gpu_op_reqs(st->rv.op);
            if (st->rv.kind == KR_SLICE)
                req |= MREQ_TILE_BOUNDS;
            if (st->rv.kind == KR_LEN && st->rv.nops >= 1 &&
                type_get(m->c, unwrap_distinct(m->c, b->operands.items[st->rv.first_op].type))->kind == TY_SLICE)
                req |= MREQ_TILE_BOUNDS;
            if (st->rv.kind == KR_CALL && st->rv.nops > 0) {
                const KirOperand *ops = b->operands.items + st->rv.first_op;
                if (ops[0].kind == KO_FN && ops[0].inst) {
                    const KirBody *sub = find_body_by_inst(m->kp, ops[0].inst);
                    if (sub)
                        req |= msl_body_reqs_dfs(m, sub, vis, nvis);
                }
            }
        }
    }
    u32map_put(&m->c->arena, &m->wg_reduce_memo, b->inst, req + 1u);
    return req;
}

static uint32_t msl_body_reqs(MslCtx *m, const KirBody *b)
{
    if (!b)
        return 0;
    uint32_t memo;
    if (u32map_get(&m->wg_reduce_memo, b->inst, &memo))
        return memo - 1u;
    uint32_t nvis = m->kp->instances.len + 1;
    uint8_t *vis = calloc(nvis, 1);
    uint32_t req = msl_body_reqs_dfs(m, b, vis, nvis);
    free(vis);
    return req;
}

static void msl_apply_reqs(MslCtx *m, uint32_t req)
{
    if (req & MREQ_TG_ID)       m->need_tg_id = true;
    if (req & MREQ_TID)         m->need_tid = true;
    if (req & MREQ_TID_IDX)     m->need_tid_idx = true;
    if (req & MREQ_TG_SIZE)     m->need_tg_size = true;
    if (req & MREQ_SIMD_LANE)   m->need_simd_lane = true;
    if (req & MREQ_SIMD_GROUP)  m->need_simd_group = true;
    if (req & MREQ_SIMD_GROUPS) m->need_simd_groups = true;
    if (req & MREQ_SIMD_SIZE)   m->need_simd_size = true;
    if (req & MREQ_BLOCK_SUM)   m->need_block_sum = true;
    if (req & MREQ_TILE_STG)    m->need_tile_stg = true;
    if (req & MREQ_TILE_BOUNDS) m->need_tile_bounds = true;
}

static void msl_emit_req_params(uint32_t req, bool *need_comma, StrBuf *out)
{
    static const struct { uint32_t bit; const char *decl; } table[] = {
        { MREQ_TG_ID,       "uint3 _tg_id" },
        { MREQ_TID,         "uint3 _tid" },
        { MREQ_TID_IDX,     "uint _tid_idx" },
        { MREQ_TG_SIZE,     "uint3 _tg_size" },
        { MREQ_SIMD_LANE,   "uint _simd_lane" },
        { MREQ_SIMD_GROUP,  "uint _simd_group" },
        { MREQ_SIMD_GROUPS, "uint _simd_groups" },
        { MREQ_SIMD_SIZE,   "uint _simd_size" },
        { MREQ_BLOCK_SUM,   "threadgroup uint *_bhop_bsum" },
        { MREQ_TILE_STG,    "threadgroup float *_bhop_tile_stg" },
        { MREQ_TILE_BOUNDS, "device atomic_uint *_bhop_status" },
    };
    for (uint32_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (req & table[i].bit) {
            if (*need_comma) sb_puts(out, ", ");
            sb_puts(out, table[i].decl);
            *need_comma = true;
        }
    }
}

static void msl_emit_req_args(uint32_t req, bool *need_comma, StrBuf *out)
{
    static const struct { uint32_t bit; const char *arg; } table[] = {
        { MREQ_TG_ID,       "_tg_id" },
        { MREQ_TID,         "_tid" },
        { MREQ_TID_IDX,     "_tid_idx" },
        { MREQ_TG_SIZE,     "_tg_size" },
        { MREQ_SIMD_LANE,   "_simd_lane" },
        { MREQ_SIMD_GROUP,  "_simd_group" },
        { MREQ_SIMD_GROUPS, "_simd_groups" },
        { MREQ_SIMD_SIZE,   "_simd_size" },
        { MREQ_BLOCK_SUM,   "_bhop_bsum" },
        { MREQ_TILE_STG,    "_bhop_tile_stg" },
        { MREQ_TILE_BOUNDS, "_bhop_status" },
    };
    for (uint32_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (req & table[i].bit) {
            if (*need_comma) sb_puts(out, ", ");
            sb_puts(out, table[i].arg);
            *need_comma = true;
        }
    }
}

/* Collect all `@workgroup var` locals declared in helper functions reachable
 * from the kernel entry `b` so they can be allocated in the entry and passed
 * by `threadgroup` reference (Metal forbids `threadgroup` locals in helpers). */
static void collect_helper_wg_dfs(MslCtx *m, const KirBody *b, bool is_entry, uint8_t *vis, uint32_t nvis)
{
    if (!b || b->inst >= nvis || vis[b->inst])
        return;
    vis[b->inst] = 1;
    if (!is_entry) {
        for (uint32_t l = 0; l < b->locals.len; l++) {
            if (l >= 1 && l <= b->nparams)
                continue;
            if (!b->locals.items[l].is_workgroup)
                continue;
            TypeId lt = unwrap_distinct(m->c, b->locals.items[l].type);
            if (lt == TY_VOID || lt == TY_NEVER || lt == TY_NONE)
                continue;
            ensure_type_def(m, lt);
            vec_push(&m->c->arena, &m->wg_helpers, ((MslWgLocal){ b->inst, l, lt }));
        }
    }
    for (uint32_t bi = 0; bi < b->blocks.len; bi++) {
        const KirBlock *blk = &b->blocks.items[bi];
        for (uint32_t si = 0; si < blk->stmts.len; si++) {
            const KirStmt *st = &blk->stmts.items[si];
            if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL && st->rv.nops > 0) {
                const KirOperand *ops = b->operands.items + st->rv.first_op;
                if (ops[0].kind == KO_FN && ops[0].inst) {
                    const KirBody *sub = find_body_by_inst(m->kp, ops[0].inst);
                    if (sub && decl_is_kernel(m->c, sub->fn))
                        collect_helper_wg_dfs(m, sub, false, vis, nvis);
                }
            }
        }
    }
}

static void collect_helper_wg_locals(MslCtx *m, const KirBody *entry)
{
    uint32_t nvis = m->kp->instances.len + 1;
    uint8_t *vis = calloc(nvis, 1);
    collect_helper_wg_dfs(m, entry, true, vis, nvis);
    free(vis);
}

static bool emit_helper_fn(MslCtx *m, const KirBody *b);

static bool emit_rvalue(MslCtx *m, const KirBody *b, KirRvalue rv, StrBuf *out)
{
    const KirOperand *ops = b->operands.items + rv.first_op;
    switch (rv.kind) {
    case KR_USE:
        emit_operand(m, b, ops[0], out);
        return true;

    case KR_UNARY: {
        StrBuf a = { 0 };
        emit_operand(m, b, ops[0], &a);
        switch ((UnaryOp)rv.op) {
        case UOP_NEG:    sb_printf(out, "(-(%s))", a.data); break;
        case UOP_NOT:    sb_printf(out, "(!(%s))", a.data); break;
        case UOP_BITNOT: sb_printf(out, "(~(%s))", a.data); break;
        case UOP_COUNT_ONES:     sb_printf(out, "popcount(%s)", a.data); break;
        case UOP_LEADING_ZEROS:  sb_printf(out, "clz(%s)", a.data); break;
        case UOP_TRAILING_ZEROS: sb_printf(out, "ctz(%s)", a.data); break;
        default:         sb_puts(out, a.data); break;
        }
        sb_free(&a);
        return true;
    }

    case KR_BINARY: {
        StrBuf a = { 0 }, bb = { 0 };
        emit_operand(m, b, ops[0], &a);
        emit_operand(m, b, ops[1], &bb);
        const char *op = NULL;
        switch ((BinaryOp)rv.op) {
        case BOP_ADD: case BOP_ADD_WRAP: op = "+"; break;
        case BOP_SUB: case BOP_SUB_WRAP: op = "-"; break;
        case BOP_MUL: case BOP_MUL_WRAP: op = "*"; break;
        case BOP_DIV: op = "/"; break;
        case BOP_REM: op = "%"; break;
        case BOP_BIT_AND: op = "&"; break;
        case BOP_BIT_OR:  op = "|"; break;
        case BOP_BIT_XOR: op = "^"; break;
        case BOP_SHL: op = "<<"; break;
        case BOP_SHR: op = ">>"; break;
        case BOP_EQ: case BOP_LANE_EQ: op = "=="; break;
        case BOP_NE: case BOP_LANE_NE: op = "!="; break;
        case BOP_LT: case BOP_LANE_LT: op = "<"; break;
        case BOP_LE: case BOP_LANE_LE: op = "<="; break;
        case BOP_GT: case BOP_LANE_GT: op = ">"; break;
        case BOP_GE: case BOP_LANE_GE: op = ">="; break;
        case BOP_AND: op = "&&"; break;
        case BOP_OR:  op = "||"; break;
        default: break;
        }
        if (op) {
            sb_printf(out, "((%s) %s (%s))", a.data, op, bb.data);
        } else if ((BinaryOp)rv.op == BOP_ROTATE_LEFT) {
            sb_printf(out, "rotate(%s, %s)", a.data, bb.data);
        } else {
            sb_free(&a);
            sb_free(&bb);
            return false;
        }
        sb_free(&a);
        sb_free(&bb);
        return true;
    }

    case KR_CAST: {
        StrBuf a = { 0 }, tb = { 0 };
        emit_operand(m, b, ops[0], &a);
        msl_type_name(m, rv.type, &tb);
        if (rv.op == KC_BITS)
            sb_printf(out, "as_type<%s>(%s)", tb.data, a.data);
        else
            sb_printf(out, "static_cast<%s>(%s)", tb.data, a.data);
        sb_free(&a);
        sb_free(&tb);
        return true;
    }

    case KR_AGGREGATE: {
        TypeId ut = unwrap_distinct(m->c, rv.type);
        const Type *ty = type_get(m->c, ut);
        StrBuf tb = { 0 };
        msl_type_name(m, ut, &tb);
        if (ty->kind == TY_VECTOR && ty->n <= 4) {
            sb_printf(out, "%s(", tb.data);
            for (uint32_t i = 0; i < rv.nops; i++) {
                if (i) sb_puts(out, ", ");
                emit_operand(m, b, ops[i], out);
            }
            sb_puts(out, ")");
        } else {
            sb_printf(out, "%s{", tb.data);
            if (ty->kind == TY_ARRAY || ty->kind == TY_VECTOR)
                sb_puts(out, "{");
            for (uint32_t i = 0; i < rv.nops; i++) {
                if (i) sb_puts(out, ", ");
                emit_operand(m, b, ops[i], out);
            }
            if (ty->kind == TY_ARRAY || ty->kind == TY_VECTOR)
                sb_puts(out, "}");
            sb_puts(out, "}");
        }
        sb_free(&tb);
        return true;
    }

    case KR_RANGE: {
        StrBuf tb = { 0 };
        msl_type_name(m, rv.type, &tb);
        sb_printf(out, "%s{", tb.data);
        emit_operand(m, b, ops[0], out);
        sb_puts(out, ", ");
        emit_operand(m, b, ops[1], out);
        sb_printf(out, ", %s}", (rv.flags & KRF_INCLUSIVE) ? "true" : "false");
        sb_free(&tb);
        return true;
    }

    case KR_REF: {
        sb_puts(out, "(&(");
        emit_place(m, b, rv.place, out);
        sb_puts(out, "))");
        return true;
    }

    case KR_LEN: {
        TypeId ot = unwrap_distinct(m->c, ops[0].type);
        const Type *oty = type_get(m->c, ot);
        if (oty->kind == TY_ARRAY || oty->kind == TY_VECTOR)
            sb_printf(out, "(ulong)(%lluULL)", (unsigned long long)oty->n);
        else if (oty->kind == TY_SLICE && m->need_tile_bounds &&
                 (ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) &&
                 ops[0].place.base_kind == KB_LOCAL && ops[0].place.nproj == 0)
            sb_printf(out, "_len_%u", ops[0].place.base);
        else
            sb_puts(out, "(ulong)(0ULL)");
        return true;
    }

    case KR_GPU_OP: {
        switch ((KirGpuOp)rv.op) {
        case KG_SUBGROUP_SUM:
            sb_puts(out, "simd_sum(");
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ")");
            return true;
        case KG_SUBGROUP_MAX:
            sb_puts(out, "simd_max(");
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ")");
            return true;
        case KG_SUBGROUP_MIN:
            sb_puts(out, "simd_min(");
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ")");
            return true;
        case KG_SUBGROUP_BROADCAST:
            m->need_broadcast = true;
            sb_puts(out, "_bhop_broadcast(");
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ", ");
            emit_operand(m, b, ops[1], out);
            sb_puts(out, ")");
            return true;
        case KG_SUBGROUP_COUNT:
            sb_puts(out, "simd_sum((uint)((");
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ") != 0))");
            return true;
        case KG_SUBGROUP_PREFIX_COUNT:
            sb_puts(out, "simd_prefix_exclusive_sum((uint)((");
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ") != 0))");
            return true;
        case KG_WORKGROUP_SUM:
        case KG_WORKGROUP_MAX:
        case KG_WORKGROUP_MIN: {
            m->need_block_sum = true;
            m->need_simd_lane = true;
            m->need_simd_group = true;
            m->need_simd_groups = true;
            const char *fn = rv.op == KG_WORKGROUP_SUM ? "_bhop_wg_sum"
                           : (rv.op == KG_WORKGROUP_MAX ? "_bhop_wg_max" : "_bhop_wg_min");
            sb_printf(out, "%s(", fn);
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ", _simd_lane, _simd_group, _simd_groups, _bhop_bsum)");
            return true;
        }
        case KG_WG_ID_X:        m->need_tg_id = true;     sb_puts(out, "(_tg_id.x)"); return true;
        case KG_WG_ID_Y:        m->need_tg_id = true;     sb_puts(out, "(_tg_id.y)"); return true;
        case KG_WG_ID_Z:        m->need_tg_id = true;     sb_puts(out, "(_tg_id.z)"); return true;
        case KG_WG_LOCAL_ID_X:  m->need_tid = true;       sb_puts(out, "(_tid.x)"); return true;
        case KG_WG_LOCAL_ID_Y:  m->need_tid = true;       sb_puts(out, "(_tid.y)"); return true;
        case KG_WG_LOCAL_ID_Z:  m->need_tid = true;       sb_puts(out, "(_tid.z)"); return true;
        case KG_WG_LOCAL_INDEX: m->need_tid_idx = true;   sb_puts(out, "(_tid_idx)"); return true;
        case KG_WG_SIZE_X:      m->need_tg_size = true;   sb_puts(out, "(_tg_size.x)"); return true;
        case KG_WG_SIZE_Y:      m->need_tg_size = true;   sb_puts(out, "(_tg_size.y)"); return true;
        case KG_WG_SIZE_Z:      m->need_tg_size = true;   sb_puts(out, "(_tg_size.z)"); return true;
        case KG_SG_LANE:        m->need_simd_lane = true; sb_puts(out, "(_simd_lane)"); return true;
        case KG_SG_INDEX:       m->need_simd_group = true; sb_puts(out, "(_simd_group)"); return true;
        case KG_WG_SUBGROUP_COUNT: m->need_simd_groups = true; sb_puts(out, "(_simd_groups)"); return true;
        case KG_SG_SIZE:        m->need_simd_size = true; sb_puts(out, "(_simd_size)"); return true;
        default: return false;
        }
        return false;
    }

    case KR_LANES: {
        switch ((KirLaneOp)rv.op) {
        case KL_SQRT:
        case KL_ABS:
        case KL_FLOOR: {
            const char *fn = rv.op == KL_SQRT ? "sqrt" : (rv.op == KL_ABS ? "fabs" : "floor");
            sb_printf(out, "%s(", fn);
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ")");
            return true;
        }
        case KL_MIN:
        case KL_MAX: {
            const char *fn = rv.op == KL_MIN ? "fmin" : "fmax";
            sb_printf(out, "%s(", fn);
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ", ");
            emit_operand(m, b, ops[1], out);
            sb_puts(out, ")");
            return true;
        }
        case KL_BLEND:
            sb_puts(out, "select(");
            emit_operand(m, b, ops[2], out);
            sb_puts(out, ", ");
            emit_operand(m, b, ops[1], out);
            sb_puts(out, ", ");
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ")");
            return true;
        case KL_ALL:
            sb_puts(out, "all(");
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ")");
            return true;
        case KL_ANY:
            sb_puts(out, "any(");
            emit_operand(m, b, ops[0], out);
            sb_puts(out, ")");
            return true;
        case KL_LOAD: {
            const Type *vty = type_get(m->c, unwrap_distinct(m->c, rv.type));
            StrBuf tb = { 0 }, s0 = { 0 }, idx = { 0 };
            msl_type_name(m, rv.type, &tb);
            emit_operand(m, b, ops[0], &s0);
            emit_operand(m, b, ops[1], &idx);
            if (vty->kind == TY_VECTOR && vty->n <= 4) {
                sb_printf(out, "%s(", tb.data);
                for (uint64_t i = 0; i < vty->n; i++) {
                    if (i) sb_puts(out, ", ");
                    sb_printf(out, "(%s)[(%s) + %llu]", s0.data, idx.data, (unsigned long long)i);
                }
                sb_puts(out, ")");
            } else {
                sb_printf(out, "%s{{", tb.data);
                for (uint64_t i = 0; i < vty->n; i++) {
                    if (i) sb_puts(out, ", ");
                    sb_printf(out, "(%s)[(%s) + %llu]", s0.data, idx.data, (unsigned long long)i);
                }
                sb_puts(out, "}}");
            }
            sb_free(&tb);
            sb_free(&s0);
            sb_free(&idx);
            return true;
        }
        default:
            return false;
        }
    }

    case KR_CALL: {
        if (ops[0].kind != KO_FN)
            return false;
        const char *math_fn = map_std_math_call(m->c, ops[0].decl, rv.type);
        if (math_fn) {
            if (strcmp(math_fn, "_bhop_hypot") == 0 && rv.nops == 3) {
                const char *vty = (unwrap_distinct(m->c, rv.type) == TY_F16) ? "half2" : "float2";
                sb_printf(out, "length(%s(", vty);
                emit_operand(m, b, ops[1], out);
                sb_puts(out, ", ");
                emit_operand(m, b, ops[2], out);
                sb_puts(out, "))");
                return true;
            }
            sb_printf(out, "%s(", math_fn);
            for (uint32_t i = 1; i < rv.nops; i++) {
                if (i > 1) sb_puts(out, ", ");
                emit_operand(m, b, ops[i], out);
            }
            sb_puts(out, ")");
            return true;
        }
        const KirBody *callee = find_body_by_inst(m->kp, ops[0].inst);
        if (!callee || !decl_is_kernel(m->c, callee->fn))
            return false;
        if (!emit_helper_fn(m, callee))
            return false;
        uint32_t creqs = msl_body_reqs(m, callee);
        msl_apply_reqs(m, creqs);
        sb_printf(out, "_kfn_%u(", callee->inst);
        bool need_comma = false;
        for (uint32_t i = 1; i < rv.nops; i++) {
            if (need_comma) sb_puts(out, ", ");
            emit_operand(m, b, ops[i], out);
            need_comma = true;
            if ((creqs & MREQ_TILE_BOUNDS) && i <= callee->nparams &&
                type_get(m->c, unwrap_distinct(m->c, callee->locals.items[i].type))->kind == TY_SLICE) {
                if ((ops[i].kind != KO_COPY && ops[i].kind != KO_MOVE) ||
                    ops[i].place.base_kind != KB_LOCAL || ops[i].place.nproj != 0)
                    return false;
                sb_printf(out, ", _len_%u", ops[i].place.base);
            }
        }
        msl_emit_req_args(creqs, &need_comma, out);
        for (uint32_t wi = 0; wi < m->wg_helpers.len; wi++) {
            if (need_comma) sb_puts(out, ", ");
            sb_printf(out, "_wg_%u_%u", m->wg_helpers.items[wi].inst, m->wg_helpers.items[wi].local);
            need_comma = true;
        }
        sb_puts(out, ")");
        return true;
    }

    default:
        return false;
    }
}

static bool emit_msl_tile_op(MslCtx *m, const KirBody *b, const KirStmt *st, const char *indent, StrBuf *out)
{
    Compiler *c = m->c;
    const KirRvalue rv = st->rv;
    const KirOperand *ops = b->operands.items + rv.first_op;
    StrBuf dst = { 0 };
    if (unwrap_distinct(c, st->place.type) != TY_VOID)
        emit_place(m, b, st->place, &dst);

    switch ((KirGpuOp)rv.op) {
    case KG_TILE_ZERO:
    case KG_TILE_FILL: {
        TypeId tt = unwrap_distinct(c, rv.type);
        const char *es = msl_scalar_type(c, type_elem(c, tt));
        uint32_t subs = (type_tile_rows(c, tt) / 8u) * (type_tile_cols(c, tt) / 8u);
        StrBuf val = { 0 };
        if (rv.op == KG_TILE_FILL)
            emit_operand(m, b, ops[0], &val);
        sb_printf(out, "%sfor (uint _ti = 0; _ti < %u; _ti++) (%s).s[_ti] = make_filled_simdgroup_matrix<%s, 8, 8>((%s)%s);\n",
                  indent, subs, dst.data, es, es, rv.op == KG_TILE_FILL ? val.data : "0");
        sb_free(&val);
        sb_free(&dst);
        return true;
    }
    case KG_TILE_LOAD: {
        m->need_tile_bounds = true;
        if ((ops[0].kind != KO_COPY && ops[0].kind != KO_MOVE) ||
            ops[0].place.base_kind != KB_LOCAL || ops[0].place.nproj != 0) {
            sb_free(&dst);
            return false;
        }
        uint32_t src_l = ops[0].place.base;
        TypeId tt = unwrap_distinct(c, rv.type);
        uint32_t rows = type_tile_rows(c, tt), cols = type_tile_cols(c, tt);
        uint32_t bm = rows / 8u, bn = cols / 8u;
        StrBuf src = { 0 }, off = { 0 }, str = { 0 };
        emit_operand(m, b, ops[0], &src);
        emit_operand(m, b, ops[1], &off);
        emit_operand(m, b, ops[2], &str);
        sb_printf(out, "%s{\n", indent);
        sb_printf(out, "%s    ulong _off = (ulong)(%s), _str = (ulong)(%s);\n", indent, off.data, str.data);
        sb_printf(out, "%s    if (!_bhop_tile_bounds_ok(_off, _str, %uul, %uul, _len_%u)) {\n", indent, rows, cols, src_l);
        sb_printf(out, "%s        atomic_fetch_or_explicit(_bhop_status, 1u, memory_order_relaxed);\n", indent);
        sb_printf(out, "%s    } else {\n", indent);
        sb_printf(out, "%s        for (uint _bi = 0; _bi < %u; _bi++) for (uint _bj = 0; _bj < %u; _bj++)\n", indent, bm, bn);
        sb_printf(out, "%s            simdgroup_load((%s).s[_bi * %u + _bj], (%s) + _off + (ulong)(_bi * 8) * _str + (ulong)(_bj * 8), _str);\n",
                  indent, dst.data, bn, src.data);
        sb_printf(out, "%s    }\n", indent);
        sb_printf(out, "%s}\n", indent);
        sb_free(&src); sb_free(&off); sb_free(&str); sb_free(&dst);
        return true;
    }
    case KG_TILE_LOAD_T:
    case KG_TILE_LOAD_PACKED:
    case KG_TILE_LOAD_T_PACKED: {
        m->need_tile_stg = true;
        m->need_simd_lane = true;
        m->need_simd_group = true;
        m->need_tile_bounds = true;
        if ((ops[0].kind != KO_COPY && ops[0].kind != KO_MOVE) ||
            ops[0].place.base_kind != KB_LOCAL || ops[0].place.nproj != 0) {
            sb_free(&dst);
            return false;
        }
        uint32_t src_l = ops[0].place.base;
        TypeId tt = unwrap_distinct(c, rv.type);
        TypeId el = type_elem(c, tt);
        const char *es = (el == TY_F16 || el == TY_I8) ? "half" : "float";
        uint32_t rows = type_tile_rows(c, tt), cols = type_tile_cols(c, tt);
        uint32_t bm = rows / 8u, bn = cols / 8u;
        bool trans = rv.op == KG_TILE_LOAD_T || rv.op == KG_TILE_LOAD_T_PACKED;
        bool packed = rv.op == KG_TILE_LOAD_PACKED || rv.op == KG_TILE_LOAD_T_PACKED;
        uint32_t mr = trans ? cols : rows, mc = (trans ? rows : cols) / (packed ? 4u : 1u);
        StrBuf src = { 0 }, off = { 0 }, str = { 0 };
        emit_operand(m, b, ops[0], &src);
        emit_operand(m, b, ops[1], &off);
        emit_operand(m, b, ops[2], &str);
        sb_printf(out, "%s{\n", indent);
        sb_printf(out, "%s    threadgroup %s *_stg = (threadgroup %s *)(_bhop_tile_stg + _simd_group * 64);\n", indent, es, es);
        sb_printf(out, "%s    ulong _off = (ulong)(%s), _str = (ulong)(%s);\n", indent, off.data, str.data);
        sb_printf(out, "%s    if (!_bhop_tile_bounds_ok(_off, _str, %uul, %uul, _len_%u)) {\n", indent, mr, mc, src_l);
        sb_printf(out, "%s        atomic_fetch_or_explicit(_bhop_status, 1u, memory_order_relaxed);\n", indent);
        sb_printf(out, "%s    } else {\n", indent);
        sb_printf(out, "%s        for (uint _bi = 0; _bi < %u; _bi++) for (uint _bj = 0; _bj < %u; _bj++) {\n", indent, bm, bn);
        sb_printf(out, "%s            for (uint _idx = _simd_lane; _idx < 64; _idx += 32) {\n", indent);
        sb_printf(out, "%s                uint _tr = _bi * 8 + (_idx >> 3), _tc = _bj * 8 + (_idx & 7);\n", indent);
        if (packed) {
            const char *sr = trans ? "_tc" : "_tr";
            const char *sc = trans ? "_tr" : "_tc";
            sb_printf(out, "%s                uint _pw = (%s)[_off + (ulong)%s * _str + (ulong)(%s >> 2)];\n", indent, src.data, sr, sc);
            sb_printf(out, "%s                _stg[_idx] = (%s)((char)((_pw >> ((%s & 3u) * 8u)) & 0xffu));\n", indent, es, sc);
        } else {
            sb_printf(out, "%s                _stg[_idx] = (%s)((%s)[_off + (ulong)_tc * _str + (ulong)_tr]);\n", indent, es, src.data);
        }
        sb_printf(out, "%s            }\n", indent);
        sb_printf(out, "%s            simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s            simdgroup_load((%s).s[_bi * %u + _bj], _stg, 8);\n", indent, dst.data, bn);
        sb_printf(out, "%s        }\n", indent);
        sb_printf(out, "%s    }\n", indent);
        sb_printf(out, "%s}\n", indent);
        sb_free(&src); sb_free(&off); sb_free(&str); sb_free(&dst);
        return true;
    }
    case KG_TILE_LOAD_OR:
    case KG_TILE_LOAD_T_OR: {
        m->need_tile_stg = true;
        m->need_simd_lane = true;
        m->need_simd_group = true;
        m->need_tile_bounds = true;
        if ((ops[0].kind != KO_COPY && ops[0].kind != KO_MOVE) ||
            ops[0].place.base_kind != KB_LOCAL || ops[0].place.nproj != 0) {
            sb_free(&dst);
            return false;
        }
        uint32_t src_l = ops[0].place.base;
        TypeId tt = unwrap_distinct(c, rv.type);
        TypeId el = type_elem(c, tt);
        const char *es = (el == TY_F16 || el == TY_I8) ? "half" : "float";
        uint32_t rows = type_tile_rows(c, tt), cols = type_tile_cols(c, tt);
        uint32_t bm = rows / 8u, bn = cols / 8u;
        bool trans = rv.op == KG_TILE_LOAD_T_OR;
        uint32_t mr = trans ? cols : rows, mc = trans ? rows : cols;
        StrBuf src = { 0 }, off = { 0 }, str = { 0 }, vr = { 0 }, vc = { 0 }, pad = { 0 };
        emit_operand(m, b, ops[0], &src);
        emit_operand(m, b, ops[1], &off);
        emit_operand(m, b, ops[2], &str);
        emit_operand(m, b, ops[3], &vr);
        emit_operand(m, b, ops[4], &vc);
        emit_operand(m, b, ops[5], &pad);
        sb_printf(out, "%s{\n", indent);
        sb_printf(out, "%s    threadgroup %s *_stg = (threadgroup %s *)(_bhop_tile_stg + _simd_group * 64);\n", indent, es, es);
        sb_printf(out, "%s    ulong _off = (ulong)(%s), _str = (ulong)(%s), _vr = (ulong)(%s), _vc = (ulong)(%s);\n",
                  indent, off.data, str.data, vr.data, vc.data);
        sb_printf(out, "%s    ulong _ar = min(%uul, _vr), _ac = min(%uul, _vc);\n", indent, mr, mc);
        sb_printf(out, "%s    %s _pad = (%s)(%s);\n", indent, es, es, pad.data);
        sb_printf(out, "%s    if (!_bhop_tile_bounds_ok(_off, _str, _ar, _ac, _len_%u)) {\n", indent, src_l);
        sb_printf(out, "%s        atomic_fetch_or_explicit(_bhop_status, 1u, memory_order_relaxed);\n", indent);
        sb_printf(out, "%s    } else if (_ar == 0ul || _ac == 0ul) {\n", indent);
        sb_printf(out, "%s        for (uint _ti = 0; _ti < %u; _ti++) (%s).s[_ti] = make_filled_simdgroup_matrix<%s, 8, 8>(_pad);\n",
                  indent, bm * bn, dst.data, es);
        sb_printf(out, "%s    } else {\n", indent);
        sb_printf(out, "%s        for (uint _bi = 0; _bi < %u; _bi++) for (uint _bj = 0; _bj < %u; _bj++) {\n", indent, bm, bn);
        sb_printf(out, "%s            for (uint _idx = _simd_lane; _idx < 64; _idx += 32) {\n", indent);
        sb_printf(out, "%s                uint _tr = _bi * 8 + (_idx >> 3), _tc = _bj * 8 + (_idx & 7);\n", indent);
        if (trans)
            sb_printf(out, "%s                _stg[_idx] = ((ulong)_tc < _vr && (ulong)_tr < _vc) ? (%s)((%s)[_off + (ulong)_tc * _str + (ulong)_tr]) : _pad;\n", indent, es, src.data);
        else
            sb_printf(out, "%s                _stg[_idx] = ((ulong)_tr < _vr && (ulong)_tc < _vc) ? (%s)((%s)[_off + (ulong)_tr * _str + (ulong)_tc]) : _pad;\n", indent, es, src.data);
        sb_printf(out, "%s            }\n", indent);
        sb_printf(out, "%s            simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s            simdgroup_load((%s).s[_bi * %u + _bj], _stg, 8);\n", indent, dst.data, bn);
        sb_printf(out, "%s            simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s        }\n", indent);
        sb_printf(out, "%s    }\n", indent);
        sb_printf(out, "%s}\n", indent);
        sb_free(&src); sb_free(&off); sb_free(&str); sb_free(&vr); sb_free(&vc); sb_free(&pad); sb_free(&dst);
        return true;
    }
    case KG_TILE_STORE: {
        m->need_tile_bounds = true;
        if ((ops[1].kind != KO_COPY && ops[1].kind != KO_MOVE) ||
            ops[1].place.base_kind != KB_LOCAL || ops[1].place.nproj != 0) {
            sb_free(&dst);
            return false;
        }
        uint32_t dp_l = ops[1].place.base;
        TypeId tt = unwrap_distinct(c, ops[0].type);
        uint32_t rows = type_tile_rows(c, tt), cols = type_tile_cols(c, tt);
        uint32_t bm = rows / 8u, bn = cols / 8u;
        StrBuf tv = { 0 }, dp = { 0 }, off = { 0 }, str = { 0 };
        emit_operand(m, b, ops[0], &tv);
        emit_operand(m, b, ops[1], &dp);
        emit_operand(m, b, ops[2], &off);
        emit_operand(m, b, ops[3], &str);
        sb_printf(out, "%s{\n", indent);
        sb_printf(out, "%s    ulong _off = (ulong)(%s), _str = (ulong)(%s);\n", indent, off.data, str.data);
        sb_printf(out, "%s    if (!_bhop_tile_bounds_ok(_off, _str, %uul, %uul, _len_%u)) {\n", indent, rows, cols, dp_l);
        sb_printf(out, "%s        atomic_fetch_or_explicit(_bhop_status, 1u, memory_order_relaxed);\n", indent);
        sb_printf(out, "%s    } else {\n", indent);
        sb_printf(out, "%s        for (uint _bi = 0; _bi < %u; _bi++) for (uint _bj = 0; _bj < %u; _bj++)\n", indent, bm, bn);
        sb_printf(out, "%s            simdgroup_store((%s).s[_bi * %u + _bj], (%s) + _off + (ulong)(_bi * 8) * _str + (ulong)(_bj * 8), _str);\n",
                  indent, tv.data, bn, dp.data);
        sb_printf(out, "%s    }\n", indent);
        sb_printf(out, "%s}\n", indent);
        sb_free(&tv); sb_free(&dp); sb_free(&off); sb_free(&str); sb_free(&dst);
        return true;
    }
    case KG_TILE_STORE_BOUNDS: {
        m->need_tile_stg = true;
        m->need_simd_lane = true;
        m->need_simd_group = true;
        m->need_tile_bounds = true;
        if ((ops[1].kind != KO_COPY && ops[1].kind != KO_MOVE) ||
            ops[1].place.base_kind != KB_LOCAL || ops[1].place.nproj != 0) {
            sb_free(&dst);
            return false;
        }
        uint32_t dp_l = ops[1].place.base;
        TypeId tt = unwrap_distinct(c, ops[0].type);
        const char *es = msl_scalar_type(c, type_elem(c, tt));
        uint32_t rows = type_tile_rows(c, tt), cols = type_tile_cols(c, tt);
        uint32_t bm = rows / 8u, bn = cols / 8u;
        StrBuf tv = { 0 }, dp = { 0 }, off = { 0 }, str = { 0 }, vr = { 0 }, vc = { 0 };
        emit_operand(m, b, ops[0], &tv);
        emit_operand(m, b, ops[1], &dp);
        emit_operand(m, b, ops[2], &off);
        emit_operand(m, b, ops[3], &str);
        emit_operand(m, b, ops[4], &vr);
        emit_operand(m, b, ops[5], &vc);
        sb_printf(out, "%s{\n", indent);
        sb_printf(out, "%s    threadgroup %s *_stg = (threadgroup %s *)(_bhop_tile_stg + _simd_group * 64);\n", indent, es, es);
        sb_printf(out, "%s    ulong _off = (ulong)(%s), _str = (ulong)(%s), _vr = (ulong)(%s), _vc = (ulong)(%s);\n",
                  indent, off.data, str.data, vr.data, vc.data);
        sb_printf(out, "%s    ulong _ar = min(%uul, _vr), _ac = min(%uul, _vc);\n", indent, rows, cols);
        sb_printf(out, "%s    if (!_bhop_tile_bounds_ok(_off, _str, _ar, _ac, _len_%u)) {\n", indent, dp_l);
        sb_printf(out, "%s        atomic_fetch_or_explicit(_bhop_status, 1u, memory_order_relaxed);\n", indent);
        sb_printf(out, "%s    } else if (_ar > 0ul && _ac > 0ul) {\n", indent);
        sb_printf(out, "%s        for (uint _bi = 0; _bi < %u; _bi++) for (uint _bj = 0; _bj < %u; _bj++) {\n", indent, bm, bn);
        sb_printf(out, "%s            simdgroup_store((%s).s[_bi * %u + _bj], _stg, 8);\n", indent, tv.data, bn);
        sb_printf(out, "%s            simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s            for (uint _idx = _simd_lane; _idx < 64; _idx += 32) {\n", indent);
        sb_printf(out, "%s                uint _tr = _bi * 8 + (_idx >> 3), _tc = _bj * 8 + (_idx & 7);\n", indent);
        sb_printf(out, "%s                if ((ulong)_tr < _vr && (ulong)_tc < _vc) (%s)[_off + (ulong)_tr * _str + (ulong)_tc] = _stg[_idx];\n", indent, dp.data);
        sb_printf(out, "%s            }\n", indent);
        sb_printf(out, "%s            simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s        }\n", indent);
        sb_printf(out, "%s    }\n", indent);
        sb_printf(out, "%s}\n", indent);
        sb_free(&tv); sb_free(&dp); sb_free(&off); sb_free(&str); sb_free(&vr); sb_free(&vc); sb_free(&dst);
        return true;
    }
    case KG_TILE_MMA: {
        TypeId ta = unwrap_distinct(c, ops[0].type), tc = unwrap_distinct(c, rv.type);
        uint32_t bm = type_tile_rows(c, tc) / 8u, bn = type_tile_cols(c, tc) / 8u, bk = type_tile_cols(c, ta) / 8u;
        StrBuf oa = { 0 }, ob = { 0 }, oc = { 0 }, tct = { 0 };
        emit_operand(m, b, ops[0], &oa);
        emit_operand(m, b, ops[1], &ob);
        emit_operand(m, b, ops[2], &oc);
        msl_type_name(m, tc, &tct);
        sb_printf(out, "%s{\n", indent);
        sb_printf(out, "%s    %s _acc = %s;\n", indent, tct.data, oc.data);
        sb_printf(out, "%s    for (uint _bi = 0; _bi < %u; _bi++) for (uint _bj = 0; _bj < %u; _bj++) for (uint _bk = 0; _bk < %u; _bk++)\n",
                  indent, bm, bn, bk);
        sb_printf(out, "%s        simdgroup_multiply_accumulate(_acc.s[_bi * %u + _bj], (%s).s[_bi * %u + _bk], (%s).s[_bk * %u + _bj], _acc.s[_bi * %u + _bj]);\n",
                  indent, bn, oa.data, bk, ob.data, bn, bn);
        sb_printf(out, "%s    %s = _acc;\n", indent, dst.data);
        sb_printf(out, "%s}\n", indent);
        sb_free(&oa); sb_free(&ob); sb_free(&oc); sb_free(&tct); sb_free(&dst);
        return true;
    }
    case KG_TILE_ROW_MAX:
    case KG_TILE_ROW_SUM: {
        m->need_tile_stg = true;
        m->need_simd_group = true;
        TypeId tt = unwrap_distinct(c, ops[0].type);
        uint32_t rows = type_tile_rows(c, tt), cols = type_tile_cols(c, tt);
        uint32_t bm = rows / 8u, bn = cols / 8u;
        StrBuf tv = { 0 };
        emit_operand(m, b, ops[0], &tv);
        sb_printf(out, "%s{\n", indent);
        sb_printf(out, "%s    threadgroup float *_stg = _bhop_tile_stg + _simd_group * 64;\n", indent);
        sb_printf(out, "%s    for (uint _bi = 0; _bi < %u; _bi++) {\n", indent, bm);
        sb_printf(out, "%s        for (uint _bj = 0; _bj < %u; _bj++) {\n", indent, bn);
        sb_printf(out, "%s            simdgroup_store((%s).s[_bi * %u + _bj], _stg, 8);\n", indent, tv.data, bn);
        sb_printf(out, "%s            simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s            for (uint _r = 0; _r < 8; _r++) {\n", indent);
        if (rv.op == KG_TILE_ROW_MAX) {
            sb_printf(out, "%s                float _acc = (_bj == 0) ? _stg[_r * 8] : (%s).v[_bi * 8 + _r];\n", indent, dst.data);
            sb_printf(out, "%s                for (uint _c = 0; _c < 8; _c++) _acc = max(_acc, _stg[_r * 8 + _c]);\n", indent);
        } else {
            sb_printf(out, "%s                float _acc = (_bj == 0) ? 0.0f : (%s).v[_bi * 8 + _r];\n", indent, dst.data);
            sb_printf(out, "%s                for (uint _c = 0; _c < 8; _c++) _acc += _stg[_r * 8 + _c];\n", indent);
        }
        sb_printf(out, "%s                (%s).v[_bi * 8 + _r] = _acc;\n", indent, dst.data);
        sb_printf(out, "%s            }\n", indent);
        sb_printf(out, "%s            simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s        }\n", indent);
        sb_printf(out, "%s    }\n", indent);
        sb_printf(out, "%s}\n", indent);
        sb_free(&tv); sb_free(&dst);
        return true;
    }
    case KG_TILE_SCALE:
    case KG_TILE_SUB_ROWS:
    case KG_TILE_MUL_ROWS:
    case KG_TILE_MUL_COLS:
    case KG_TILE_MUL_ROWS_SLICE:
    case KG_TILE_MUL_COLS_SLICE:
    case KG_TILE_ADD:
    case KG_TILE_EXP:
    case KG_TILE_MASK_CAUSAL: {
        m->need_tile_stg = true;
        m->need_simd_lane = true;
        m->need_simd_group = true;
        TypeId tt = unwrap_distinct(c, rv.type);
        uint32_t rows = type_tile_rows(c, tt), cols = type_tile_cols(c, tt);
        uint32_t bm = rows / 8u, bn = cols / 8u;
        StrBuf tv = { 0 };
        emit_operand(m, b, ops[0], &tv);
        sb_printf(out, "%s{\n", indent);
        sb_printf(out, "%s    threadgroup float *_stg = _bhop_tile_stg + _simd_group * 64;\n", indent);
        StrBuf s = { 0 }, v = { 0 }, qr0 = { 0 }, kc0 = { 0 }, vcols = { 0 }, fill = { 0 };
        if (rv.op == KG_TILE_SCALE) {
            emit_operand(m, b, ops[1], &s);
            sb_printf(out, "%s    float _sc = (float)(%s);\n", indent, s.data);
        } else if (rv.op == KG_TILE_SUB_ROWS || rv.op == KG_TILE_MUL_ROWS || rv.op == KG_TILE_MUL_COLS || rv.op == KG_TILE_ADD) {
            emit_operand(m, b, ops[1], &v);
        } else if (rv.op == KG_TILE_MUL_ROWS_SLICE || rv.op == KG_TILE_MUL_COLS_SLICE) {
            emit_operand(m, b, ops[1], &v);
            emit_operand(m, b, ops[2], &s);
            sb_printf(out, "%s    ulong _soff = (ulong)(%s);\n", indent, s.data);
        } else if (rv.op == KG_TILE_MASK_CAUSAL) {
            emit_operand(m, b, ops[1], &qr0);
            emit_operand(m, b, ops[2], &kc0);
            emit_operand(m, b, ops[3], &vcols);
            emit_operand(m, b, ops[4], &fill);
            sb_printf(out, "%s    ulong _qr0 = (ulong)(%s), _kc0 = (ulong)(%s), _vc = (ulong)(%s);\n",
                      indent, qr0.data, kc0.data, vcols.data);
            sb_printf(out, "%s    float _fl = (float)(%s);\n", indent, fill.data);
        }
        sb_printf(out, "%s    for (uint _bi = 0; _bi < %u; _bi++) for (uint _bj = 0; _bj < %u; _bj++) {\n", indent, bm, bn);
        sb_printf(out, "%s        simdgroup_store((%s).s[_bi * %u + _bj], _stg, 8);\n", indent, tv.data, bn);
        sb_printf(out, "%s        simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        if (rv.op == KG_TILE_SCALE) {
            sb_printf(out, "%s        for (uint _idx = _simd_lane; _idx < 64; _idx += 32) _stg[_idx] *= _sc;\n", indent);
        } else if (rv.op == KG_TILE_SUB_ROWS || rv.op == KG_TILE_MUL_ROWS) {
            sb_printf(out, "%s        for (uint _idx = _simd_lane; _idx < 64; _idx += 32) _stg[_idx] %s= (%s).v[_bi * 8 + (_idx >> 3)];\n",
                      indent, rv.op == KG_TILE_SUB_ROWS ? "-" : "*", v.data);
        } else if (rv.op == KG_TILE_MUL_COLS) {
            sb_printf(out, "%s        for (uint _idx = _simd_lane; _idx < 64; _idx += 32) _stg[_idx] *= (%s).v[_bj * 8 + (_idx & 7)];\n",
                      indent, v.data);
        } else if (rv.op == KG_TILE_MUL_ROWS_SLICE) {
            sb_printf(out, "%s        for (uint _idx = _simd_lane; _idx < 64; _idx += 32) _stg[_idx] *= (%s)[_soff + (ulong)(_bi * 8 + (_idx >> 3))];\n",
                      indent, v.data);
        } else if (rv.op == KG_TILE_MUL_COLS_SLICE) {
            sb_printf(out, "%s        for (uint _idx = _simd_lane; _idx < 64; _idx += 32) _stg[_idx] *= (%s)[_soff + (ulong)(_bj * 8 + (_idx & 7))];\n",
                      indent, v.data);
        } else if (rv.op == KG_TILE_ADD) {
            sb_printf(out, "%s        float _a0 = _stg[_simd_lane], _a1 = _stg[_simd_lane + 32];\n", indent);
            sb_printf(out, "%s        simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
            sb_printf(out, "%s        simdgroup_store((%s).s[_bi * %u + _bj], _stg, 8);\n", indent, v.data, bn);
            sb_printf(out, "%s        simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
            sb_printf(out, "%s        _stg[_simd_lane] += _a0; _stg[_simd_lane + 32] += _a1;\n", indent);
        } else if (rv.op == KG_TILE_EXP) {
            sb_printf(out, "%s        for (uint _idx = _simd_lane; _idx < 64; _idx += 32) _stg[_idx] = exp(_stg[_idx]);\n", indent);
        } else {
            sb_printf(out, "%s        for (uint _idx = _simd_lane; _idx < 64; _idx += 32) {\n", indent);
            sb_printf(out, "%s            uint _tr = _bi * 8 + (_idx >> 3), _tc = _bj * 8 + (_idx & 7);\n", indent);
            sb_printf(out, "%s            if (_kc0 + (ulong)_tc > _qr0 + (ulong)_tr || (ulong)_tc >= _vc) _stg[_idx] = _fl;\n", indent);
            sb_printf(out, "%s        }\n", indent);
        }
        sb_printf(out, "%s        simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s        simdgroup_load((%s).s[_bi * %u + _bj], _stg, 8);\n", indent, dst.data, bn);
        sb_printf(out, "%s        simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s    }\n", indent);
        sb_printf(out, "%s}\n", indent);
        sb_free(&s); sb_free(&v); sb_free(&qr0); sb_free(&kc0); sb_free(&vcols); sb_free(&fill);
        sb_free(&tv); sb_free(&dst);
        return true;
    }
    case KG_TILE_CAST_F32: {
        TypeId tt = unwrap_distinct(c, rv.type);
        uint32_t bm = type_tile_rows(c, tt) / 8u, bn = type_tile_cols(c, tt) / 8u;
        StrBuf tv = { 0 };
        emit_operand(m, b, ops[0], &tv);
        sb_printf(out, "%sfor (uint _ti = 0; _ti < %u; _ti++) (%s).s[_ti] = (%s).s[_ti];\n",
                  indent, bm * bn, dst.data, tv.data);
        sb_free(&tv); sb_free(&dst);
        return true;
    }
    case KG_TILE_CAST_F16: {
        m->need_tile_stg = true;
        m->need_simd_lane = true;
        m->need_simd_group = true;
        TypeId tt = unwrap_distinct(c, rv.type);
        uint32_t rows = type_tile_rows(c, tt), cols = type_tile_cols(c, tt);
        uint32_t bm = rows / 8u, bn = cols / 8u;
        StrBuf tv = { 0 };
        emit_operand(m, b, ops[0], &tv);
        sb_printf(out, "%s{\n", indent);
        sb_printf(out, "%s    threadgroup float *_stg = _bhop_tile_stg + _simd_group * 64;\n", indent);
        sb_printf(out, "%s    threadgroup half *_hstg = (threadgroup half *)_stg;\n", indent);
        sb_printf(out, "%s    for (uint _bi = 0; _bi < %u; _bi++) for (uint _bj = 0; _bj < %u; _bj++) {\n", indent, bm, bn);
        sb_printf(out, "%s        simdgroup_store((%s).s[_bi * %u + _bj], _stg, 8);\n", indent, tv.data, bn);
        sb_printf(out, "%s        simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s        half _h0 = (half)_stg[_simd_lane], _h1 = (half)_stg[_simd_lane + 32];\n", indent);
        sb_printf(out, "%s        simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s        _hstg[_simd_lane] = _h0; _hstg[_simd_lane + 32] = _h1;\n", indent);
        sb_printf(out, "%s        simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s        simdgroup_load((%s).s[_bi * %u + _bj], _hstg, 8);\n", indent, dst.data, bn);
        sb_printf(out, "%s        simdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
        sb_printf(out, "%s    }\n", indent);
        sb_printf(out, "%s}\n", indent);
        sb_free(&tv); sb_free(&dst);
        return true;
    }
    default:
        sb_free(&dst);
        return false;
    }
}

static bool emit_block_stmts(MslCtx *m, const KirBody *b, const KirBlock *blk, const char *indent, StrBuf *out)
{
    for (uint32_t si = 0; si < blk->stmts.len; si++) {
        const KirStmt *st = &blk->stmts.items[si];
        switch (st->kind) {
        case KS_ASSIGN: {
            if (st->rv.kind == KR_GPU_OP && st->rv.op == KG_SUBGROUP_BARRIER) {
                sb_printf(out, "%ssimdgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
                break;
            }
            if (st->rv.kind == KR_GPU_OP && st->rv.op >= KG_TILE_ZERO && st->rv.op <= KG_TILE_CAST_F16) {
                if (!emit_msl_tile_op(m, b, st, indent, out))
                    return false;
                break;
            }
            if (st->rv.kind == KR_SLICE) {
                if (st->place.base_kind != KB_LOCAL || st->place.nproj != 0 ||
                    st->rv.place.base_kind != KB_LOCAL || st->rv.place.nproj != 0 ||
                    st->rv.nops < 2)
                    return false;
                TypeId st_ty = unwrap_distinct(m->c, st->rv.place.type);
                if (type_get(m->c, st_ty)->kind != TY_SLICE)
                    return false;
                m->need_tile_bounds = true;
                const KirOperand *ops = b->operands.items + st->rv.first_op;
                StrBuf lo = { 0 }, hi = { 0 };
                emit_operand(m, b, ops[0], &lo);
                emit_operand(m, b, ops[1], &hi);
                uint32_t dst_l = st->place.base, src_l = st->rv.place.base;
                sb_printf(out, "%s{\n", indent);
                sb_printf(out, "%s    ulong _slo = (ulong)(%s), _shi = (ulong)(%s);\n", indent, lo.data, hi.data);
                sb_printf(out, "%s    if (_slo > _shi || _shi > _len_%u) {\n", indent, src_l);
                sb_printf(out, "%s        atomic_fetch_or_explicit(_bhop_status, 1u, memory_order_relaxed);\n", indent);
                sb_printf(out, "%s        _%u = _%u;\n", indent, dst_l, src_l);
                sb_printf(out, "%s        _len_%u = 0ul;\n", indent, dst_l);
                sb_printf(out, "%s    } else {\n", indent);
                sb_printf(out, "%s        _%u = _%u + _slo;\n", indent, dst_l, src_l);
                sb_printf(out, "%s        _len_%u = _shi - _slo;\n", indent, dst_l);
                sb_printf(out, "%s    }\n", indent);
                sb_printf(out, "%s}\n", indent);
                sb_free(&lo);
                sb_free(&hi);
                break;
            }
            if (st->rv.kind == KR_LANES && st->rv.op == KL_STORE) {
                const KirOperand *ops = b->operands.items + st->rv.first_op;
                const Type *vty = type_get(m->c, unwrap_distinct(m->c, ops[2].type));
                StrBuf s0 = { 0 }, idx = { 0 }, val = { 0 };
                emit_operand(m, b, ops[0], &s0);
                emit_operand(m, b, ops[1], &idx);
                emit_operand(m, b, ops[2], &val);
                static const char lanes[4] = { 'x', 'y', 'z', 'w' };
                for (uint64_t k = 0; k < vty->n; k++) {
                    if (vty->n <= 4)
                        sb_printf(out, "%s(%s)[(%s) + %llu] = (%s).%c;\n",
                                  indent, s0.data, idx.data, (unsigned long long)k, val.data, lanes[k]);
                    else
                        sb_printf(out, "%s(%s)[(%s) + %llu] = (%s).v[%llu];\n",
                                  indent, s0.data, idx.data, (unsigned long long)k, val.data, (unsigned long long)k);
                }
                sb_free(&s0);
                sb_free(&idx);
                sb_free(&val);
                break;
            }
            TypeId pt = unwrap_distinct(m->c, st->place.type);
            StrBuf rhs = { 0 };
            if (!emit_rvalue(m, b, st->rv, &rhs)) {
                sb_free(&rhs);
                return false;
            }
            if (pt == TY_VOID || pt == TY_NEVER) {
                if (strncmp(rhs.data, "threadgroup_barrier", 19) == 0 ||
                    strncmp(rhs.data, "simdgroup_", 10) == 0)
                    sb_printf(out, "%s%s;\n", indent, rhs.data);
                else
                    sb_printf(out, "%s(void)(%s);\n", indent, rhs.data);
            } else {
                StrBuf lhs = { 0 };
                emit_place(m, b, st->place, &lhs);
                sb_printf(out, "%s%s = %s;\n", indent, lhs.data, rhs.data);
                if (m->need_tile_bounds && type_get(m->c, pt)->kind == TY_SLICE &&
                    st->place.base_kind == KB_LOCAL && st->place.nproj == 0 &&
                    st->rv.kind == KR_USE && st->rv.nops == 1) {
                    const KirOperand *sop = &b->operands.items[st->rv.first_op];
                    if ((sop->kind == KO_COPY || sop->kind == KO_MOVE) &&
                        sop->place.base_kind == KB_LOCAL && sop->place.nproj == 0)
                        sb_printf(out, "%s_len_%u = _len_%u;\n", indent, st->place.base, sop->place.base);
                }
                sb_free(&lhs);
            }
            sb_free(&rhs);
            break;
        }
        case KS_BARRIER:
            sb_printf(out, "%sthreadgroup_barrier(mem_flags::mem_threadgroup);\n", indent);
            break;
        case KS_CHECK_BOUNDS:
        case KS_CHECK_SOME:
        case KS_STORAGE_DEAD:
        case KS_DROP:
        case KS_KPRINT:
        case KS_PANIC:
            break;
        default:
            return false;
        }
    }
    return true;
}

/* Recursively checks whether every path from `cur` reaches `merge_bb` within
 * `depth` steps without leaving the acyclic region (no loops, no returns). */
static bool can_inline_to(const KirBody *b, BlockId cur, BlockId merge_bb, int depth)
{
    if (cur == merge_bb)
        return true;
    if (depth > 16)
        return false;
    const KirBlock *blk = &b->blocks.items[cur];
    if (blk->term.kind == KT_GOTO)
        return can_inline_to(b, blk->term.target, merge_bb, depth + 1);
    if (blk->term.kind == KT_BRANCH)
        return can_inline_to(b, blk->term.target, merge_bb, depth + 1) &&
               can_inline_to(b, blk->term.other, merge_bb, depth + 1);
    return false;
}

/* Follows the first exit edge from `cur` to find a candidate merge block for an
 * acyclic if/else/match chain, returning UINT32_MAX if none fits. */
static BlockId find_common_merge(const KirBody *b, BlockId bi, BlockId t, BlockId f)
{
    if (t != bi && can_inline_to(b, t, f, 0))
        return f;
    if (f != bi && can_inline_to(b, f, t, 0))
        return t;
    /* Walk the goto target of `t` (common case: arm 0 jumps directly to the merge block). */
    BlockId cand = t;
    for (int step = 0; step < 4; step++) {
        const KirBlock *cb = &b->blocks.items[cand];
        if (cb->term.kind != KT_GOTO)
            break;
        cand = cb->term.target;
        if (cand != bi && can_inline_to(b, t, cand, 0) && can_inline_to(b, f, cand, 0))
            return cand;
    }
    /* Also try walking `f`. */
    cand = f;
    for (int step = 0; step < 4; step++) {
        const KirBlock *cb = &b->blocks.items[cand];
        if (cb->term.kind != KT_GOTO)
            break;
        cand = cb->term.target;
        if (cand != bi && can_inline_to(b, t, cand, 0) && can_inline_to(b, f, cand, 0))
            return cand;
    }
    return UINT32_MAX;
}

static bool emit_inline_to(MslCtx *m, const KirBody *b, BlockId cur, BlockId merge_bb, StrBuf *out)
{
    if (cur == merge_bb)
        return true;
    const KirBlock *blk = &b->blocks.items[cur];
    if (!emit_block_stmts(m, b, blk, "            ", out))
        return false;
    if (blk->term.kind == KT_GOTO)
        return emit_inline_to(m, b, blk->term.target, merge_bb, out);
    if (blk->term.kind == KT_BRANCH) {
        StrBuf cond = { 0 };
        emit_operand(m, b, b->operands.items[blk->term.first_op], &cond);
        sb_printf(out, "            if (%s) {\n", cond.data);
        sb_free(&cond);
        if (!emit_inline_to(m, b, blk->term.target, merge_bb, out))
            return false;
        if (blk->term.other != merge_bb) {
            sb_puts(out, "            } else {\n");
            if (!emit_inline_to(m, b, blk->term.other, merge_bb, out))
                return false;
        }
        sb_puts(out, "            }\n");
        return true;
    }
    return false;
}

/* Checks whether `cur` forms a structured loop body whose every path returns
 * to `header` (back-edge) or exits to `exit_bb` (no other exits, no nested
 * arbitrary cycles except structured inner loops up to `depth`). */
static bool can_inline_loop(const KirBody *b, BlockId cur, BlockId header, BlockId exit_bb, int depth)
{
    if (cur == header || cur == exit_bb)
        return true;
    if (depth > 18)
        return false;
    const KirBlock *blk = &b->blocks.items[cur];
    if (blk->term.kind == KT_GOTO)
        return can_inline_loop(b, blk->term.target, header, exit_bb, depth + 1);
    if (blk->term.kind == KT_BRANCH) {
        /* Allow an inner structured loop! */
        BlockId t = blk->term.target, f = blk->term.other;
        if (t != cur && f != cur) {
            if (can_inline_loop(b, t, cur, f, depth + 2) &&
                can_inline_loop(b, f, header, exit_bb, depth + 2))
                return true;
        }
        return can_inline_loop(b, t, header, exit_bb, depth + 1) &&
               can_inline_loop(b, f, header, exit_bb, depth + 1);
    }
    return false;
}

/* Checks whether `cur` actually reaches `header` (confirms it's a loop, not just an if). */
static bool reaches_block(const KirBody *b, BlockId cur, BlockId target, BlockId stop, int depth)
{
    if (cur == target) return true;
    if (cur == stop || depth > 18) return false;
    const KirBlock *blk = &b->blocks.items[cur];
    if (blk->term.kind == KT_GOTO)
        return reaches_block(b, blk->term.target, target, stop, depth + 1);
    if (blk->term.kind == KT_BRANCH)
        return reaches_block(b, blk->term.target, target, stop, depth + 1) ||
               reaches_block(b, blk->term.other, target, stop, depth + 1);
    return false;
}

static bool emit_loop_region(MslCtx *m, const KirBody *b, BlockId cur, BlockId header, BlockId exit_bb, StrBuf *out);

static bool emit_structured_while(MslCtx *m, const KirBody *b, BlockId header, BlockId body_bb, BlockId exit_bb, bool invert, StrBuf *out)
{
    const KirBlock *hb = &b->blocks.items[header];
    sb_puts(out, "        while (true) {\n");
    if (!emit_block_stmts(m, b, hb, "            ", out))
        return false;
    StrBuf cond = { 0 };
    emit_operand(m, b, b->operands.items[hb->term.first_op], &cond);
    if (invert)
        sb_printf(out, "            if (%s) break;\n", cond.data);
    else
        sb_printf(out, "            if (!(%s)) break;\n", cond.data);
    sb_free(&cond);
    if (!emit_loop_region(m, b, body_bb, header, exit_bb, out))
        return false;
    sb_puts(out, "        }\n");
    return true;
}

static bool emit_loop_region(MslCtx *m, const KirBody *b, BlockId cur, BlockId header, BlockId exit_bb, StrBuf *out)
{
    if (cur == header)
        return true;
    if (cur == exit_bb) {
        sb_puts(out, "            break;\n");
        return true;
    }
    const KirBlock *blk = &b->blocks.items[cur];
    const KirTerm *t = &blk->term;
    /* Check if `cur` is itself an inner natural while-loop header! */
    if (t->kind == KT_BRANCH && t->target != cur && t->other != cur &&
        reaches_block(b, t->target, cur, t->other, 0) &&
        can_inline_loop(b, t->target, cur, t->other, 0)) {
        if (!emit_structured_while(m, b, cur, t->target, t->other, false, out))
            return false;
        return emit_loop_region(m, b, t->other, header, exit_bb, out);
    }
    if (!emit_block_stmts(m, b, blk, "            ", out))
        return false;
    if (t->kind == KT_GOTO)
        return emit_loop_region(m, b, t->target, header, exit_bb, out);
    if (t->kind == KT_BRANCH) {
        BlockId merge_bb = find_common_merge(b, cur, t->target, t->other);
        if (merge_bb != UINT32_MAX) {
            StrBuf cond = { 0 };
            emit_operand(m, b, b->operands.items[t->first_op], &cond);
            if (merge_bb == t->other) {
                sb_printf(out, "            if (%s) {\n", cond.data);
                if (!emit_inline_to(m, b, t->target, merge_bb, out)) { sb_free(&cond); return false; }
                sb_puts(out, "            }\n");
            } else if (merge_bb == t->target) {
                sb_printf(out, "            if (!(%s)) {\n", cond.data);
                if (!emit_inline_to(m, b, t->other, merge_bb, out)) { sb_free(&cond); return false; }
                sb_puts(out, "            }\n");
            } else {
                sb_printf(out, "            if (%s) {\n", cond.data);
                if (!emit_inline_to(m, b, t->target, merge_bb, out)) { sb_free(&cond); return false; }
                sb_puts(out, "            } else {\n");
                if (!emit_inline_to(m, b, t->other, merge_bb, out)) { sb_free(&cond); return false; }
                sb_puts(out, "            }\n");
            }
            sb_free(&cond);
            return emit_loop_region(m, b, merge_bb, header, exit_bb, out);
        }
        /* Post-test loop exit (`for` range loop ends with `if (done) exit else next->header`)! */
        StrBuf cond = { 0 };
        emit_operand(m, b, b->operands.items[t->first_op], &cond);
        sb_printf(out, "            if (%s) {\n", cond.data);
        sb_free(&cond);
        if (!emit_loop_region(m, b, t->target, header, exit_bb, out))
            return false;
        sb_puts(out, "            } else {\n");
        if (!emit_loop_region(m, b, t->other, header, exit_bb, out))
            return false;
        sb_puts(out, "            }\n");
        return true;
    }
    return false;
}

/* ---- True Structured CFG Emitter (no outer switch state machine) ----------- */

typedef struct DomInfo {
    uint32_t n;
    uint32_t *idom;     /* immediate dominator (UINT32_MAX for unreachable/entry) */
    uint32_t *ipdom;    /* immediate post-dominator (UINT32_MAX if exits) */
    bool *is_header;    /* true if block is target of a dominator back-edge */
    uint32_t *loop_exit;/* exit block of natural loop headed at block, or UINT32_MAX */
} DomInfo;

static bool dominates(const DomInfo *d, uint32_t a, uint32_t b)
{
    while (b != UINT32_MAX) {
        if (b == a) return true;
        if (b == 0) return false;
        b = d->idom[b];
    }
    return false;
}

static uint32_t dom_intersect(const uint32_t *dom, const uint32_t *rpo_idx, uint32_t a, uint32_t b)
{
    while (a != b) {
        while (rpo_idx[a] > rpo_idx[b]) a = dom[a];
        while (rpo_idx[b] > rpo_idx[a]) b = dom[b];
    }
    return a;
}

static void dfs_rpo(const KirBody *b, uint32_t u, bool *vis, uint32_t *post, uint32_t *npost)
{
    vis[u] = true;
    const KirTerm *t = &b->blocks.items[u].term;
    if (t->kind == KT_GOTO) {
        if (!vis[t->target]) dfs_rpo(b, t->target, vis, post, npost);
    } else if (t->kind == KT_BRANCH) {
        if (!vis[t->target]) dfs_rpo(b, t->target, vis, post, npost);
        if (!vis[t->other])  dfs_rpo(b, t->other, vis, post, npost);
    } else if (t->kind == KT_SWITCH) {
        for (uint32_t i = 0; i < t->cases.len; i++)
            if (!vis[t->cases.items[i].target]) dfs_rpo(b, t->cases.items[i].target, vis, post, npost);
        if (!vis[t->other]) dfs_rpo(b, t->other, vis, post, npost);
    }
    post[(*npost)++] = u;
}

static void compute_dom_info(const KirBody *b, DomInfo *d)
{
    uint32_t n = b->blocks.len;
    d->n = n;
    d->idom = malloc(n * sizeof *d->idom);
    d->ipdom = malloc(n * sizeof *d->ipdom);
    d->is_header = calloc(n, sizeof *d->is_header);
    d->loop_exit = malloc(n * sizeof *d->loop_exit);
    for (uint32_t i = 0; i < n; i++) {
        d->idom[i] = UINT32_MAX;
        d->ipdom[i] = UINT32_MAX;
        d->loop_exit[i] = UINT32_MAX;
    }

    /* Forward dominators via Cooper-Harvey-Kennedy. */
    bool *vis = calloc(n, sizeof *vis);
    uint32_t *post = malloc(n * sizeof *post);
    uint32_t npost = 0;
    dfs_rpo(b, 0, vis, post, &npost);
    uint32_t *rpo = malloc(npost * sizeof *rpo);
    uint32_t *rpo_idx = malloc(n * sizeof *rpo_idx);
    for (uint32_t i = 0; i < n; i++) rpo_idx[i] = UINT32_MAX;
    for (uint32_t i = 0; i < npost; i++) {
        rpo[i] = post[npost - 1 - i];
        rpo_idx[rpo[i]] = i;
    }
    d->idom[0] = 0;
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t ri = 1; ri < npost; ri++) {
            uint32_t bb = rpo[ri];
            uint32_t new_idom = UINT32_MAX;
            for (uint32_t p = 0; p < n; p++) {
                if (d->idom[p] == UINT32_MAX) continue;
                const KirTerm *pt = &b->blocks.items[p].term;
                bool is_pred = false;
                if (pt->kind == KT_GOTO && pt->target == bb) is_pred = true;
                else if (pt->kind == KT_BRANCH && (pt->target == bb || pt->other == bb)) is_pred = true;
                else if (pt->kind == KT_SWITCH) {
                    if (pt->other == bb) is_pred = true;
                    for (uint32_t ci = 0; ci < pt->cases.len && !is_pred; ci++)
                        if (pt->cases.items[ci].target == bb) is_pred = true;
                }
                if (!is_pred) continue;
                new_idom = (new_idom == UINT32_MAX) ? p : dom_intersect(d->idom, rpo_idx, p, new_idom);
            }
            if (new_idom != UINT32_MAX && d->idom[bb] != new_idom) {
                d->idom[bb] = new_idom;
                changed = true;
            }
        }
    }

    /* Post-dominators using virtual exit node `n`. */
    uint32_t *pdom = malloc((n + 1) * sizeof *pdom);
    uint32_t *prpo_idx = malloc((n + 1) * sizeof *prpo_idx);
    for (uint32_t i = 0; i <= n; i++) { pdom[i] = UINT32_MAX; prpo_idx[i] = n - i; }
    pdom[n] = n;
    prpo_idx[n] = 0;
    /* Use reverse of forward RPO as an approximate reverse-RPO order for convergence. */
    for (uint32_t i = 0; i < npost; i++) prpo_idx[post[i]] = i + 1;
    changed = true;
    int iter = 0;
    while (changed && iter++ < 64) {
        changed = false;
        for (uint32_t pi = 0; pi < npost; pi++) {
            uint32_t bb = post[pi];
            const KirTerm *t = &b->blocks.items[bb].term;
            uint32_t np = UINT32_MAX;
            if (t->kind == KT_RETURN || t->kind == KT_UNREACHABLE) {
                np = n;
            } else if (t->kind == KT_GOTO) {
                np = (pdom[t->target] != UINT32_MAX) ? t->target : UINT32_MAX;
            } else if (t->kind == KT_BRANCH) {
                uint32_t s1 = t->target, s2 = t->other;
                if (pdom[s1] != UINT32_MAX && pdom[s2] != UINT32_MAX)
                    np = dom_intersect(pdom, prpo_idx, s1, s2);
                else if (pdom[s1] != UINT32_MAX) np = s1;
                else if (pdom[s2] != UINT32_MAX) np = s2;
            } else if (t->kind == KT_SWITCH) {
                if (pdom[t->other] != UINT32_MAX) np = t->other;
                for (uint32_t ci = 0; ci < t->cases.len; ci++) {
                    uint32_t s = t->cases.items[ci].target;
                    if (pdom[s] == UINT32_MAX) continue;
                    np = (np == UINT32_MAX) ? s : dom_intersect(pdom, prpo_idx, s, np);
                }
            }
            if (np != UINT32_MAX && pdom[bb] != np) {
                pdom[bb] = np;
                changed = true;
            }
        }
    }
    for (uint32_t i = 0; i < n; i++)
        d->ipdom[i] = (pdom[i] < n) ? pdom[i] : UINT32_MAX;

    /* Identify loop headers (targets of back-edges `u -> h` where `h` dominates `u`). */
    for (uint32_t u = 0; u < n; u++) {
        if (d->idom[u] == UINT32_MAX) continue;
        const KirTerm *t = &b->blocks.items[u].term;
        if (t->kind == KT_GOTO && dominates(d, t->target, u))
            d->is_header[t->target] = true;
        else if (t->kind == KT_BRANCH) {
            if (dominates(d, t->target, u)) d->is_header[t->target] = true;
            if (dominates(d, t->other, u))  d->is_header[t->other] = true;
        }
    }

    /* For each loop header `h`, collect natural loop members and find the unique exit block. */
    bool *in_loop = malloc(n * sizeof *in_loop);
    uint32_t *stack = malloc(n * sizeof *stack);
    for (uint32_t h = 0; h < n; h++) {
        if (!d->is_header[h]) continue;
        memset(in_loop, 0, n * sizeof *in_loop);
        in_loop[h] = true;
        uint32_t sp = 0;
        for (uint32_t u = 0; u < n; u++) {
            if (d->idom[u] == UINT32_MAX) continue;
            const KirTerm *t = &b->blocks.items[u].term;
            bool back = (t->kind == KT_GOTO && t->target == h) ||
                        (t->kind == KT_BRANCH && (t->target == h || t->other == h));
            if (back && dominates(d, h, u) && !in_loop[u]) {
                in_loop[u] = true;
                stack[sp++] = u;
            }
        }
        while (sp > 0) {
            uint32_t cur = stack[--sp];
            for (uint32_t p = 0; p < n; p++) {
                if (in_loop[p] || d->idom[p] == UINT32_MAX) continue;
                const KirTerm *pt = &b->blocks.items[p].term;
                bool edge = (pt->kind == KT_GOTO && pt->target == cur) ||
                            (pt->kind == KT_BRANCH && (pt->target == cur || pt->other == cur));
                if (edge) {
                    in_loop[p] = true;
                    stack[sp++] = p;
                }
            }
        }
        uint32_t ex = UINT32_MAX;
        bool multi_exit = false;
        for (uint32_t u = 0; u < n; u++) {
            if (!in_loop[u]) continue;
            const KirTerm *t = &b->blocks.items[u].term;
            uint32_t succs[2];
            uint32_t ns = 0;
            if (t->kind == KT_GOTO) succs[ns++] = t->target;
            else if (t->kind == KT_BRANCH) { succs[ns++] = t->target; succs[ns++] = t->other; }
            for (uint32_t si = 0; si < ns; si++) {
                if (!in_loop[succs[si]]) {
                    if (ex == UINT32_MAX) ex = succs[si];
                    else if (ex != succs[si]) multi_exit = true;
                }
            }
        }
        if (!multi_exit)
            d->loop_exit[h] = ex;
    }

    free(in_loop);
    free(stack);
    free(pdom);
    free(prpo_idx);
    free(vis);
    free(post);
    free(rpo);
    free(rpo_idx);
}

static void free_dom_info(DomInfo *d)
{
    free(d->idom);
    free(d->ipdom);
    free(d->is_header);
    free(d->loop_exit);
}

static bool emit_structured(MslCtx *m, const KirBody *b, const DomInfo *d, bool is_entry,
                            BlockId cur, BlockId stop_bb, BlockId loop_hdr, BlockId loop_exit,
                            int depth, StrBuf *out)
{
    if (depth > 32)
        return false;
    int steps = 0;
    while (cur != stop_bb) {
        if (++steps > 256)
            return false;
        if (cur == loop_hdr) {
            sb_puts(out, "    continue;\n");
            return true;
        }
        if (cur == loop_exit) {
            sb_puts(out, "    break;\n");
            return true;
        }

        /* Natural loop headed at `cur` (not the loop we are already emitting). */
        if (d->is_header[cur] && cur != loop_hdr) {
            BlockId lexit = d->loop_exit[cur];
            if (lexit == UINT32_MAX)
                return false;
            sb_puts(out, "    while (true) {\n");
            const KirBlock *hb = &b->blocks.items[cur];
            if (!emit_block_stmts(m, b, hb, "        ", out))
                return false;
            const KirTerm *ht = &hb->term;
            if (ht->kind == KT_GOTO) {
                if (!emit_structured(m, b, d, is_entry, ht->target, lexit, cur, lexit, depth + 1, out))
                    return false;
            } else if (ht->kind == KT_BRANCH) {
                StrBuf cond = { 0 };
                emit_operand(m, b, b->operands.items[ht->first_op], &cond);
                if (ht->other == lexit) {
                    sb_printf(out, "        if (!(%s)) break;\n", cond.data);
                    sb_free(&cond);
                    if (!emit_structured(m, b, d, is_entry, ht->target, lexit, cur, lexit, depth + 1, out))
                        return false;
                } else if (ht->target == lexit) {
                    sb_printf(out, "        if (%s) break;\n", cond.data);
                    sb_free(&cond);
                    if (!emit_structured(m, b, d, is_entry, ht->other, lexit, cur, lexit, depth + 1, out))
                        return false;
                } else {
                    BlockId merge = d->ipdom[cur];
                    if (merge == UINT32_MAX || merge == lexit) merge = lexit;
                    sb_printf(out, "        if (%s) {\n", cond.data);
                    sb_free(&cond);
                    if (!emit_structured(m, b, d, is_entry, ht->target, merge, cur, lexit, depth + 1, out))
                        return false;
                    sb_puts(out, "        } else {\n");
                    if (!emit_structured(m, b, d, is_entry, ht->other, merge, cur, lexit, depth + 1, out))
                        return false;
                    sb_puts(out, "        }\n");
                    if (merge != lexit && merge != cur) {
                        if (!emit_structured(m, b, d, is_entry, merge, lexit, cur, lexit, depth + 1, out))
                            return false;
                    }
                }
            } else {
                return false;
            }
            sb_puts(out, "        break;\n    }\n");
            cur = lexit;
            continue;
        }

        const KirBlock *blk = &b->blocks.items[cur];
        if (!emit_block_stmts(m, b, blk, "    ", out))
            return false;
        const KirTerm *t = &blk->term;
        if (t->kind == KT_GOTO) {
            cur = t->target;
            continue;
        }
        if (t->kind == KT_BRANCH) {
            BlockId merge = d->ipdom[cur];
            /* If `merge` is outside this region, stop arms at `stop_bb`. */
            if (merge == UINT32_MAX) merge = stop_bb;
            StrBuf cond = { 0 };
            emit_operand(m, b, b->operands.items[t->first_op], &cond);
            if (t->other == merge) {
                sb_printf(out, "    if (%s) {\n", cond.data);
                sb_free(&cond);
                if (!emit_structured(m, b, d, is_entry, t->target, merge, loop_hdr, loop_exit, depth + 1, out))
                    return false;
                sb_puts(out, "    }\n");
            } else if (t->target == merge) {
                sb_printf(out, "    if (!(%s)) {\n", cond.data);
                sb_free(&cond);
                if (!emit_structured(m, b, d, is_entry, t->other, merge, loop_hdr, loop_exit, depth + 1, out))
                    return false;
                sb_puts(out, "    }\n");
            } else {
                sb_printf(out, "    if (%s) {\n", cond.data);
                sb_free(&cond);
                if (!emit_structured(m, b, d, is_entry, t->target, merge, loop_hdr, loop_exit, depth + 1, out))
                    return false;
                sb_puts(out, "    } else {\n");
                if (!emit_structured(m, b, d, is_entry, t->other, merge, loop_hdr, loop_exit, depth + 1, out))
                    return false;
                sb_puts(out, "    }\n");
            }
            cur = merge;
            continue;
        }
        if (t->kind == KT_SWITCH) {
            BlockId merge = d->ipdom[cur];
            if (merge == UINT32_MAX) merge = stop_bb;
            StrBuf val = { 0 };
            emit_operand(m, b, b->operands.items[t->first_op], &val);
            sb_printf(out, "    switch (%s) {\n", val.data);
            sb_free(&val);
            for (uint32_t ci = 0; ci < t->cases.len; ci++) {
                KirCase kc = t->cases.items[ci];
                if (kc.value.neg)
                    sb_printf(out, "    case -%lluLL: {\n", (unsigned long long)kc.value.mag);
                else
                    sb_printf(out, "    case %lluULL: {\n", (unsigned long long)kc.value.mag);
                if (!emit_structured(m, b, d, is_entry, kc.target, merge, loop_hdr, loop_exit, depth + 1, out))
                    return false;
                sb_puts(out, "        break;\n    }\n");
            }
            sb_puts(out, "    default: {\n");
            if (!emit_structured(m, b, d, is_entry, t->other, merge, loop_hdr, loop_exit, depth + 1, out))
                return false;
            sb_puts(out, "        break;\n    }\n    }\n");
            cur = merge;
            continue;
        }
        if (t->kind == KT_RETURN || t->kind == KT_UNREACHABLE) {
            if (is_entry || unwrap_distinct(m->c, b->locals.items[0].type) == TY_VOID)
                sb_puts(out, "    return;\n");
            else
                sb_puts(out, "    return _0;\n");
            return true;
        }
        return false;
    }
    return true;
}

static bool emit_body_blocks(MslCtx *m, const KirBody *b, bool is_entry, StrBuf *out)
{
    /* Declare non-parameter locals. */
    for (uint32_t l = 0; l < b->locals.len; l++) {
        if (l >= 1 && l <= b->nparams)
            continue;
        TypeId lt = unwrap_distinct(m->c, b->locals.items[l].type);
        if (lt == TY_VOID || lt == TY_NEVER || lt == TY_NONE)
            continue;
        StrBuf tb = { 0 };
        msl_type_name(m, lt, &tb);
        if (b->locals.items[l].is_workgroup) {
            if (is_entry)
                sb_printf(out, "    threadgroup %s _%u;\n", tb.data, l);
            else
                sb_printf(out, "    threadgroup %s &_%u = _wg_%u_%u;\n", tb.data, l, b->inst, l);
        } else if (type_kind(m->c, lt) == TY_TILE) {
            sb_printf(out, "    %s _%u;\n", tb.data, l);
        } else {
            sb_printf(out, "    %s _%u = {};\n", tb.data, l);
            if (m->need_tile_bounds && type_get(m->c, lt)->kind == TY_SLICE)
                sb_printf(out, "    ulong _len_%u = 0ul;\n", l);
        }
        sb_free(&tb);
    }

    /* Try true structured CFG emission first (zero outer switch state machine!). */
    if (b->blocks.len > 0 && b->blocks.len <= 256) {
        DomInfo dom;
        compute_dom_info(b, &dom);
        StrBuf sbuf = { 0 };
        bool ok = emit_structured(m, b, &dom, is_entry, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, 0, &sbuf);
        free_dom_info(&dom);
        if (ok) {
            sb_puts(out, sbuf.data);
            sb_free(&sbuf);
            return true;
        }
        sb_free(&sbuf);
    }

    sb_puts(out, "    uint _bb = 0;\n    while (true) {\n    switch (_bb) {\n");
    for (uint32_t bi = 0; bi < b->blocks.len; bi++) {
        const KirBlock *blk = &b->blocks.items[bi];
        sb_printf(out, "    case %u: {\n", bi);
        const KirTerm *t = &blk->term;
        /* Detect natural while-loop header (pre-test) and emit native structured
         * `while (true) { ... }` so Metal's LLVM backend unrolls & pipelines it! */
        if (t->kind == KT_BRANCH && t->target != bi && t->other != bi &&
            reaches_block(b, t->target, bi, t->other, 0) &&
            can_inline_loop(b, t->target, bi, t->other, 0)) {
            if (!emit_structured_while(m, b, bi, t->target, t->other, false, out))
                return false;
            sb_printf(out, "        _bb = %u; break;\n    }\n", t->other);
            continue;
        }
        /* Detect post-test loop header (`for` range loops: body jumps back to `bi`
         * via a back-edge block, and exits to some `exit_bb` via a branch). */
        if (t->kind == KT_GOTO && t->target != bi && reaches_block(b, t->target, bi, UINT32_MAX, 0)) {
            /* Find single exit block of this post-test loop if simple. */
            BlockId cur = t->target;
            BlockId exit_bb = UINT32_MAX;
            for (int step = 0; step < 12; step++) {
                const KirBlock *cb = &b->blocks.items[cur];
                if (cb->term.kind == KT_GOTO) {
                    cur = cb->term.target;
                    if (cur == bi) break;
                } else if (cb->term.kind == KT_BRANCH) {
                    if (cb->term.other == bi || reaches_block(b, cb->term.other, bi, cb->term.target, 0)) {
                        exit_bb = cb->term.target;
                        break;
                    }
                    if (cb->term.target == bi || reaches_block(b, cb->term.target, bi, cb->term.other, 0)) {
                        exit_bb = cb->term.other;
                        break;
                    }
                    break;
                } else {
                    break;
                }
            }
            if (exit_bb != UINT32_MAX && can_inline_loop(b, t->target, bi, exit_bb, 0)) {
                sb_puts(out, "        while (true) {\n");
                if (!emit_block_stmts(m, b, blk, "            ", out))
                    return false;
                if (!emit_loop_region(m, b, t->target, bi, exit_bb, out))
                    return false;
                sb_printf(out, "        }\n        _bb = %u; break;\n    }\n", exit_bb);
                continue;
            }
        }
        if (!emit_block_stmts(m, b, blk, "        ", out))
            return false;
        switch (t->kind) {
        case KT_GOTO:
            sb_printf(out, "        _bb = %u; break;\n", t->target);
            break;
        case KT_BRANCH: {
            /* Collapse acyclic if/else/match regions inline so all threads in a
             * SIMD-group/threadgroup stay lockstep across `simd_*` and `barrier()`. */
            BlockId merge_bb = find_common_merge(b, bi, t->target, t->other);
            if (merge_bb != UINT32_MAX) {
                StrBuf cond = { 0 };
                emit_operand(m, b, b->operands.items[t->first_op], &cond);
                if (merge_bb == t->other) {
                    sb_printf(out, "        if (%s) {\n", cond.data);
                    if (!emit_inline_to(m, b, t->target, merge_bb, out)) { sb_free(&cond); return false; }
                    sb_puts(out, "        }\n");
                } else if (merge_bb == t->target) {
                    sb_printf(out, "        if (!(%s)) {\n", cond.data);
                    if (!emit_inline_to(m, b, t->other, merge_bb, out)) { sb_free(&cond); return false; }
                    sb_puts(out, "        }\n");
                } else {
                    sb_printf(out, "        if (%s) {\n", cond.data);
                    if (!emit_inline_to(m, b, t->target, merge_bb, out)) { sb_free(&cond); return false; }
                    sb_puts(out, "        } else {\n");
                    if (!emit_inline_to(m, b, t->other, merge_bb, out)) { sb_free(&cond); return false; }
                    sb_puts(out, "        }\n");
                }
                sb_free(&cond);
                sb_printf(out, "        _bb = %u; break;\n", merge_bb);
                break;
            }
            StrBuf cond = { 0 };
            emit_operand(m, b, b->operands.items[t->first_op], &cond);
            sb_printf(out, "        _bb = (%s) ? %uu : %uu; break;\n",
                      cond.data, t->target, t->other);
            sb_free(&cond);
            break;
        }
        case KT_SWITCH: {
            StrBuf val = { 0 };
            emit_operand(m, b, b->operands.items[t->first_op], &val);
            sb_printf(out, "        switch (%s) {\n", val.data);
            for (uint32_t ci = 0; ci < t->cases.len; ci++) {
                KirCase kc = t->cases.items[ci];
                if (kc.value.neg)
                    sb_printf(out, "        case -%lluLL: _bb = %u; break;\n",
                              (unsigned long long)kc.value.mag, kc.target);
                else
                    sb_printf(out, "        case %lluULL: _bb = %u; break;\n",
                              (unsigned long long)kc.value.mag, kc.target);
            }
            sb_printf(out, "        default: _bb = %u; break;\n        }\n        break;\n", t->other);
            sb_free(&val);
            break;
        }
        case KT_RETURN:
        case KT_UNREACHABLE:
        default:
            if (is_entry || unwrap_distinct(m->c, b->locals.items[0].type) == TY_VOID)
                sb_puts(out, "        return;\n");
            else
                sb_puts(out, "        return _0;\n");
            break;
        }
        sb_puts(out, "    }\n");
    }
    sb_puts(out, "    }\n    }\n");
    return true;
}

static bool emit_helper_fn(MslCtx *m, const KirBody *b)
{
    uint32_t seen;
    if (u32map_get(&m->emitted_fns, b->inst, &seen))
        return true;
    u32map_put(&m->c->arena, &m->emitted_fns, b->inst, 1);

    StrBuf fn = { 0 };
    StrBuf ret_t = { 0 };
    msl_type_name(m, b->locals.items[0].type, &ret_t);
    sb_printf(&fn, "static inline %s _kfn_%u(", ret_t.data, b->inst);
    sb_free(&ret_t);

    uint32_t hreqs = msl_body_reqs(m, b);
    bool need_comma = false;
    for (uint32_t i = 1; i <= b->nparams; i++) {
        if (need_comma) sb_puts(&fn, ", ");
        StrBuf pt = { 0 };
        msl_type_name(m, b->locals.items[i].type, &pt);
        sb_printf(&fn, "%s _%u", pt.data, i);
        sb_free(&pt);
        if ((hreqs & MREQ_TILE_BOUNDS) &&
            type_get(m->c, unwrap_distinct(m->c, b->locals.items[i].type))->kind == TY_SLICE)
            sb_printf(&fn, ", ulong _len_%u", i);
        need_comma = true;
    }
    msl_emit_req_params(hreqs, &need_comma, &fn);
    for (uint32_t wi = 0; wi < m->wg_helpers.len; wi++) {
        if (need_comma) sb_puts(&fn, ", ");
        StrBuf wt = { 0 };
        msl_type_name(m, m->wg_helpers.items[wi].type, &wt);
        sb_printf(&fn, "threadgroup %s &_wg_%u_%u",
                  wt.data, m->wg_helpers.items[wi].inst, m->wg_helpers.items[wi].local);
        sb_free(&wt);
        need_comma = true;
    }
    sb_puts(&fn, ") {\n");
    if (!emit_body_blocks(m, b, false, &fn)) {
        sb_free(&fn);
        return false;
    }
    sb_puts(&fn, "}\n\n");
    sb_puts(&m->funcs, fn.data);
    sb_free(&fn);
    return true;
}

static bool is_std_module(Compiler *c, DeclId fn)
{
    const Decl *dp = decl_get(c, fn);
    const Module *mod = c->prog->modules.items[dp->module];
    if (!mod || !mod->path)
        return false;
    const char *mp = sym_text(&c->names, mod->path);
    return strncmp(mp, "std/", 4) == 0;
}

static bool emit_entry_kernel(Compiler *c, const KirProgram *kp, const KirBody *b, EmittedKernel *out)
{
    if (b->closure || !decl_is_kernel(c, b->fn) || is_std_module(c, b->fn))
        return false;
    if (unwrap_distinct(c, b->locals.items[0].type) != TY_VOID)
        return false;
    if (b->nparams < 1)
        return false;

    bool uses_tg = b->explicit_geometry;
    TypeId last_ty = b->locals.items[b->nparams].type;
    uint32_t gdims = uses_tg ? 0 : grid_dims_of_type(c, last_ty);
    if (!uses_tg && (b->nparams < 2 || gdims == 0))
        return false;

    uint32_t param_end = uses_tg ? (b->nparams + 1) : b->nparams;
    uint32_t nbufs = 0;
    uint32_t nscalars = 0;
    uint64_t args_off = 0;
    uint64_t args_align = 1;
    for (uint32_t i = 1; i < param_end; i++) {
        TypeId pt = unwrap_distinct(c, b->locals.items[i].type);
        if (type_get(c, pt)->kind == TY_SLICE) {
            nbufs++;
        } else {
            uint64_t sz = 0, al = 1;
            if (!type_layout(c, pt, &sz, &al))
                return false;
            if (al > args_align) args_align = al;
            args_off = (args_off + al - 1) & ~(al - 1);
            args_off += sz;
            nscalars++;
        }
    }
    if (nbufs == 0)
        return false;
    args_off = (args_off + args_align - 1) & ~(args_align - 1);

    MslCtx m = { 0 };
    m.c = c;
    m.kp = kp;
    msl_apply_reqs(&m, msl_body_reqs(&m, b));

    const char *kname = sym_text(&c->names, decl_get(c, b->fn)->name);

    /* Ensure all parameter & local types are emitted in `m.defs`. */
    for (uint32_t l = 1; l < b->locals.len; l++)
        ensure_type_def(&m, b->locals.items[l].type);

    StrBuf args_def = { 0 };
    if (nscalars > 0) {
        sb_printf(&args_def, "struct _KeeArgs_%s {\n", kname);
        for (uint32_t i = 1; i < param_end; i++) {
            TypeId pt = unwrap_distinct(c, b->locals.items[i].type);
            if (type_get(c, pt)->kind == TY_SLICE)
                continue;
            StrBuf tb = { 0 };
            msl_arg_type_name(&m, pt, &tb);
            sb_printf(&args_def, "    %s p%u;\n", tb.data, i);
            sb_free(&tb);
        }
        sb_puts(&args_def, "};\n\n");
    }

    /* Collect any `@workgroup var` locals declared in reachable helpers so they
     * are allocated in the entry and forwarded by `threadgroup` reference. */
    collect_helper_wg_locals(&m, b);

    /* Emit body first so we know which threadgroup/SIMD attributes & shared memory are used. */
    StrBuf body_buf = { 0 };
    if (!emit_body_blocks(&m, b, true, &body_buf)) {
        sb_free(&body_buf);
        sb_free(&args_def);
        sb_free(&m.defs);
        sb_free(&m.funcs);
        return false;
    }

    StrBuf entry = { 0 };
    if (decl_get(c, b->fn)->wg_max_threads)
        sb_printf(&entry, "[[max_total_threads_per_threadgroup(%u)]]\n", decl_get(c, b->fn)->wg_max_threads);
    sb_printf(&entry, "kernel void %s(\n", kname);
    uint32_t bidx = 0;
    bool first_param = true;
    for (uint32_t i = 1; i < param_end; i++) {
        TypeId pt = unwrap_distinct(c, b->locals.items[i].type);
        if (type_get(c, pt)->kind != TY_SLICE)
            continue;
        StrBuf tb = { 0 };
        msl_type_name(&m, pt, &tb);
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_printf(&entry, "    %s _%u [[buffer(%u)]]", tb.data, i, bidx++);
        sb_free(&tb);
    }
    if (nscalars > 0) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_printf(&entry, "    constant _KeeArgs_%s &_args [[buffer(%u)]]", kname, bidx++);
    }
    bool vec3_gid = (m.need_tg_id || m.need_tid || m.need_tg_size);
    if (!uses_tg) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        if (vec3_gid || gdims == 3)
            sb_puts(&entry, "    uint3 _gid [[thread_position_in_grid]]");
        else if (gdims == 1)
            sb_puts(&entry, "    uint _gid [[thread_position_in_grid]]");
        else
            sb_puts(&entry, "    uint2 _gid [[thread_position_in_grid]]");
    }
    if (m.need_tg_id) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_puts(&entry, "    uint3 _tg_id [[threadgroup_position_in_grid]]");
    }
    if (m.need_tid) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_puts(&entry, "    uint3 _tid [[thread_position_in_threadgroup]]");
    }
    if (m.need_tid_idx) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_puts(&entry, "    uint _tid_idx [[thread_index_in_threadgroup]]");
    }
    if (m.need_tg_size) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_puts(&entry, "    uint3 _tg_size [[threads_per_threadgroup]]");
    }
    if (m.need_simd_lane) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_puts(&entry, "    uint _simd_lane [[thread_index_in_simdgroup]]");
    }
    if (m.need_simd_group) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_puts(&entry, "    uint _simd_group [[simdgroup_index_in_threadgroup]]");
    }
    if (m.need_simd_groups) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_puts(&entry, "    uint _simd_groups [[simdgroups_per_threadgroup]]");
    }
    if (m.need_simd_size) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_puts(&entry, "    uint _simd_size [[threads_per_simdgroup]]");
    }
    if (m.need_tile_bounds) {
        if (!first_param) sb_puts(&entry, ",\n");
        first_param = false;
        sb_puts(&entry, "    constant ulong *_bhop_lens [[buffer(29)]],\n"
                        "    device atomic_uint *_bhop_status [[buffer(30)]]");
    }
    sb_puts(&entry, ")\n{\n");

    if (m.need_tile_bounds) {
        uint32_t lbidx = 0;
        for (uint32_t i = 1; i < param_end; i++) {
            TypeId pt = unwrap_distinct(c, b->locals.items[i].type);
            if (type_get(c, pt)->kind != TY_SLICE)
                continue;
            uint64_t esz = 1, eal = 1;
            type_layout(c, type_get(c, pt)->a, &esz, &eal);
            if (!esz) esz = 1;
            sb_printf(&entry, "    const ulong _len_%u = _bhop_lens[%u] / %lluul;\n",
                      i, lbidx++, (unsigned long long)esz);
        }
    }

    if (m.need_block_sum)
        sb_puts(&entry, "    threadgroup uint _bhop_bsum[64];\n");
    if (m.need_tile_stg)
        sb_puts(&entry, "    threadgroup float _bhop_tile_stg[32 * 64];\n");
    for (uint32_t wi = 0; wi < m.wg_helpers.len; wi++) {
        StrBuf wt = { 0 };
        msl_type_name(&m, m.wg_helpers.items[wi].type, &wt);
        sb_printf(&entry, "    threadgroup %s _wg_%u_%u;\n",
                  wt.data, m.wg_helpers.items[wi].inst, m.wg_helpers.items[wi].local);
        sb_free(&wt);
    }

    /* Bind scalar parameters from `_args`. */
    for (uint32_t i = 1; i < param_end; i++) {
        TypeId pt = unwrap_distinct(c, b->locals.items[i].type);
        if (type_get(c, pt)->kind == TY_SLICE)
            continue;
        StrBuf tb = { 0 };
        msl_type_name(&m, pt, &tb);
        sb_printf(&entry, "    %s _%u = _args.p%u;\n", tb.data, i, i);
        sb_free(&tb);
    }

    /* Bind trailing grid coordinate parameter (when not using threadgroup intrinsics). */
    if (!uses_tg) {
        StrBuf gtb = { 0 };
        msl_type_name(&m, last_ty, &gtb);
        if (gdims == 1) {
            sb_printf(&entry, "    %s _%u = static_cast<%s>(%s);\n",
                      gtb.data, b->nparams, gtb.data, vec3_gid ? "_gid.x" : "_gid");
        } else if (gdims == 2) {
            const TypeId *es = type_list(c, unwrap_distinct(c, last_ty));
            StrBuf t0 = { 0 }, t1 = { 0 };
            msl_type_name(&m, es[0], &t0);
            msl_type_name(&m, es[1], &t1);
            sb_printf(&entry, "    %s _%u = { static_cast<%s>(_gid.x), static_cast<%s>(_gid.y) };\n",
                      gtb.data, b->nparams, t0.data, t1.data);
            sb_free(&t0);
            sb_free(&t1);
        } else {
            const TypeId *es = type_list(c, unwrap_distinct(c, last_ty));
            StrBuf t0 = { 0 }, t1 = { 0 }, t2 = { 0 };
            msl_type_name(&m, es[0], &t0);
            msl_type_name(&m, es[1], &t1);
            msl_type_name(&m, es[2], &t2);
            sb_printf(&entry, "    %s _%u = { static_cast<%s>(_gid.x), static_cast<%s>(_gid.y), static_cast<%s>(_gid.z) };\n",
                      gtb.data, b->nparams, t0.data, t1.data, t2.data);
            sb_free(&t0);
            sb_free(&t1);
            sb_free(&t2);
        }
        sb_free(&gtb);
    }

    sb_puts(&entry, body_buf.data);
    sb_puts(&entry, "}\n");
    sb_free(&body_buf);

    StrBuf full = { 0 };
    sb_puts(&full, "#include <metal_stdlib>\nusing namespace metal;\n\n");
    if (m.need_broadcast) {
        sb_puts(&full, "template<typename T> static inline T _bhop_broadcast(T value, uint src) {\n"
                       "    ulong active = ulong(simd_ballot(true));\n"
                       "    uint lane = src < 64 && ((active >> src) & 1ul) ? src : uint(ctz(active));\n"
                       "    return simd_shuffle(value, ushort(lane));\n}\n");
    }
    if (m.need_tile_bounds) {
        sb_puts(&full,
                "static inline bool _bhop_tile_bounds_ok(ulong off, ulong str, ulong ar, ulong ac, ulong slen) {\n"
                "    if (ar == 0ul || ac == 0ul) return true;\n"
                "    ulong rlast = ar - 1ul;\n"
                "    ulong hi = rlast * (str >> 32);\n"
                "    if (hi >= (1ul << 32)) return false;\n"
                "    ulong lo = rlast * (str & 0xfffffffful);\n"
                "    ulong hi_sh = hi << 32;\n"
                "    if (hi_sh > (~0ul) - lo) return false;\n"
                "    ulong rspan = hi_sh + lo;\n"
                "    ulong clast = ac - 1ul;\n"
                "    if (rspan > (~0ul) - clast) return false;\n"
                "    ulong last_off = rspan + clast;\n"
                "    if (off > (~0ul) - last_off) return false;\n"
                "    return (off + last_off) < slen;\n"
                "}\n\n");
    }
    if (m.need_block_sum) {
        sb_puts(&full,
                "template<typename T>\n"
                "static inline T _bhop_wg_sum(T v, uint lane, uint sg, uint nsg, threadgroup uint *bsum) {\n"
                "    T ws = simd_sum(v);\n"
                "    if (lane == 0u) bsum[sg] = as_type<uint>(ws);\n"
                "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "    if (sg == 0u && lane == 0u) {\n"
                "        T acc = as_type<T>(bsum[0]);\n"
                "        for (uint i = 1u; i < nsg; i++) acc += as_type<T>(bsum[i]);\n"
                "        bsum[0] = as_type<uint>(acc);\n"
                "    }\n"
                "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "    T res = as_type<T>(bsum[0]);\n"
                "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "    return res;\n"
                "}\n"
                "template<typename T>\n"
                "static inline T _bhop_wg_max(T v, uint lane, uint sg, uint nsg, threadgroup uint *bsum) {\n"
                "    T ws = simd_max(v);\n"
                "    if (lane == 0u) bsum[sg] = as_type<uint>(ws);\n"
                "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "    if (sg == 0u && lane == 0u) {\n"
                "        T acc = as_type<T>(bsum[0]);\n"
                "        for (uint i = 1u; i < nsg; i++) { T x = as_type<T>(bsum[i]); if (x > acc) acc = x; }\n"
                "        bsum[0] = as_type<uint>(acc);\n"
                "    }\n"
                "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "    T res = as_type<T>(bsum[0]);\n"
                "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "    return res;\n"
                "}\n"
                "template<typename T>\n"
                "static inline T _bhop_wg_min(T v, uint lane, uint sg, uint nsg, threadgroup uint *bsum) {\n"
                "    T ws = simd_min(v);\n"
                "    if (lane == 0u) bsum[sg] = as_type<uint>(ws);\n"
                "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "    if (sg == 0u && lane == 0u) {\n"
                "        T acc = as_type<T>(bsum[0]);\n"
                "        for (uint i = 1u; i < nsg; i++) { T x = as_type<T>(bsum[i]); if (x < acc) acc = x; }\n"
                "        bsum[0] = as_type<uint>(acc);\n"
                "    }\n"
                "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "    T res = as_type<T>(bsum[0]);\n"
                "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "    return res;\n"
                "}\n\n");
    }
    if (m.defs.len) {
        sb_puts(&full, m.defs.data);
        sb_puts(&full, "\n");
    }
    if (args_def.len)
        sb_puts(&full, args_def.data);
    if (m.funcs.len)
        sb_puts(&full, m.funcs.data);
    sb_puts(&full, entry.data);

    sb_free(&entry);
    sb_free(&args_def);
    sb_free(&m.defs);
    sb_free(&m.funcs);

    out->name = kname;
    out->target = "metal";
    out->source = full.data;
    out->source_len = full.len;
    out->grid_dims = uses_tg ? 3u : gdims;
    out->num_buffers = nbufs;
    out->args_size = (uint32_t)args_off;
    out->max_group_invocations = m.need_tile_stg ? 1024u : 0u;
    out->map_scalar = BHOP_MAP_NONE;
    return true;
}

bool msl_emit_kernel(Compiler *c, const KirProgram *kp, const KirBody *b,
                     KernelTargetVersion tv, EmittedKernel *out, char *reason, size_t reason_cap)
{
    (void)reason;
    (void)reason_cap;
    if (!emit_entry_kernel(c, kp, b, out))
        return false;
    out->target_version = tv.version;
    out->target_flags = tv.flags;
    return true;
}
