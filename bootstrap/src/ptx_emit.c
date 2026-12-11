/* Each KIR scalar local gets a PTX virtual register. Slice parameters carry
 * a global address and a byte length; keep BunnyHopper's 64-bit index arithmetic. */
#define _POSIX_C_SOURCE 200809L
#include "ptx_emit.h"
#include "platform.h"
#include "check_internal.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned idx;
    unsigned bound;
    uint64_t bound_k;
    unsigned char bound_kind; /* 0 = local, 1 = const, 2 = slice_len */
} PtxCheckedBound;

typedef struct {
    Compiler *c;
    const KirBody *b;
    FILE *f;
    bool helper;
    const KirProgram *program;
    unsigned *next_site;
    unsigned site; /* Nonzero for an inlined invocation. */
    bool *uses_tile_storage;
    unsigned *tile_slot; /* LocalId -> shared tile slot id */
    unsigned char *tile_reg; /* LocalId -> PTX_TREG_* */
    bool *shared_slice;  /* LocalId -> true if slice points to .shared memory */
    bool in_sg_uniform;  /* True when current block is subgroup-uniform */
    uint64_t *min_u64;   /* LocalId -> proven unsigned lower bound (0 = unknown) */
    uint64_t *max_u64;   /* LocalId -> proven unsigned upper bound (UINT64_MAX = unknown) */
    unsigned *copy_of;   /* LocalId -> canonical SSA root local */
    unsigned *len_of;    /* LocalId -> (slice_local + 1) if local holds KR_LEN(slice), else 0 */
    uint64_t *shared_len;/* LocalId -> proven element count of @workgroup slice (0 = unknown) */
    uint32_t *ssa_writes;/* LocalId -> total write count (1 = SSA) */
    const uint64_t *param_min; /* Optional argument lower bounds for inlined helper */
    const uint64_t *param_max; /* Optional argument upper bounds for inlined helper */
    uint64_t *cur_min;   /* Active block's sound unsigned lower bounds */
    uint64_t *cur_max;   /* Active block's sound unsigned upper bounds */
    unsigned *is_wg_tid; /* LocalId -> 1 if defined by KG_WG_LOCAL_INDEX */
    unsigned *is_sg_idx; /* LocalId -> 1 if defined by KG_SG_INDEX */
    unsigned *is_sg_cnt; /* LocalId -> 1 if defined by KG_WG_SUBGROUP_COUNT */
    uint64_t cur_sg_max;
    uint64_t cur_tid_max;
    PtxCheckedBound init_checks[16];
    unsigned init_nchecks;
    PtxCheckedBound entry_checks[16];
    unsigned entry_nchecks;
    PtxCheckedBound blk_checks[64];
    unsigned blk_nchecks;
    unsigned target_sm;
} Ptx;

enum { PTX_TREG_NONE = 0, PTX_TREG_ACC = 1, PTX_TREG_A = 2, PTX_TREG_B = 3 };

/* Small memory operands are carried in 32-bit PTX locals. Half-precision
 * values keep their original bits until explicitly widened. */
static bool narrow_storage(TypeId t)
{
    return t == TY_I8 || t == TY_U16 || t == TY_F16 || t == TY_BF16;
}

static const char *scalar(TypeId t)
{
    switch (t) {
    case TY_F16:
    case TY_BF16:
    case TY_U8:
    case TY_U16:
    case TY_BOOL:
    case TY_U32:
        return "u32";
    case TY_I8:
    case TY_I32:
        return "s32";
    case TY_F32:
        return "f32";
    case TY_U64:
    case TY_USIZE:
        return "u64";
    case TY_I64:
    case TY_ISIZE:
        return "s64";
    case TY_F64:
        return "f64";
    default:
        return NULL;
    }
}

static unsigned width(TypeId t)
{
    switch (t) {
    case TY_I64:
    case TY_U64:
    case TY_ISIZE:
    case TY_USIZE:
    case TY_F64:
        return 64;
    default:
        return 32;
    }
}

static bool half_pair(Compiler *c, TypeId type)
{
    const Type *t = type_get(c, type);
    return t->kind == TY_VECTOR && t->a == TY_F16 && t->n == 2;
}

static bool fragment_type(Compiler *c, TypeId type)
{
    const Type *t = type_get(c, type);
    return t->kind == TY_VECTOR && (t->a == TY_F32 || t->a == TY_I32) && t->n == 4;
}

/* A slice of fixed-size scalar arrays uses the same row-major layout as
 * BunnyHopper on the host. Bounds checks apply independently at each dimension. */
static bool element_layout(Compiler *c, TypeId type, uint64_t *size)
{
    const Type *ty = type_get(c, type);
    uint64_t align, field_size;
    if (ty->kind == TY_ARRAY) {
        if (!element_layout(c, ty->a, &field_size)) return false;
    } else if (ty->kind == TY_STRUCT) {
        const Decl *decl = decl_get(c, ty->a);
        if (decl->recursive || (decl->attrs & DA_PACKED)) return false;
        for (unsigned i = 0; i < decl->count; i++)
            if (!element_layout(c, decl_field(c, ty->a, i)->type, &field_size)) return false;
    } else if ((!scalar(type) && !half_pair(c, type) && !fragment_type(c, type)) || type == TY_BOOL) {
        return false;
    }
    return type_layout(c, type, size, &align) && *size != 0;
}

static const char *memory_type(TypeId t)
{
    if (t == TY_I8) return "s8";
    if (t == TY_U16) return "u16";
    if (t == TY_F16 || t == TY_BF16) return "b16";
    return t == TY_U8 ? "u8" : width(t) == 32 ? "b32" : "b64";
}

static char bank(TypeId t)
{
    return width(t) == 64 ? 'd' : 'r';
}

static unsigned grid_dims(Compiler *c, TypeId type)
{
    if (type == TY_USIZE || type == TY_U32)
        return 1;
    if (type_get(c, type)->kind != TY_TUPLE)
        return 0;
    unsigned n = type_list_len(c, type);
    if (n != 2 && n != 3)
        return 0;
    const TypeId *fields = type_list(c, type);
    for (unsigned i = 0; i < n; i++)
        if (fields[i] != TY_USIZE && fields[i] != TY_U32)
            return 0;
    return n;
}

static bool slice_local(Ptx *p, unsigned id)
{
    return id && id < p->b->locals.len && type_get(p->c, p->b->locals.items[id].type)->kind == TY_SLICE;
}

static bool local_array(Ptx *p, unsigned id)
{
    return id < p->b->locals.len && !p->b->locals.items[id].is_workgroup &&
           type_get(p->c, p->b->locals.items[id].type)->kind == TY_ARRAY;
}

static bool tile_local(Ptx *p, unsigned id)
{
    return id < p->b->locals.len && type_get(p->c, p->b->locals.items[id].type)->kind == TY_TILE;
}

static bool ptx_reg_tile(Ptx *p, TypeId t)
{
    if (p->helper || type_kind(p->c, t) != TY_TILE)
        return false;
    TypeId e = type_elem(p->c, t);
    unsigned m = type_tile_rows(p->c, t), n = type_tile_cols(p->c, t);
    return (e == TY_F32 || e == TY_I32) && m == 16 && (n == 8 || n == 16);
}

static uint64_t ptx_op_min_u64(Ptx *p, KirOperand op)
{
    if (op.kind == KO_CONST) {
        ConstValue cv = p->b->consts.items[op.konst];
        return (cv.kind == CV_INT && !cv.neg) ? (uint64_t)cv.mag : 0;
    }
    if ((op.kind == KO_COPY || op.kind == KO_MOVE) && op.place.base_kind == KB_LOCAL &&
        !op.place.nproj && op.place.base < p->b->locals.len) {
        if (p->cur_min) return p->cur_min[op.place.base];
        if (p->min_u64) return p->min_u64[op.place.base];
    }
    return 0;
}

static uint64_t ptx_op_max_u64(Ptx *p, KirOperand op)
{
    if (op.kind == KO_CONST) {
        ConstValue cv = p->b->consts.items[op.konst];
        return (cv.kind == CV_INT && !cv.neg) ? (uint64_t)cv.mag : UINT64_MAX;
    }
    if ((op.kind == KO_COPY || op.kind == KO_MOVE) && op.place.base_kind == KB_LOCAL &&
        !op.place.nproj && op.place.base < p->b->locals.len) {
        if (p->cur_max) return p->cur_max[op.place.base];
        if (p->max_u64) return p->max_u64[op.place.base];
    }
    return UINT64_MAX;
}

static bool ptx_op_const_u64(Ptx *p, KirOperand op, uint64_t *out)
{
    if (op.kind == KO_CONST) {
        ConstValue cv = p->b->consts.items[op.konst];
        if (cv.kind == CV_INT && !cv.neg) { *out = (uint64_t)cv.mag; return true; }
        return false;
    }
    if ((op.kind == KO_COPY || op.kind == KO_MOVE) && op.place.base_kind == KB_LOCAL &&
        !op.place.nproj && op.place.base < p->b->locals.len) {
        uint64_t lo = ptx_op_min_u64(p, op);
        uint64_t hi = ptx_op_max_u64(p, op);
        if (lo == hi && hi != UINT64_MAX) { *out = hi; return true; }
    }
    return false;
}

static void ptx_eval_stmt_range(Ptx *p, const KirStmt *st, uint64_t *min_out, uint64_t *max_out)
{
    *min_out = 0;
    *max_out = UINT64_MAX;
    const KirBody *b = p->b;
    const KirRvalue *rv = &st->rv;
    const KirOperand *ops = rv->nops ? &b->operands.items[rv->first_op] : NULL;
    if (rv->kind == KR_USE && rv->nops == 1) {
        *min_out = ptx_op_min_u64(p, ops[0]);
        *max_out = ptx_op_max_u64(p, ops[0]);
        return;
    }
    if (rv->kind == KR_CAST && rv->nops == 1) {
        TypeId ft = ops[0].type, tt = st->place.type;
        if ((ft == TY_U8 || ft == TY_U16 || ft == TY_U32 || ft == TY_U64 || ft == TY_USIZE) &&
            (tt == TY_U32 || tt == TY_U64 || tt == TY_USIZE) && width(tt) >= width(ft)) {
            *min_out = ptx_op_min_u64(p, ops[0]);
            *max_out = ptx_op_max_u64(p, ops[0]);
        }
        return;
    }
    if (rv->kind == KR_GPU_OP && rv->nops == 0) {
        if (rv->op == KG_SG_LANE) { *max_out = 31; return; }
        if (rv->op == KG_SG_INDEX) { *max_out = p->cur_sg_max ? p->cur_sg_max : 31; return; }
        if (rv->op == KG_WG_LOCAL_INDEX) { *max_out = p->cur_tid_max ? p->cur_tid_max : 1023; return; }
        return;
    }
    TypeId dt = st->place.type;
    if (rv->kind == KR_BINARY && rv->nops == 2 &&
        (dt == TY_U32 || dt == TY_U64 || dt == TY_USIZE)) {
        uint64_t lo_a = ptx_op_min_u64(p, ops[0]), hi_a = ptx_op_max_u64(p, ops[0]);
        uint64_t lo_b = ptx_op_min_u64(p, ops[1]), hi_b = ptx_op_max_u64(p, ops[1]);
        uint64_t kc = 0;
        switch (rv->op) {
        case BOP_BIT_AND:
            if (lo_a == hi_a && lo_b == hi_b && hi_a != UINT64_MAX && hi_b != UINT64_MAX) {
                *min_out = *max_out = hi_a & hi_b;
            } else {
                *max_out = hi_a < hi_b ? hi_a : hi_b;
            }
            return;
        case BOP_BIT_OR:
            if (lo_a == hi_a && lo_b == hi_b && hi_a != UINT64_MAX && hi_b != UINT64_MAX) {
                *min_out = *max_out = hi_a | hi_b;
            } else if (hi_a != UINT64_MAX && hi_b != UINT64_MAX && hi_a <= UINT64_MAX - hi_b) {
                *min_out = lo_a > lo_b ? lo_a : lo_b;
                *max_out = hi_a + hi_b;
            }
            return;
        case BOP_BIT_XOR:
            if (lo_a == hi_a && lo_b == hi_b && hi_a != UINT64_MAX && hi_b != UINT64_MAX) {
                *min_out = *max_out = hi_a ^ hi_b;
            } else if (hi_a != UINT64_MAX && hi_b != UINT64_MAX && hi_a <= UINT64_MAX - hi_b) {
                *max_out = hi_a + hi_b;
            }
            return;
        case BOP_SHR:
            if (ptx_op_const_u64(p, ops[1], &kc) && kc < 64) {
                *min_out = lo_a >> kc;
                *max_out = (hi_a != UINT64_MAX) ? (hi_a >> kc) : (UINT64_MAX >> kc);
            }
            return;
        case BOP_SHL:
            if (ptx_op_const_u64(p, ops[1], &kc) && kc < 64 && hi_a != UINT64_MAX &&
                hi_a <= (UINT64_MAX >> kc)) {
                *min_out = lo_a << kc;
                *max_out = hi_a << kc;
            }
            return;
        case BOP_DIV:
            if (ptx_op_const_u64(p, ops[1], &kc) && kc > 0 && hi_a != UINT64_MAX) {
                *min_out = lo_a / kc;
                *max_out = hi_a / kc;
            }
            return;
        case BOP_REM:
            if (ptx_op_const_u64(p, ops[1], &kc) && kc > 0) {
                if (lo_a == hi_a && hi_a != UINT64_MAX) {
                    *min_out = *max_out = hi_a % kc;
                } else if (hi_a < kc) {
                    *min_out = lo_a; *max_out = hi_a;
                } else {
                    *max_out = kc - 1;
                }
            }
            return;
        case BOP_ADD:
        case BOP_ADD_WRAP:
            if (hi_a != UINT64_MAX && hi_b != UINT64_MAX && hi_a <= UINT64_MAX - hi_b) {
                *min_out = lo_a + lo_b;
                *max_out = hi_a + hi_b;
            }
            return;
        case BOP_SUB:
        case BOP_SUB_WRAP:
            if (hi_a != UINT64_MAX && hi_b != UINT64_MAX && lo_a >= hi_b) {
                *min_out = lo_a - hi_b;
                *max_out = hi_a - lo_b;
            } else if (rv->op == BOP_SUB && hi_a != UINT64_MAX) {
                *max_out = hi_a;
            }
            return;
        case BOP_MUL:
        case BOP_MUL_WRAP:
            if (hi_a != UINT64_MAX && hi_b != UINT64_MAX && (hi_a == 0 || hi_b <= UINT64_MAX / hi_a)) {
                *min_out = lo_a * lo_b;
                *max_out = hi_a * hi_b;
            }
            return;
        default:
            return;
        }
    }
}

static void ptx_dfs_rpo(const KirBody *b, unsigned u, bool *vis, unsigned *post, unsigned *npost)
{
    if (u >= b->blocks.len || vis[u]) return;
    vis[u] = true;
    const KirTerm *t = &b->blocks.items[u].term;
    if (t->kind == KT_GOTO) {
        ptx_dfs_rpo(b, t->target, vis, post, npost);
    } else if (t->kind == KT_BRANCH) {
        ptx_dfs_rpo(b, t->target, vis, post, npost);
        ptx_dfs_rpo(b, t->other, vis, post, npost);
    }
    post[(*npost)++] = u;
}

static unsigned ptx_dom_intersect(const unsigned *idom, const unsigned *rpo_idx, unsigned a, unsigned b)
{
    while (a != b) {
        while (rpo_idx[a] > rpo_idx[b]) a = idom[a];
        while (rpo_idx[b] > rpo_idx[a]) b = idom[b];
    }
    return a;
}

static bool ptx_dominates(const unsigned *idom, unsigned a, unsigned b)
{
    while (b != a && b != 0 && idom[b] != UINT32_MAX && idom[b] != b)
        b = idom[b];
    return b == a;
}

static void ptx_compute_dom(const KirBody *b, unsigned *idom, unsigned *rpo, unsigned *rpo_len_out,
                            unsigned *pred_cnt, unsigned *sole_pred)
{
    unsigned nb = b->blocks.len;
    bool *vis = calloc(nb ? nb : 1, sizeof *vis);
    unsigned *post = malloc((nb ? nb : 1) * sizeof *post);
    unsigned *rpo_idx = malloc((nb ? nb : 1) * sizeof *rpo_idx);
    unsigned npost = 0;
    if (nb > 0) ptx_dfs_rpo(b, 0, vis, post, &npost);
    for (unsigned i = 0; i < nb; i++) {
        idom[i] = UINT32_MAX;
        rpo_idx[i] = UINT32_MAX;
        pred_cnt[i] = 0;
        sole_pred[i] = UINT32_MAX;
    }
    for (unsigned i = 0; i < npost; i++) {
        unsigned u = post[npost - 1u - i];
        rpo[i] = u;
        rpo_idx[u] = i;
    }
    *rpo_len_out = npost;
    for (unsigned i = 0; i < npost; i++) {
        unsigned u = rpo[i];
        const KirTerm *t = &b->blocks.items[u].term;
        unsigned succs[2];
        unsigned ns = 0;
        if (t->kind == KT_GOTO) succs[ns++] = t->target;
        else if (t->kind == KT_BRANCH) { succs[ns++] = t->target; succs[ns++] = t->other; }
        for (unsigned k = 0; k < ns; k++) {
            unsigned v = succs[k];
            if (v < nb && vis[v]) {
                pred_cnt[v]++;
                sole_pred[v] = u;
            }
        }
    }
    if (npost > 0) idom[0] = 0;
    bool changed = true;
    while (changed) {
        changed = false;
        for (unsigned i = 1; i < npost; i++) {
            unsigned u = rpo[i];
            unsigned new_idom = UINT32_MAX;
            for (unsigned pi = 0; pi < npost; pi++) {
                unsigned p_bb = rpo[pi];
                const KirTerm *t = &b->blocks.items[p_bb].term;
                bool is_pred = (t->kind == KT_GOTO && t->target == u) ||
                               (t->kind == KT_BRANCH && (t->target == u || t->other == u));
                if (!is_pred || idom[p_bb] == UINT32_MAX) continue;
                new_idom = (new_idom == UINT32_MAX) ? p_bb : ptx_dom_intersect(idom, rpo_idx, p_bb, new_idom);
            }
            if (new_idom != UINT32_MAX && idom[u] != new_idom) {
                idom[u] = new_idom;
                changed = true;
            }
        }
    }
    free(vis); free(post); free(rpo_idx);
}

static bool ptx_extract_branch_bound(Ptx *p, unsigned pred_bb, bool take_true,
                                     unsigned *var_out, bool *has_min_out, uint64_t *min_out,
                                     bool *has_max_out, uint64_t *max_out)
{
    *has_min_out = false; *has_max_out = false;
    *min_out = 0; *max_out = UINT64_MAX;
    const KirBody *b = p->b;
    const KirBlock *pb = &b->blocks.items[pred_bb];
    if (pb->term.kind != KT_BRANCH) return false;
    KirOperand cond = b->operands.items[pb->term.first_op];
    if ((cond.kind != KO_COPY && cond.kind != KO_MOVE) || cond.place.base_kind != KB_LOCAL || cond.place.nproj)
        return false;
    unsigned cl = p->copy_of ? p->copy_of[cond.place.base] : cond.place.base;
    for (int si = (int)pb->stmts.len - 1; si >= 0; si--) {
        const KirStmt *st = &pb->stmts.items[si];
        if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj) continue;
        unsigned dl = p->copy_of ? p->copy_of[st->place.base] : st->place.base;
        if (dl != cl) continue;
        if (st->rv.kind != KR_BINARY || st->rv.nops != 2) return false;
        const KirOperand *ops = &b->operands.items[st->rv.first_op];
        TypeId lt = ops[0].type;
        if (lt != TY_U8 && lt != TY_U16 && lt != TY_U32 && lt != TY_U64 && lt != TY_USIZE)
            return false;
        if ((ops[0].kind != KO_COPY && ops[0].kind != KO_MOVE) ||
            ops[0].place.base_kind != KB_LOCAL || ops[0].place.nproj)
            return false;
        uint64_t kc = 0;
        if (!ptx_op_const_u64(p, ops[1], &kc)) return false;
        unsigned vl = ops[0].place.base;
        for (int sj = si - 1; sj >= 0; sj--) {
            const KirStmt *s2 = &pb->stmts.items[sj];
            if (s2->kind == KS_ASSIGN && s2->place.base_kind == KB_LOCAL && !s2->place.nproj &&
                s2->place.base == vl && s2->rv.kind == KR_USE && s2->rv.nops == 1) {
                KirOperand src = b->operands.items[s2->rv.first_op];
                if ((src.kind == KO_COPY || src.kind == KO_MOVE) &&
                    src.place.base_kind == KB_LOCAL && !src.place.nproj) {
                    vl = src.place.base;
                }
            }
        }
        unsigned op = st->rv.op;
        *var_out = vl;
        if (take_true) {
            if (op == BOP_LT && kc > 0) { *has_max_out = true; *max_out = kc - 1; return true; }
            if (op == BOP_LE) { *has_max_out = true; *max_out = kc; return true; }
            if (op == BOP_GT && kc < UINT64_MAX) { *has_min_out = true; *min_out = kc + 1; return true; }
            if (op == BOP_GE) { *has_min_out = true; *min_out = kc; return true; }
            if (op == BOP_EQ) { *has_min_out = true; *min_out = kc; *has_max_out = true; *max_out = kc; return true; }
        } else {
            if (op == BOP_GE && kc > 0) { *has_max_out = true; *max_out = kc - 1; return true; }
            if (op == BOP_GT) { *has_max_out = true; *max_out = kc; return true; }
            if (op == BOP_LE && kc < UINT64_MAX) { *has_min_out = true; *min_out = kc + 1; return true; }
            if (op == BOP_LT) { *has_min_out = true; *min_out = kc; return true; }
            if (op == BOP_NE) { *has_min_out = true; *min_out = kc; *has_max_out = true; *max_out = kc; return true; }
        }
        return false;
    }
    return false;
}

static bool ptx_var_safe_in_dom(const KirBody *b, const unsigned *idom, unsigned root_bb,
                                unsigned header_bb, unsigned var)
{
    for (unsigned bi = 0; bi < b->blocks.len; bi++) {
        if (bi == root_bb || !ptx_dominates(idom, root_bb, bi)) continue;
        const KirBlock *bb = &b->blocks.items[bi];
        /* A pure loop-latch block that jumps directly back to header_bb cannot affect any
         * other dominated block without re-checking the header guard. */
        if (bb->term.kind == KT_GOTO && bb->term.target == header_bb) continue;
        for (unsigned si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && !st->place.nproj &&
                st->place.base == var)
                return false;
        }
    }
    return true;
}

static void ptx_analyze_bounds(Ptx *p)
{
    const KirBody *b = p->b;
    unsigned nl = b->locals.len;
    uint32_t *writes = calloc(nl ? nl : 1, sizeof *writes);
    uint64_t *mn = calloc(nl ? nl : 1, sizeof *mn);
    uint64_t *mx = malloc((nl ? nl : 1) * sizeof *mx);
    unsigned *cop = malloc((nl ? nl : 1) * sizeof *cop);
    unsigned *lof = calloc(nl ? nl : 1, sizeof *lof);
    uint64_t *slen = calloc(nl ? nl : 1, sizeof *slen);
    unsigned *wg_tid = calloc(nl ? nl : 1, sizeof *wg_tid);
    unsigned *sg_idx = calloc(nl ? nl : 1, sizeof *sg_idx);
    unsigned *sg_cnt = calloc(nl ? nl : 1, sizeof *sg_cnt);
    for (unsigned i = 0; i < nl; i++) { mx[i] = UINT64_MAX; cop[i] = i; }
    for (unsigned i = 1; i <= b->nparams && i < nl; i++) {
        writes[i] = 1;
        if (p->param_min) mn[i] = p->param_min[i];
        if (p->param_max) mx[i] = p->param_max[i];
    }
    for (unsigned bi = 0; bi < b->blocks.len; bi++) {
        const KirBlock *bb = &b->blocks.items[bi];
        for (unsigned si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && !st->place.nproj &&
                st->place.base < nl) {
                writes[st->place.base]++;
                if (st->rv.kind == KR_GPU_OP && st->rv.nops == 0) {
                    if (st->rv.op == KG_WG_LOCAL_INDEX) wg_tid[st->place.base] = 1;
                    else if (st->rv.op == KG_SG_INDEX) sg_idx[st->place.base] = 1;
                    else if (st->rv.op == KG_WG_SUBGROUP_COUNT) sg_cnt[st->place.base] = 1;
                }
            }
        }
    }
    p->ssa_writes = writes;
    p->min_u64 = mn;
    p->max_u64 = mx;
    p->copy_of = cop;
    p->len_of = lof;
    p->shared_len = slen;
    p->is_wg_tid = wg_tid;
    p->is_sg_idx = sg_idx;
    p->is_sg_cnt = sg_cnt;
    p->cur_min = NULL;
    p->cur_max = NULL;

    /* Propagate SSA copies, KR_LEN identities, @workgroup slice lengths, and sound unsigned upper bounds. */
    for (int pass = 0; pass < 6; pass++) {
        bool changed = false;
        for (unsigned bi = 0; bi < b->blocks.len; bi++) {
            const KirBlock *bb = &b->blocks.items[bi];
            for (unsigned si = 0; si < bb->stmts.len; si++) {
                const KirStmt *st = &bb->stmts.items[si];
                if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj)
                    continue;
                unsigned d = st->place.base;
                if (d >= nl || writes[d] != 1) continue;
                const KirRvalue *rv = &st->rv;
                const KirOperand *ops = rv->nops ? &b->operands.items[rv->first_op] : NULL;
                if (rv->kind == KR_USE && rv->nops == 1) {
                    if ((ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) &&
                        ops[0].place.base_kind == KB_LOCAL && !ops[0].place.nproj &&
                        ops[0].place.base < nl && writes[ops[0].place.base] == 1) {
                        unsigned s_l = ops[0].place.base;
                        unsigned r = cop[s_l];
                        if (cop[d] != r) { cop[d] = r; changed = true; }
                        if (lof[s_l] && lof[d] != lof[s_l]) { lof[d] = lof[s_l]; changed = true; }
                        if (slen[s_l] && slen[d] != slen[s_l]) { slen[d] = slen[s_l]; changed = true; }
                        if (wg_tid[s_l] && !wg_tid[d]) { wg_tid[d] = 1; changed = true; }
                        if (sg_idx[s_l] && !sg_idx[d]) { sg_idx[d] = 1; changed = true; }
                        if (sg_cnt[s_l] && !sg_cnt[d]) { sg_cnt[d] = 1; changed = true; }
                    }
                } else if (rv->kind == KR_LEN && rv->nops == 1) {
                    if ((ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) &&
                        ops[0].place.base_kind == KB_LOCAL && !ops[0].place.nproj &&
                        ops[0].place.base < nl && writes[ops[0].place.base] == 1) {
                        unsigned lid = cop[ops[0].place.base] + 1u;
                        if (lof[d] != lid) { lof[d] = lid; changed = true; }
                    }
                } else if (rv->kind == KR_SLICE && rv->nops == 2 &&
                           rv->place.base_kind == KB_LOCAL && !rv->place.nproj &&
                           b->locals.items[rv->place.base].is_workgroup &&
                           type_get(p->c, rv->place.type)->kind == TY_ARRAY) {
                    uint64_t lo = 0, hi = 0;
                    uint64_t alen = type_get(p->c, rv->place.type)->n;
                    if (ptx_op_const_u64(p, ops[0], &lo) && ptx_op_const_u64(p, ops[1], &hi) &&
                        lo <= hi && hi <= alen) {
                        uint64_t nl_len = hi - lo;
                        if (slen[d] != nl_len) { slen[d] = nl_len; changed = true; }
                    }
                } else if (rv->kind == KR_CAST && rv->nops == 1) {
                    if ((ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) &&
                        ops[0].place.base_kind == KB_LOCAL && !ops[0].place.nproj &&
                        ops[0].place.base < nl) {
                        unsigned s_l = ops[0].place.base;
                        if (wg_tid[s_l] && !wg_tid[d]) { wg_tid[d] = 1; changed = true; }
                        if (sg_idx[s_l] && !sg_idx[d]) { sg_idx[d] = 1; changed = true; }
                        if (sg_cnt[s_l] && !sg_cnt[d]) { sg_cnt[d] = 1; changed = true; }
                    }
                }
                uint64_t nmin = 0, nmax = UINT64_MAX;
                ptx_eval_stmt_range(p, st, &nmin, &nmax);
                if (nmin > mn[d] && nmin <= mx[d]) { mn[d] = nmin; changed = true; }
                if (nmax < mx[d] && nmax >= mn[d]) { mx[d] = nmax; changed = true; }
            }
        }
        if (!changed) break;
    }
}

static bool ptx_tile_bounds_safe(Ptx *p, unsigned slice_l, KirOperand off_op, KirOperand str_op,
                                 unsigned mr, unsigned mc)
{
    if (!p->shared_len || slice_l >= p->b->locals.len) return false;
    uint64_t sl = p->shared_len[slice_l];
    if (!sl) return false;
    if (mr == 0 || mc == 0) return true;
    uint64_t mo = ptx_op_max_u64(p, off_op);
    uint64_t ms = ptx_op_max_u64(p, str_op);
    if (mo == UINT64_MAX || ms == UINT64_MAX) return false;
    uint64_t rl = (uint64_t)(mr - 1u), cl = (uint64_t)(mc - 1u);
    if (rl > 0 && ms > UINT64_MAX / rl) return false;
    uint64_t span = rl * ms;
    if (span > UINT64_MAX - cl) return false;
    uint64_t loff = span + cl;
    if (loff > UINT64_MAX - mo) return false;
    return mo + loff < sl;
}

static const char *place_space(Ptx *p, unsigned base);
static const KirBody *instance_body(const KirProgram *program, InstId instance);

typedef struct {
    unsigned preheader_bb;
    unsigned check_bb;
    unsigned header_bb;
    unsigned iv_local;
    bool is_for_last; /* If true, limit_op is inclusive `last` (already guarded > 0 in preheader). */
    unsigned slice_root;
    unsigned idx_root;
    KirOperand limit_op;
    KirOperand base_op;
    bool has_base;
    KirOperand base2_op;
    bool has_base2;
    KirOperand stride_op;
    bool has_stride;
    uint64_t mult;
    uint64_t slack;
} PtxHoistCheck;

static bool ptx_strictly_dom(const unsigned *idom, unsigned a, unsigned b)
{
    return a != b && ptx_dominates(idom, a, b);
}

static bool ptx_is_loop_inv(Ptx *p, const unsigned *idom, const unsigned *def_bb,
                            const KirStmt **def_st, unsigned header_bb, KirOperand op, int depth)
{
    if (depth <= 0) return false;
    if (op.kind == KO_CONST) {
        ConstValue cv = p->b->consts.items[op.konst];
        return cv.kind == CV_INT && !cv.neg;
    }
    if ((op.kind != KO_COPY && op.kind != KO_MOVE) || op.place.base_kind != KB_LOCAL || op.place.nproj)
        return false;
    unsigned l = p->copy_of ? p->copy_of[op.place.base] : op.place.base;
    if (l >= p->b->locals.len || p->b->locals.items[l].type != TY_USIZE || p->ssa_writes[l] != 1)
        return false;
    if (def_bb[l] != UINT32_MAX && ptx_strictly_dom(idom, def_bb[l], header_bb))
        return true;
    const KirStmt *st = def_st[l];
    if (!st) return false;
    const KirRvalue *rv = &st->rv;
    const KirOperand *ops = rv->nops ? &p->b->operands.items[rv->first_op] : NULL;
    if (rv->kind == KR_USE && rv->nops == 1)
        return ptx_is_loop_inv(p, idom, def_bb, def_st, header_bb, ops[0], depth - 1);
    if (rv->kind == KR_BINARY && rv->nops == 2 && st->place.type == TY_USIZE) {
        if (rv->op == BOP_ADD || rv->op == BOP_ADD_WRAP ||
            rv->op == BOP_SUB || rv->op == BOP_SUB_WRAP ||
            rv->op == BOP_MUL || rv->op == BOP_MUL_WRAP ||
            rv->op == BOP_BIT_AND || rv->op == BOP_BIT_OR) {
            return ptx_is_loop_inv(p, idom, def_bb, def_st, header_bb, ops[0], depth - 1) &&
                   ptx_is_loop_inv(p, idom, def_bb, def_st, header_bb, ops[1], depth - 1);
        }
        if ((rv->op == BOP_SHL || rv->op == BOP_SHR) && ops[1].kind == KO_CONST) {
            ConstValue cv = p->b->consts.items[ops[1].konst];
            if (cv.kind == CV_INT && !cv.neg && cv.mag < 64)
                return ptx_is_loop_inv(p, idom, def_bb, def_st, header_bb, ops[0], depth - 1);
        }
    }
    return false;
}

static void ptx_emit_inv_expr(Ptx *p, const unsigned *idom, const unsigned *def_bb,
                              const KirStmt **def_st, unsigned header_bb, KirOperand op,
                              const char *dst, int depth)
{
    if (op.kind == KO_CONST) {
        ConstValue cv = p->b->consts.items[op.konst];
        fprintf(p->f, "      mov.u64 %s, %" PRIu64 ";\n", dst, (uint64_t)cv.mag);
        return;
    }
    unsigned l = p->copy_of ? p->copy_of[op.place.base] : op.place.base;
    if (def_bb[l] != UINT32_MAX && ptx_strictly_dom(idom, def_bb[l], header_bb)) {
        fprintf(p->f, "      mov.b64 %s, d%u;\n", dst, l);
        return;
    }
    const KirStmt *st = def_st[l];
    const KirRvalue *rv = &st->rv;
    const KirOperand *ops = &p->b->operands.items[rv->first_op];
    if (rv->kind == KR_USE) {
        ptx_emit_inv_expr(p, idom, def_bb, def_st, header_bb, ops[0], dst, depth - 1);
        return;
    }
    if (rv->op == BOP_SHL || rv->op == BOP_SHR) {
        ConstValue cv = p->b->consts.items[ops[1].konst];
        char ta[24];
        snprintf(ta, sizeof ta, "ta_%d", depth);
        fprintf(p->f, "      { .reg .u64 %s;\n", ta);
        ptx_emit_inv_expr(p, idom, def_bb, def_st, header_bb, ops[0], ta, depth - 1);
        fprintf(p->f, "      %s %s, %s, %" PRIu64 "; }\n",
                rv->op == BOP_SHL ? "shl.b64" : "shr.u64", dst, ta, (uint64_t)cv.mag);
        return;
    }
    char ta[24], tb[24];
    snprintf(ta, sizeof ta, "ta_%d", depth);
    snprintf(tb, sizeof tb, "tb_%d", depth);
    fprintf(p->f, "      { .reg .u64 %s, %s;\n", ta, tb);
    ptx_emit_inv_expr(p, idom, def_bb, def_st, header_bb, ops[0], ta, depth - 1);
    ptx_emit_inv_expr(p, idom, def_bb, def_st, header_bb, ops[1], tb, depth - 1);
    const char *ins = (rv->op == BOP_ADD || rv->op == BOP_ADD_WRAP) ? "add.u64" :
                      (rv->op == BOP_SUB || rv->op == BOP_SUB_WRAP) ? "sub.u64" :
                      (rv->op == BOP_MUL || rv->op == BOP_MUL_WRAP) ? "mul.lo.u64" :
                      rv->op == BOP_BIT_AND ? "and.b64" : "or.b64";
    fprintf(p->f, "      %s %s, %s, %s; }\n", ins, dst, ta, tb);
}

/* Match `op` as `iv * mult + slack_term` (returns true if `op` is monotonic in `iv` with constant mult >= 1). */
static bool ptx_match_iv_term(Ptx *p, const KirStmt **def_st, unsigned iv,
                              const uint64_t *blk_max, KirOperand op,
                              uint64_t *mult_out, uint64_t *slack_out, int depth)
{
    if (depth <= 0 || (op.kind != KO_COPY && op.kind != KO_MOVE) ||
        op.place.base_kind != KB_LOCAL || op.place.nproj)
        return false;
    unsigned l = p->copy_of ? p->copy_of[op.place.base] : op.place.base;
    if (l == iv) { *mult_out = 1; *slack_out = 0; return true; }
    const KirStmt *st = (l < p->b->locals.len && p->ssa_writes[l] == 1) ? def_st[l] : NULL;
    if (!st) return false;
    const KirRvalue *rv = &st->rv;
    const KirOperand *ops = rv->nops ? &p->b->operands.items[rv->first_op] : NULL;
    if (rv->kind == KR_USE && rv->nops == 1)
        return ptx_match_iv_term(p, def_st, iv, blk_max, ops[0], mult_out, slack_out, depth - 1);
    if (rv->kind == KR_BINARY && rv->nops == 2 && st->place.type == TY_USIZE) {
        uint64_t kc = 0;
        if (rv->op == BOP_MUL || rv->op == BOP_MUL_WRAP) {
            if (ptx_op_const_u64(p, ops[1], &kc) && kc > 0) {
                uint64_t m = 0, sl = 0;
                if (ptx_match_iv_term(p, def_st, iv, blk_max, ops[0], &m, &sl, depth - 1) &&
                    m <= UINT64_MAX / kc && sl <= UINT64_MAX / kc) {
                    *mult_out = m * kc; *slack_out = sl * kc; return true;
                }
            } else if (ptx_op_const_u64(p, ops[0], &kc) && kc > 0) {
                uint64_t m = 0, sl = 0;
                if (ptx_match_iv_term(p, def_st, iv, blk_max, ops[1], &m, &sl, depth - 1) &&
                    m <= UINT64_MAX / kc && sl <= UINT64_MAX / kc) {
                    *mult_out = m * kc; *slack_out = sl * kc; return true;
                }
            }
        } else if (rv->op == BOP_SHL && ptx_op_const_u64(p, ops[1], &kc) && kc < 32) {
            uint64_t f = 1ULL << kc;
            uint64_t m = 0, sl = 0;
            if (ptx_match_iv_term(p, def_st, iv, blk_max, ops[0], &m, &sl, depth - 1) &&
                m <= UINT64_MAX / f && sl <= UINT64_MAX / f) {
                *mult_out = m * f; *slack_out = sl * f; return true;
            }
        } else if (rv->op == BOP_ADD || rv->op == BOP_ADD_WRAP) {
            uint64_t m = 0, sl = 0;
            if (ptx_match_iv_term(p, def_st, iv, blk_max, ops[0], &m, &sl, depth - 1)) {
                uint64_t sm = UINT64_MAX;
                if (ptx_op_const_u64(p, ops[1], &kc)) sm = kc;
                else if (blk_max && (ops[1].kind == KO_COPY || ops[1].kind == KO_MOVE) &&
                         ops[1].place.base_kind == KB_LOCAL && !ops[1].place.nproj &&
                         ops[1].place.base < p->b->locals.len)
                    sm = blk_max[ops[1].place.base];
                if (sm != UINT64_MAX && sl <= UINT64_MAX - sm) {
                    *mult_out = m; *slack_out = sl + sm; return true;
                }
            } else if (ptx_match_iv_term(p, def_st, iv, blk_max, ops[1], &m, &sl, depth - 1)) {
                uint64_t sm = UINT64_MAX;
                if (ptx_op_const_u64(p, ops[0], &kc)) sm = kc;
                else if (blk_max && (ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) &&
                         ops[0].place.base_kind == KB_LOCAL && !ops[0].place.nproj &&
                         ops[0].place.base < p->b->locals.len)
                    sm = blk_max[ops[0].place.base];
                if (sm != UINT64_MAX && sl <= UINT64_MAX - sm) {
                    *mult_out = m; *slack_out = sl + sm; return true;
                }
            }
        }
    }
    return false;
}

/* Match `op` as `base + (iv * mult + slack) * stride` where base and stride are loop-invariant. */
static bool ptx_decompose_affine(Ptx *p, const unsigned *idom, const unsigned *def_bb,
                                 const KirStmt **def_st, unsigned header_bb, unsigned iv,
                                 const uint64_t *blk_max, KirOperand op,
                                 PtxHoistCheck *out, int depth)
{
    if (depth <= 0 || (op.kind != KO_COPY && op.kind != KO_MOVE) ||
        op.place.base_kind != KB_LOCAL || op.place.nproj)
        return false;
    unsigned l = p->copy_of ? p->copy_of[op.place.base] : op.place.base;
    if (l == iv) {
        out->has_base = false; out->has_stride = false; out->mult = 1; out->slack = 0;
        return true;
    }
    const KirStmt *st = (l < p->b->locals.len && p->ssa_writes[l] == 1) ? def_st[l] : NULL;
    if (!st) return false;
    const KirRvalue *rv = &st->rv;
    const KirOperand *ops = rv->nops ? &p->b->operands.items[rv->first_op] : NULL;
    if (rv->kind == KR_USE && rv->nops == 1)
        return ptx_decompose_affine(p, idom, def_bb, def_st, header_bb, iv, blk_max, ops[0], out, depth - 1);
    if (rv->kind == KR_BINARY && rv->nops == 2 && st->place.type == TY_USIZE) {
        if (rv->op == BOP_ADD || rv->op == BOP_ADD_WRAP) {
            /* Case 1: inv_base + iv_scaled */
            for (int side = 0; side < 2; side++) {
                KirOperand a = ops[side], b = ops[1 - side];
                if (!ptx_is_loop_inv(p, idom, def_bb, def_st, header_bb, a, 6)) continue;
                uint64_t m = 0, sl = 0;
                if (ptx_match_iv_term(p, def_st, iv, blk_max, b, &m, &sl, 6)) {
                    out->has_base = true; out->base_op = a;
                    out->has_stride = false; out->mult = m; out->slack = sl;
                    return true;
                }
                /* Check if `b` is `(iv_term) * inv_stride` or `base1 + (iv_term) * inv_stride`. */
                PtxHoistCheck sub = {0};
                if (ptx_decompose_affine(p, idom, def_bb, def_st, header_bb, iv, blk_max, b, &sub, depth - 1) &&
                    !sub.has_base2) {
                    if (!sub.has_base) {
                        out->has_base = true; out->base_op = a;
                        out->has_base2 = false;
                    } else {
                        out->has_base = true; out->base_op = sub.base_op;
                        out->has_base2 = true; out->base2_op = a;
                    }
                    out->has_stride = sub.has_stride; out->stride_op = sub.stride_op;
                    out->mult = sub.mult; out->slack = sub.slack;
                    return true;
                }
            }
        } else if (rv->op == BOP_MUL || rv->op == BOP_MUL_WRAP) {
            /* Case 2: (iv_term) * inv_stride */
            for (int side = 0; side < 2; side++) {
                KirOperand a = ops[side], b = ops[1 - side];
                uint64_t m = 0, sl = 0;
                if (ptx_match_iv_term(p, def_st, iv, blk_max, a, &m, &sl, 6) &&
                    ptx_is_loop_inv(p, idom, def_bb, def_st, header_bb, b, 6)) {
                    out->has_base = false;
                    out->has_stride = true; out->stride_op = b;
                    out->mult = m; out->slack = sl;
                    return true;
                }
            }
        }
    }
    return false;
}

static bool ptx_body_has_global_store(Ptx *p, const KirBody *b)
{
    for (unsigned bi = 0; bi < b->blocks.len; bi++) {
        const KirBlock *bb = &b->blocks.items[bi];
        for (unsigned si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN) {
                if (st->place.nproj && st->place.base_kind == KB_LOCAL &&
                    st->place.base < b->locals.len && !b->locals.items[st->place.base].is_workgroup &&
                    type_get(p->c, b->locals.items[st->place.base].type)->kind == TY_SLICE)
                    return true;
                if (st->rv.kind == KR_GPU_OP &&
                    (st->rv.op == KG_TILE_STORE || st->rv.op == KG_TILE_STORE_BOUNDS))
                    return true;
                if (st->rv.kind == KR_CALL) {
                    KirOperand fn = b->operands.items[st->rv.first_op];
                    if (fn.kind != KO_FN) return true;
                    const Decl *d = decl_get(p->c, fn.decl);
                    if (!(d->attrs & DA_INLINE)) return true;
                    const KirBody *h = instance_body(p->program, fn.inst);
                    if (!h || ptx_body_has_global_store(p, h)) return true;
                }
            }
        }
    }
    return false;
}

static bool ptx_loop_is_pure_read(Ptx *p, const bool *in_loop)
{
    const KirBody *b = p->b;
    for (unsigned bi = 0; bi < b->blocks.len; bi++) {
        if (!in_loop[bi]) continue;
        const KirBlock *bb = &b->blocks.items[bi];
        if (bb->term.kind == KT_RETURN || bb->term.kind == KT_UNREACHABLE)
            return false;
        for (unsigned si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind != KS_ASSIGN) continue;
            if (st->place.nproj && st->place.base_kind == KB_LOCAL && st->place.base < b->locals.len) {
                if (strcmp(place_space(p, st->place.base), "global") == 0)
                    return false;
            }
            if (st->rv.kind == KR_GPU_OP &&
                (st->rv.op == KG_TILE_STORE || st->rv.op == KG_TILE_STORE_BOUNDS)) {
                const KirOperand *ops = &b->operands.items[st->rv.first_op];
                if (ops[1].place.base_kind != KB_LOCAL || strcmp(place_space(p, ops[1].place.base), "global") == 0)
                    return false;
            }
            if (st->rv.kind == KR_CALL) {
                KirOperand fn = b->operands.items[st->rv.first_op];
                if (fn.kind != KO_FN) return false;
                const Decl *d = decl_get(p->c, fn.decl);
                if (d->attrs & DA_INLINE) {
                    const KirBody *h = instance_body(p->program, fn.inst);
                    if (!h || ptx_body_has_global_store(p, h)) return false;
                } else {
                    /* Allow pure math/builtin calls (no slice args). */
                    const KirOperand *ops = &b->operands.items[st->rv.first_op];
                    for (unsigned k = 1; k < st->rv.nops; k++) {
                        if (type_get(p->c, ops[k].type)->kind == TY_SLICE) return false;
                    }
                }
            }
        }
    }
    return true;
}

static bool ptx_extract_lt_limit(Ptx *p, const unsigned *idom, const unsigned *def_bb,
                                 const KirStmt **def_st, unsigned header_bb,
                                 unsigned *iv_out, KirOperand *lim_out)
{
    const KirBody *b = p->b;
    const KirBlock *hb = &b->blocks.items[header_bb];
    if (hb->term.kind != KT_BRANCH) return false;
    KirOperand cond = b->operands.items[hb->term.first_op];
    if ((cond.kind != KO_COPY && cond.kind != KO_MOVE) || cond.place.base_kind != KB_LOCAL || cond.place.nproj)
        return false;
    unsigned cl = p->copy_of ? p->copy_of[cond.place.base] : cond.place.base;
    for (int si = (int)hb->stmts.len - 1; si >= 0; si--) {
        const KirStmt *st = &hb->stmts.items[si];
        if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj) continue;
        unsigned dl = p->copy_of ? p->copy_of[st->place.base] : st->place.base;
        if (dl != cl) continue;
        if (st->rv.kind != KR_BINARY || st->rv.nops != 2 || st->rv.op != BOP_LT) return false;
        const KirOperand *ops = &b->operands.items[st->rv.first_op];
        if (ops[0].type != TY_USIZE || ops[1].type != TY_USIZE) return false;
        if ((ops[0].kind != KO_COPY && ops[0].kind != KO_MOVE) ||
            ops[0].place.base_kind != KB_LOCAL || ops[0].place.nproj)
            return false;
        if (!ptx_is_loop_inv(p, idom, def_bb, def_st, header_bb, ops[1], 4)) return false;
        unsigned vl = ops[0].place.base;
        for (int sj = si - 1; sj >= 0; sj--) {
            const KirStmt *s2 = &hb->stmts.items[sj];
            if (s2->kind == KS_ASSIGN && s2->place.base_kind == KB_LOCAL && !s2->place.nproj &&
                s2->place.base == vl && s2->rv.kind == KR_USE && s2->rv.nops == 1) {
                KirOperand src = b->operands.items[s2->rv.first_op];
                if ((src.kind == KO_COPY || src.kind == KO_MOVE) &&
                    src.place.base_kind == KB_LOCAL && !src.place.nproj)
                    vl = src.place.base;
            }
        }
        *iv_out = vl;
        *lim_out = ops[1];
        return true;
    }
    return false;
}

/* Verify that `iv` is written exactly once inside `in_loop`, and that write is `iv = iv + 1`. */
static bool ptx_iv_step_is_one(Ptx *p, const KirStmt **def_st, const bool *in_loop, unsigned iv)
{
    const KirBody *b = p->b;
    unsigned writes = 0;
    const KirStmt *wst = NULL;
    for (unsigned bi = 0; bi < b->blocks.len; bi++) {
        if (!in_loop[bi]) continue;
        const KirBlock *bb = &b->blocks.items[bi];
        for (unsigned si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && !st->place.nproj &&
                st->place.base == iv) {
                writes++;
                wst = st;
            }
        }
    }
    if (writes != 1 || !wst) return false;
    const KirRvalue *rv = &wst->rv;
    const KirOperand *ops = rv->nops ? &b->operands.items[rv->first_op] : NULL;
    /* Unwrap one KR_USE copy (KIR computes `t = iv + 1; iv = t;`). */
    if (rv->kind == KR_USE && rv->nops == 1 &&
        (ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) &&
        ops[0].place.base_kind == KB_LOCAL && !ops[0].place.nproj &&
        ops[0].place.base < b->locals.len && p->ssa_writes[ops[0].place.base] == 1) {
        unsigned r = p->copy_of ? p->copy_of[ops[0].place.base] : ops[0].place.base;
        if (!def_st[r]) return false;
        rv = &def_st[r]->rv;
        ops = rv->nops ? &b->operands.items[rv->first_op] : NULL;
    }
    if (rv->kind != KR_BINARY || rv->nops != 2 || (rv->op != BOP_ADD && rv->op != BOP_ADD_WRAP))
        return false;
    for (int side = 0; side < 2; side++) {
        uint64_t kc = 0;
        if (ptx_op_const_u64(p, ops[1 - side], &kc) && kc == 1) {
            KirOperand a = ops[side];
            if ((a.kind == KO_COPY || a.kind == KO_MOVE) && a.place.base_kind == KB_LOCAL && !a.place.nproj) {
                unsigned al = a.place.base;
                if (al == iv) return true;
                if (al < b->locals.len && p->ssa_writes[al] == 1) {
                    unsigned ar = p->copy_of ? p->copy_of[al] : al;
                    if (ar == iv) return true;
                    if (def_st[ar] && def_st[ar]->rv.kind == KR_USE && def_st[ar]->rv.nops == 1) {
                        KirOperand src = b->operands.items[def_st[ar]->rv.first_op];
                        if ((src.kind == KO_COPY || src.kind == KO_MOVE) &&
                            src.place.base_kind == KB_LOCAL && !src.place.nproj && src.place.base == iv)
                            return true;
                    }
                }
            }
        }
    }
    return false;
}

/* Recognize BunnyHopper's bottom-tested `for (iv in lo..hi)` loop at header `H`:
 *   P (preheader): iv = lo; last = hi - 1; step = 1; goto H
 *   H (header/body) -> ... -> T (latch test: iv == last ? exit : L) -> L (iv = iv + step; goto H) */
typedef struct {
    bool matched;
    unsigned preheader_bb;
    unsigned tail_bb;
    unsigned latch_bb;
    unsigned exit_bb;
    unsigned iv_local;
    KirOperand last_op;
    bool has_const_lo;
    uint64_t const_lo;
    bool has_const_last;
    uint64_t const_last;
} PtxForLoop;

static PtxForLoop ptx_match_for_loop(Ptx *p, const unsigned *idom, const unsigned *rpo, unsigned rpo_len,
                                     const unsigned *pred_cnt, const unsigned *sole_pred,
                                     const KirStmt **def_st, unsigned H)
{
    PtxForLoop fl = {0};
    const KirBody *b = p->b;
    unsigned nb = b->blocks.len, nl = b->locals.len;
    unsigned P = UINT32_MAX, L = UINT32_MAX, n_nonback = 0, n_back = 0;
    for (unsigned pi = 0; pi < rpo_len; pi++) {
        unsigned u = rpo[pi];
        const KirTerm *t = &b->blocks.items[u].term;
        bool is_pred = (t->kind == KT_GOTO && t->target == H) ||
                       (t->kind == KT_BRANCH && (t->target == H || t->other == H));
        if (!is_pred) continue;
        if (ptx_dominates(idom, H, u)) { n_back++; L = u; }
        else { n_nonback++; P = u; }
    }
    if (n_back != 1 || n_nonback != 1 || P == UINT32_MAX || L == UINT32_MAX) return fl;
    if (b->blocks.items[P].term.kind != KT_GOTO || b->blocks.items[P].term.target != H) return fl;
    if (b->blocks.items[L].term.kind != KT_GOTO || b->blocks.items[L].term.target != H) return fl;
    if (!ptx_strictly_dom(idom, P, H)) return fl;
    if (pred_cnt[L] != 1 || sole_pred[L] >= nb) return fl;
    unsigned T = sole_pred[L];
    const KirBlock *tb = &b->blocks.items[T];
    if (tb->term.kind != KT_BRANCH || tb->term.other != L) return fl;
    /* Find `BOP_EQ(iv, last)` in `T`. */
    KirOperand cond = b->operands.items[tb->term.first_op];
    if ((cond.kind != KO_COPY && cond.kind != KO_MOVE) || cond.place.base_kind != KB_LOCAL || cond.place.nproj)
        return fl;
    unsigned cl = p->copy_of ? p->copy_of[cond.place.base] : cond.place.base;
    unsigned iv = UINT32_MAX;
    KirOperand last_op = {0};
    for (int si = (int)tb->stmts.len - 1; si >= 0; si--) {
        const KirStmt *st = &tb->stmts.items[si];
        if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj) continue;
        unsigned dl = p->copy_of ? p->copy_of[st->place.base] : st->place.base;
        if (dl != cl) continue;
        if (st->rv.kind != KR_BINARY || st->rv.nops != 2 || st->rv.op != BOP_EQ) return fl;
        const KirOperand *ops = &b->operands.items[st->rv.first_op];
        if (ops[0].type != TY_USIZE || ops[1].type != TY_USIZE) return fl;
        if ((ops[0].kind != KO_COPY && ops[0].kind != KO_MOVE) ||
            ops[0].place.base_kind != KB_LOCAL || ops[0].place.nproj) return fl;
        iv = ops[0].place.base;
        last_op = ops[1];
        break;
    }
    if (iv >= nl) return fl;
    /* Verify `L` increments `iv = iv + step` where `step == 1`. */
    const KirBlock *lb = &b->blocks.items[L];
    bool inc_ok = false;
    for (int si = (int)lb->stmts.len - 1; si >= 0; si--) {
        const KirStmt *st = &lb->stmts.items[si];
        if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj || st->place.base != iv)
            continue;
        const KirRvalue *rv = &st->rv;
        const KirOperand *ops = rv->nops ? &b->operands.items[rv->first_op] : NULL;
        if (rv->kind == KR_USE && rv->nops == 1 &&
            (ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) &&
            ops[0].place.base_kind == KB_LOCAL && !ops[0].place.nproj &&
            ops[0].place.base < nl && p->ssa_writes[ops[0].place.base] == 1) {
            unsigned r = p->copy_of ? p->copy_of[ops[0].place.base] : ops[0].place.base;
            if (!def_st[r]) break;
            rv = &def_st[r]->rv;
            ops = rv->nops ? &b->operands.items[rv->first_op] : NULL;
        }
        if (rv->kind != KR_BINARY || rv->nops != 2 || (rv->op != BOP_ADD && rv->op != BOP_ADD_WRAP))
            break;
        for (int side = 0; side < 2; side++) {
            uint64_t kc = 0;
            KirOperand a = ops[side], s_op = ops[1 - side];
            if ((a.kind == KO_COPY || a.kind == KO_MOVE) && a.place.base_kind == KB_LOCAL &&
                !a.place.nproj && a.place.base == iv) {
                if (ptx_op_const_u64(p, s_op, &kc) && kc == 1) { inc_ok = true; break; }
            }
        }
        break;
    }
    if (!inc_ok) return fl;
    /* Verify `iv` is initialized in `P` (or strictly dominating `H`) and find `const_lo` / `const_last`. */
    const KirBlock *pb = &b->blocks.items[P];
    bool init_found = false;
    for (int si = (int)pb->stmts.len - 1; si >= 0; si--) {
        const KirStmt *st = &pb->stmts.items[si];
        if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && !st->place.nproj &&
            st->place.base == iv && st->rv.kind == KR_USE && st->rv.nops == 1) {
            init_found = true;
            uint64_t lo_k = 0;
            if (ptx_op_const_u64(p, b->operands.items[st->rv.first_op], &lo_k)) {
                fl.has_const_lo = true;
                fl.const_lo = lo_k;
            }
            break;
        }
    }
    if (!init_found) return fl;
    uint64_t last_k = 0;
    if (ptx_op_const_u64(p, last_op, &last_k)) {
        fl.has_const_last = true;
        fl.const_last = last_k;
    }
    fl.matched = true;
    fl.preheader_bb = P;
    fl.tail_bb = T;
    fl.latch_bb = L;
    fl.exit_bb = tb->term.target;
    fl.iv_local = iv;
    fl.last_op = last_op;
    return fl;
}

static bool ptx_latch_is_pure_inc(const KirBody *b, unsigned L, unsigned iv)
{
    const KirBlock *lb = &b->blocks.items[L];
    if (lb->term.kind != KT_GOTO) return false;
    for (unsigned si = 0; si < lb->stmts.len; si++) {
        const KirStmt *st = &lb->stmts.items[si];
        if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj)
            return false;
        if (st->rv.kind != KR_USE && st->rv.kind != KR_BINARY && st->rv.kind != KR_UNARY)
            return false;
        /* Only allow writing iv or SSA temporaries (which cannot escape L). */
        if (st->place.base != iv && b->locals.items[st->place.base].type != TY_USIZE)
            return false;
    }
    return true;
}

typedef struct {
    unsigned full_cost;
    unsigned part_cost;
    bool has_mem_op;
    bool has_mma;
    bool has_barrier;
    bool has_call;
    bool has_iv_branch;
} PtxLoopCost;

static bool ptx_op_is_iv_derived(const KirOperand *op, unsigned iv, const bool *iv_der, unsigned nl)
{
    if (op->kind == KO_CONST) return true;
    if ((op->kind == KO_COPY || op->kind == KO_MOVE) &&
        op->place.base_kind == KB_LOCAL && !op->place.nproj && op->place.base < nl) {
        return op->place.base == iv || iv_der[op->place.base];
    }
    return false;
}

static PtxLoopCost ptx_measure_loop_cost(const KirBody *b, const bool *in_loop, unsigned L, unsigned T, unsigned iv)
{
    PtxLoopCost c = {0};
    unsigned nb = b->blocks.len, nl = b->locals.len;
    bool *iv_der = calloc(nl ? nl : 1, sizeof *iv_der);
    if (iv < nl) iv_der[iv] = true;
    for (unsigned bi = 0; bi < nb; bi++) {
        if (!in_loop[bi] || bi == L) continue;
        const KirBlock *bb = &b->blocks.items[bi];
        for (unsigned si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            switch (st->kind) {
            case KS_DROP:
            case KS_CHECK_BOUNDS:
                break;
            case KS_BARRIER:
                c.full_cost += 4;
                c.part_cost += 4;
                c.has_barrier = true;
                break;
            case KS_ASSIGN: {
                unsigned dst = (st->place.base_kind == KB_LOCAL && !st->place.nproj && st->place.base < nl)
                                   ? st->place.base : UINT32_MAX;
                const KirRvalue *rv = &st->rv;
                const KirOperand *ops = rv->nops ? &b->operands.items[rv->first_op] : NULL;
                switch (rv->kind) {
                case KR_USE: {
                    bool is_mem = st->place.nproj > 0;
                    if (!is_mem && rv->nops == 1 &&
                        (ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) && ops[0].place.nproj > 0)
                        is_mem = true;
                    if (is_mem) {
                        c.full_cost += 2;
                        c.part_cost += 2;
                        c.has_mem_op = true;
                    } else if (dst != UINT32_MAX && rv->nops == 1 && ptx_op_is_iv_derived(&ops[0], iv, iv_der, nl)) {
                        iv_der[dst] = true;
                    }
                    break;
                }
                case KR_CAST: {
                    TypeId dt = st->place.type;
                    TypeId st_ty = rv->nops ? ops[0].type : TY_VOID;
                    bool f_conv = (dt == TY_F32 || dt == TY_F64 || dt == TY_F16 ||
                                   st_ty == TY_F32 || st_ty == TY_F64 || st_ty == TY_F16);
                    if (f_conv) {
                        c.full_cost += 1;
                        c.part_cost += 1;
                    } else if (dst != UINT32_MAX && rv->nops == 1 && ptx_op_is_iv_derived(&ops[0], iv, iv_der, nl)) {
                        iv_der[dst] = true;
                    }
                    break;
                }
                case KR_BINARY:
                case KR_UNARY: {
                    bool all_iv = rv->nops > 0;
                    for (unsigned oi = 0; oi < rv->nops; oi++) {
                        if (!ptx_op_is_iv_derived(&ops[oi], iv, iv_der, nl)) { all_iv = false; break; }
                    }
                    if (all_iv) {
                        if (dst != UINT32_MAX) iv_der[dst] = true;
                        c.part_cost += 1;
                    } else {
                        c.full_cost += 1;
                        c.part_cost += 1;
                    }
                    break;
                }
                case KR_GPU_OP: {
                    KirGpuOp gop = (KirGpuOp)rv->op;
                    if (gop == KG_TILE_MMA) {
                        c.full_cost += 2;
                        c.part_cost += 2;
                        c.has_mma = true;
                    } else if (gop >= KG_TILE_LOAD && gop <= KG_TILE_STORE_BOUNDS) {
                        c.full_cost += 3;
                        c.part_cost += 3;
                        c.has_mma = true;
                    } else if (gop == KG_SUBGROUP_BARRIER) {
                        c.full_cost += 2;
                        c.part_cost += 2;
                        c.has_barrier = true;
                    } else if (gop >= KG_WG_ID_X && gop <= KG_WG_SUBGROUP_COUNT) {
                        c.full_cost += 1;
                        c.part_cost += 1;
                    } else {
                        c.full_cost += 4;
                        c.part_cost += 4;
                    }
                    break;
                }
                case KR_CALL:
                    c.full_cost += 8;
                    c.part_cost += 8;
                    c.has_call = true;
                    break;
                default:
                    c.full_cost += 1;
                    c.part_cost += 1;
                    break;
                }
                break;
            }
            default:
                c.full_cost += 1;
                c.part_cost += 1;
                break;
            }
        }
        if (bi != T && bb->term.kind == KT_BRANCH) {
            const KirOperand *cond = bb->term.nops ? &b->operands.items[bb->term.first_op] : NULL;
            if (cond && ptx_op_is_iv_derived(cond, iv, iv_der, nl)) {
                c.has_iv_branch = true;
                c.part_cost += 2;
            } else {
                c.full_cost += 2;
                c.part_cost += 2;
            }
        }
    }
    free(iv_der);
    if (c.full_cost == 0) c.full_cost = 1;
    if (c.part_cost == 0) c.part_cost = 1;
    return c;
}

static void ptx_select_unroll_loops(Ptx *p, const unsigned *idom, const unsigned *rpo, unsigned rpo_len,
                                    const PtxForLoop *for_loops, const PtxHoistCheck *hoisted, unsigned nhoist,
                                    unsigned *unroll_owner, unsigned *unroll_trip, bool *unroll_full)
{
    const KirBody *b = p->b;
    unsigned nb = b->blocks.len;
    for (unsigned i = 0; i < nb; i++) {
        unroll_owner[i] = UINT32_MAX;
        unroll_trip[i] = 0;
        unroll_full[i] = false;
    }
    if (p->site || !nb) return;
    bool *in_loop = calloc(nb, sizeof *in_loop);
    unsigned *q = malloc(nb * sizeof *q);
    unsigned kernel_budget = 2400;
    for (unsigned ri = 0; ri < rpo_len; ri++) {
        unsigned H = rpo[ri];
        const PtxForLoop *fl = &for_loops[H];
        if (!fl->matched || !fl->has_const_lo || !fl->has_const_last) continue;
        if (fl->const_last < fl->const_lo) continue;
        uint16_t hint = b->blocks.items[H].unroll_hint;
        if (hint == 1) continue; /* explicit @unroll(1) disables auto-unrolling */
        uint64_t trip = fl->const_last - fl->const_lo + 1;
        if (trip < 2) continue;
        if (hint == 0 && trip > 64) continue;
        unsigned L = fl->latch_bb, T = fl->tail_bb, E = fl->exit_bb;
        if (L == H || L >= nb || T >= nb || E >= nb) continue;
        if (!ptx_latch_is_pure_inc(b, L, fl->iv_local)) continue;
        memset(in_loop, 0, nb * sizeof *in_loop);
        in_loop[H] = true;
        in_loop[L] = true;
        unsigned qh = 0, qt = 0;
        q[qt++] = L;
        while (qh < qt) {
            unsigned v = q[qh++];
            for (unsigned pi = 0; pi < rpo_len; pi++) {
                unsigned u = rpo[pi];
                if (in_loop[u]) continue;
                const KirTerm *ut = &b->blocks.items[u].term;
                bool edge = (ut->kind == KT_GOTO && ut->target == v) ||
                            (ut->kind == KT_BRANCH && (ut->target == v || ut->other == v));
                if (edge) { in_loop[u] = true; q[qt++] = u; }
            }
        }
        if (!in_loop[T] || in_loop[E]) continue;
        bool ok = true;
        for (unsigned bi = 0; bi < nb && ok; bi++) {
            if (!in_loop[bi]) continue;
            if (unroll_owner[bi] != UINT32_MAX) { ok = false; break; }
            if (!ptx_dominates(idom, H, bi)) { ok = false; break; }
            if (bi != H && for_loops[bi].matched) { ok = false; break; }
            if (bi != L) {
                const KirBlock *bb = &b->blocks.items[bi];
                for (unsigned si = 0; si < bb->stmts.len; si++) {
                    const KirStmt *st = &bb->stmts.items[si];
                    /* Reject if any statement writes to iv inside the body (other than L). */
                    if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL &&
                        !st->place.nproj && st->place.base == fl->iv_local) {
                        ok = false; break;
                    }
                }
            }
        }
        if (!ok) continue;
        /* Verify single-entry (no outside predecessor into bi != H) and no inner backedges. */
        for (unsigned pi = 0; pi < rpo_len && ok; pi++) {
            unsigned u = rpo[pi];
            const KirTerm *ut = &b->blocks.items[u].term;
            unsigned tgts[2] = { UINT32_MAX, UINT32_MAX };
            unsigned nt = 0;
            if (ut->kind == KT_GOTO) tgts[nt++] = ut->target;
            else if (ut->kind == KT_BRANCH) { tgts[nt++] = ut->target; tgts[nt++] = ut->other; }
            for (unsigned ti = 0; ti < nt; ti++) {
                unsigned v = tgts[ti];
                if (v >= nb || !in_loop[v]) continue;
                if (!in_loop[u] && v != H) { ok = false; break; }
                if (in_loop[u] && v != H && ptx_dominates(idom, v, u)) { ok = false; break; }
            }
        }
        if (!ok) continue;
        for (unsigned hi = 0; hi < nhoist; hi++) {
            if (in_loop[hoisted[hi].header_bb] || in_loop[hoisted[hi].preheader_bb]) { ok = false; break; }
        }
        if (!ok) continue;

        PtxLoopCost lc = ptx_measure_loop_cost(b, in_loop, L, T, fl->iv_local);
        unsigned factor = 0;
        bool is_full = false;
        unsigned added_ops = 0;

        if (hint == 0xFFFFu) {
            /* Explicit @unroll: full unroll up to trip <= 64 and generous safety cap. */
            if (trip <= 64 && lc.full_cost * (unsigned)trip <= 2048u) {
                factor = (unsigned)trip;
                is_full = true;
                added_ops = lc.full_cost * (factor - 1);
            }
        } else if (hint >= 2 && hint <= 64) {
            /* Explicit @unroll(N): full if trip <= N, else partial by largest divisor d <= N. */
            if (trip <= hint) {
                if (lc.full_cost * (unsigned)trip <= 2048u) {
                    factor = (unsigned)trip;
                    is_full = true;
                    added_ops = lc.full_cost * (factor - 1);
                }
            } else {
                unsigned d = hint;
                while (d >= 2 && (trip % d) != 0) d--;
                if (d >= 2 && lc.part_cost * d <= 2048u) {
                    factor = d;
                    is_full = false;
                    added_ops = lc.part_cost * (factor - 1);
                }
            }
        } else {
            /* Automatic weighted-op cost model + per-kernel I-cache budget. */
            if (trip <= 16 && (trip <= 8 || (H == T && lc.full_cost <= 24u))) {
                unsigned cap = 360u;
                if (lc.has_iv_branch) cap += 120u;
                if (lc.has_mma) cap = cap < 480u ? 480u : cap;
                unsigned total = lc.full_cost * (unsigned)trip;
                unsigned add = lc.full_cost * ((unsigned)trip - 1);
                if (total <= cap && add <= kernel_budget) {
                    factor = (unsigned)trip;
                    is_full = true;
                    added_ops = add;
                }
            }
            if (factor == 0 && trip >= 8 && (trip % 4) == 0 &&
                lc.has_mem_op && !lc.has_mma && !lc.has_barrier && !lc.has_call &&
                lc.part_cost <= 16u) {
                unsigned add = lc.part_cost * 3u;
                if (add <= kernel_budget) {
                    factor = 4u;
                    is_full = false;
                    added_ops = add;
                }
            }
        }
        if (factor < 2) continue;
        if (hint == 0) {
            kernel_budget = (added_ops < kernel_budget) ? (kernel_budget - added_ops) : 0;
        }
        unroll_trip[H] = factor;
        unroll_full[H] = is_full;
        for (unsigned bi = 0; bi < nb; bi++) {
            if (in_loop[bi]) unroll_owner[bi] = H;
        }
    }
    free(in_loop);
    free(q);
}

static unsigned ptx_find_hoisted_checks(Ptx *p, const unsigned *idom, const unsigned *rpo, unsigned rpo_len,
                                        const unsigned *pred_cnt, const unsigned *sole_pred,
                                        const unsigned *def_bb, const KirStmt **def_st,
                                        const PtxForLoop *for_loops,
                                        PtxHoistCheck *out, unsigned max_out)
{
    const KirBody *b = p->b;
    unsigned nb = b->blocks.len, nl = b->locals.len;
    unsigned nout = 0;
    bool *in_loop = calloc(nb ? nb : 1, sizeof *in_loop);
    unsigned *q = malloc((nb ? nb : 1) * sizeof *q);
    /* Pre-compute upper bounds from constant inner `for` loops so affine decomposition sees `sub <= 7`. */
    uint64_t *for_max = malloc((nl ? nl : 1) * sizeof *for_max);
    for (unsigned li = 0; li < nl; li++) for_max[li] = p->max_u64[li];
    for (unsigned bi = 0; bi < nb; bi++) {
        if (for_loops[bi].matched && for_loops[bi].has_const_last && for_loops[bi].iv_local < nl) {
            for_max[for_loops[bi].iv_local] = for_loops[bi].const_last;
        }
    }
    for (int pass = 0; pass < 4; pass++) {
        uint64_t *saved_cur = p->cur_max;
        p->cur_max = for_max;
        for (unsigned bi = 0; bi < nb; bi++) {
            const KirBlock *bb0 = &b->blocks.items[bi];
            for (unsigned si = 0; si < bb0->stmts.len; si++) {
                const KirStmt *st = &bb0->stmts.items[si];
                if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && !st->place.nproj &&
                    st->place.base < nl && p->ssa_writes[st->place.base] == 1) {
                    uint64_t rmin = 0, rmax = UINT64_MAX;
                    ptx_eval_stmt_range(p, st, &rmin, &rmax);
                    if (rmax < for_max[st->place.base]) for_max[st->place.base] = rmax;
                }
            }
        }
        p->cur_max = saved_cur;
    }
    for (unsigned ri = 0; ri < rpo_len && nout < max_out; ri++) {
        unsigned H = rpo[ri];
        bool is_for = for_loops[H].matched && !for_loops[H].has_const_last && for_loops[H].has_const_lo && for_loops[H].const_lo == 0;
        unsigned P = UINT32_MAX, iv = 0, body = UINT32_MAX;
        KirOperand lim = {0};
        if (is_for) {
            P = for_loops[H].preheader_bb;
            iv = for_loops[H].iv_local;
            lim = for_loops[H].last_op;
            body = H;
            if (!ptx_is_loop_inv(p, idom, def_bb, def_st, H, lim, 4)) continue;
        } else {
            unsigned n_nonback = 0, n_back = 0;
            for (unsigned pi = 0; pi < rpo_len; pi++) {
                unsigned u = rpo[pi];
                const KirTerm *t = &b->blocks.items[u].term;
                bool is_pred = (t->kind == KT_GOTO && t->target == H) ||
                               (t->kind == KT_BRANCH && (t->target == H || t->other == H));
                if (!is_pred) continue;
                if (ptx_dominates(idom, H, u)) n_back++;
                else { n_nonback++; P = u; }
            }
            if (n_back == 0 || n_nonback != 1 || P == UINT32_MAX) continue;
            if (b->blocks.items[P].term.kind != KT_GOTO || b->blocks.items[P].term.target != H) continue;
            if (!ptx_strictly_dom(idom, P, H)) continue;
            if (!ptx_extract_lt_limit(p, idom, def_bb, def_st, H, &iv, &lim)) continue;
            body = b->blocks.items[H].term.target;
            if (body >= nb || pred_cnt[body] != 1 || sole_pred[body] != H) continue;
        }
        /* Collect natural loop blocks via reverse BFS from backedges stopping at H. */
        memset(in_loop, 0, nb * sizeof *in_loop);
        in_loop[H] = true;
        unsigned qh = 0, qt = 0;
        for (unsigned pi = 0; pi < rpo_len; pi++) {
            unsigned u = rpo[pi];
            const KirTerm *t = &b->blocks.items[u].term;
            bool is_pred = (t->kind == KT_GOTO && t->target == H) ||
                           (t->kind == KT_BRANCH && (t->target == H || t->other == H));
            if (is_pred && ptx_dominates(idom, H, u) && !in_loop[u]) {
                in_loop[u] = true;
                q[qt++] = u;
            }
        }
        while (qh < qt) {
            unsigned cur = q[qh++];
            for (unsigned pi = 0; pi < rpo_len; pi++) {
                unsigned u = rpo[pi];
                if (in_loop[u]) continue;
                const KirTerm *t = &b->blocks.items[u].term;
                bool is_pred = (t->kind == KT_GOTO && t->target == cur) ||
                               (t->kind == KT_BRANCH && (t->target == cur || t->other == cur));
                if (is_pred) { in_loop[u] = true; q[qt++] = u; }
            }
        }
        if (!ptx_loop_is_pure_read(p, in_loop)) continue;
        if (!is_for && !ptx_iv_step_is_one(p, def_st, in_loop, iv)) continue;
        /* Scan every mandatory block `U` in the loop (removing `U` disconnects `body` from `H` or exit). */
        bool *reach = malloc((nb ? nb : 1) * sizeof *reach);
        for (unsigned ui = 0; ui < rpo_len && nout < max_out; ui++) {
            unsigned U = rpo[ui];
            if (!in_loop[U] || (!is_for && U == H)) continue;
            bool mandatory = (U == body);
            if (!mandatory) {
                memset(reach, 0, nb * sizeof *reach);
                unsigned rh = 0, rt = 0;
                reach[body] = true; q[rt++] = body;
                bool escapes = false;
                while (rh < rt) {
                    unsigned cur = q[rh++];
                    const KirTerm *t = &b->blocks.items[cur].term;
                    unsigned succs[2]; unsigned ns = 0;
                    if (t->kind == KT_GOTO) succs[ns++] = t->target;
                    else if (t->kind == KT_BRANCH) { succs[ns++] = t->target; succs[ns++] = t->other; }
                    for (unsigned k = 0; k < ns; k++) {
                        unsigned v = succs[k];
                        if (v >= nb) continue;
                        if (is_for && !in_loop[v]) { escapes = true; continue; }
                        if (in_loop[v] && v != U && !reach[v]) {
                            reach[v] = true;
                            if (v != H) q[rt++] = v;
                        }
                    }
                }
                mandatory = is_for ? !escapes : !reach[H];
            }
            if (!mandatory) continue;
            const KirBlock *bb = &b->blocks.items[U];
            for (unsigned si = 0; si < bb->stmts.len && nout < max_out; si++) {
                const KirStmt *st = &bb->stmts.items[si];
                KirOperand idx_op = {0};
                unsigned sl_root = UINT32_MAX;
                if (st->kind == KS_CHECK_BOUNDS) {
                    const KirOperand *ops = &b->operands.items[st->first_op];
                    if (ops[0].type != TY_USIZE || ops[1].type != TY_USIZE) continue;
                    if ((ops[1].kind != KO_COPY && ops[1].kind != KO_MOVE) ||
                        ops[1].place.base_kind != KB_LOCAL || ops[1].place.nproj) continue;
                    unsigned bl = ops[1].place.base;
                    if (!p->len_of || !p->len_of[bl]) continue;
                    sl_root = p->len_of[bl] - 1u;
                    idx_op = ops[0];
                } else if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL) {
                    const KirOperand *ops = &b->operands.items[st->rv.first_op];
                    if (ops[0].kind != KO_FN) continue;
                    const Decl *d = decl_get(p->c, ops[0].decl);
                    if (!(d->attrs & DA_INLINE)) continue;
                    const KirBody *h = instance_body(p->program, ops[0].inst);
                    if (!h || !h->blocks.len) continue;
                    const KirBlock *hb0 = &h->blocks.items[0];
                    for (unsigned ci = 0; ci < hb0->stmts.len && sl_root == UINT32_MAX; ci++) {
                        const KirStmt *cs = &hb0->stmts.items[ci];
                        if (cs->kind != KS_CHECK_BOUNDS) continue;
                        const KirOperand *cops = &h->operands.items[cs->first_op];
                        if ((cops[0].kind != KO_COPY && cops[0].kind != KO_MOVE) || cops[0].place.base_kind != KB_LOCAL ||
                            (cops[1].kind != KO_COPY && cops[1].kind != KO_MOVE) || cops[1].place.base_kind != KB_LOCAL)
                            continue;
                        unsigned pi_i = cops[0].place.base, pi_b = cops[1].place.base;
                        unsigned pi_sl = 0;
                        for (int cj = (int)ci - 1; cj >= 0; cj--) {
                            const KirStmt *s2 = &hb0->stmts.items[cj];
                            if (s2->kind != KS_ASSIGN || s2->place.base_kind != KB_LOCAL || s2->place.nproj) continue;
                            if (s2->place.base == pi_i && s2->rv.kind == KR_USE && s2->rv.nops == 1) {
                                KirOperand src = h->operands.items[s2->rv.first_op];
                                if ((src.kind == KO_COPY || src.kind == KO_MOVE) && src.place.base_kind == KB_LOCAL)
                                    pi_i = src.place.base;
                            }
                            if (s2->place.base == pi_b && s2->rv.kind == KR_LEN && s2->rv.nops == 1) {
                                KirOperand src = h->operands.items[s2->rv.first_op];
                                if ((src.kind == KO_COPY || src.kind == KO_MOVE) && src.place.base_kind == KB_LOCAL)
                                    pi_sl = src.place.base;
                            }
                        }
                        if (pi_i >= 1 && pi_i <= h->nparams && pi_i < st->rv.nops &&
                            pi_sl >= 1 && pi_sl <= h->nparams && pi_sl < st->rv.nops) {
                            KirOperand os = ops[pi_sl];
                            if ((os.kind == KO_COPY || os.kind == KO_MOVE) && os.place.base_kind == KB_LOCAL &&
                                !os.place.nproj && p->ssa_writes[os.place.base] == 1) {
                                sl_root = p->copy_of[os.place.base];
                                idx_op = ops[pi_i];
                            }
                        }
                    }
                }
                if (sl_root == UINT32_MAX || sl_root >= nl) continue;
                if (def_bb[sl_root] == UINT32_MAX || !ptx_strictly_dom(idom, def_bb[sl_root], H)) continue;
                if ((idx_op.kind != KO_COPY && idx_op.kind != KO_MOVE) ||
                    idx_op.place.base_kind != KB_LOCAL || idx_op.place.nproj ||
                    p->ssa_writes[idx_op.place.base] != 1) continue;
                unsigned idx_root = p->copy_of[idx_op.place.base];
                bool dup = false;
                for (unsigned k = 0; k < nout; k++) {
                    if (out[k].check_bb == U && out[k].idx_root == idx_root && out[k].slice_root == sl_root) {
                        dup = true; break;
                    }
                }
                if (dup) continue;
                PtxHoistCheck hc = {0};
                if (ptx_decompose_affine(p, idom, def_bb, def_st, H, iv, is_for ? for_max : NULL, idx_op, &hc, 8) &&
                    (hc.slack == 0 || is_for)) {
                    hc.preheader_bb = P;
                    hc.check_bb = U;
                    hc.header_bb = H;
                    hc.iv_local = iv;
                    hc.is_for_last = is_for;
                    hc.slice_root = sl_root;
                    hc.idx_root = idx_root;
                    hc.limit_op = lim;
                    out[nout++] = hc;
                }
            }
        }
        free(reach);
    }
    free(for_max); free(in_loop); free(q);
    return nout;
}

static bool ptx_is_mult(Ptx *p, KirOperand op, unsigned mult, int depth)
{
    if (op.kind == KO_CONST) {
        ConstValue cv = p->b->consts.items[op.konst];
        return cv.kind == CV_INT && (cv.mag % mult) == 0;
    }
    if (depth <= 0 || (op.kind != KO_COPY && op.kind != KO_MOVE) ||
        op.place.base_kind != KB_LOCAL || op.place.nproj)
        return false;
    unsigned id = op.place.base;
    const KirStmt *def = NULL;
    for (unsigned bi = 0; bi < p->b->blocks.len; bi++) {
        const KirBlock *bb = &p->b->blocks.items[bi];
        for (unsigned si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL &&
                !st->place.nproj && st->place.base == id) {
                if (def) return false;
                def = st;
            }
        }
    }
    if (!def) return false;
    const KirRvalue *rv = &def->rv;
    const KirOperand *ops = rv->nops ? &p->b->operands.items[rv->first_op] : NULL;
    if (rv->kind == KR_USE && rv->nops >= 1)
        return ptx_is_mult(p, ops[0], mult, depth - 1);
    if (rv->kind == KR_BINARY && rv->nops >= 2) {
        if (rv->op == BOP_MUL || rv->op == BOP_MUL_WRAP)
            return ptx_is_mult(p, ops[0], mult, depth - 1) || ptx_is_mult(p, ops[1], mult, depth - 1);
        if (rv->op == BOP_ADD || rv->op == BOP_ADD_WRAP || rv->op == BOP_SUB || rv->op == BOP_SUB_WRAP)
            return ptx_is_mult(p, ops[0], mult, depth - 1) && ptx_is_mult(p, ops[1], mult, depth - 1);
        if (rv->op == BOP_SHL && ops[1].kind == KO_CONST) {
            ConstValue cv = p->b->consts.items[ops[1].konst];
            if (cv.kind == CV_INT && !cv.neg && cv.mag < 31 && ((1u << (unsigned)cv.mag) % mult) == 0)
                return true;
        }
    }
    return false;
}

static unsigned ptx_tile_reg_kind(Ptx *p, unsigned id)
{
    return (p->tile_reg && id < p->b->locals.len) ? p->tile_reg[id] : PTX_TREG_NONE;
}

static unsigned ptx_tile_nregs(Ptx *p, unsigned id)
{
    unsigned rk = ptx_tile_reg_kind(p, id);
    TypeId t = p->b->locals.items[id].type;
    TypeId e = type_elem(p->c, t);
    unsigned m = type_tile_rows(p->c, t), n = type_tile_cols(p->c, t);
    if (rk == PTX_TREG_ACC) return n == 8 ? 4u : 8u;
    if (rk == PTX_TREG_A) return e == TY_I8 ? (n == 16 ? 2u : 4u) : 4u;
    if (rk == PTX_TREG_B) return e == TY_I8 ? ((m == 32 ? 2u : 1u) * (n == 16 ? 2u : 1u)) : (n == 16 ? 4u : 2u);
    return 0;
}

static const char *place_space(Ptx *p, unsigned base)
{
    if (p->b->locals.items[base].is_workgroup || (p->shared_slice && p->shared_slice[base])) return "shared";
    if (local_array(p, base)) return "local";
    return "global";
}

static const char *addr_reg(Ptx *p, unsigned base)
{
    return strcmp(place_space(p, base), "shared") == 0 ? "saddr" : "addr";
}

static bool indexed(Ptx *p, KirPlace place)
{
    if (place.base_kind != KB_LOCAL || !place.nproj || place.base >= p->b->locals.len)
        return false;
    bool is_wg = p->b->locals.items[place.base].is_workgroup;
    bool is_loc = local_array(p, place.base);
    bool is_sh = strcmp(place_space(p, place.base), "shared") == 0;
    if (!slice_local(p, place.base) && !is_wg && !is_loc)
        return false;
    TypeId type = p->b->locals.items[place.base].type;
    for (unsigned i = 0; i < place.nproj; i++) {
        const Type *container = type_get(p->c, type);
        KirProj index = p->b->projs.items[place.first_proj + i];
        if (container->kind == TY_STRUCT && index.kind == KP_FIELD) {
            uint64_t offset;
            if (!type_struct_field_offset(p->c, type, index.a, &offset, &type)) return false;
            if (is_sh) {
                if (i == 0 && is_wg)
                    fprintf(p->f, "  mov.u32 saddr, wg%u_%u;\n", p->site, place.base);
                if (offset) fprintf(p->f, "  add.u32 saddr, saddr, %" PRIu64 ";\n", offset);
            } else {
                if (i == 0 && is_wg)
                    fprintf(p->f, "  mov.u64 addr, wg%u_%u;\n", p->site, place.base);
                if (offset) fprintf(p->f, "  add.u64 addr, addr, %" PRIu64 ";\n", offset);
            }
            continue;
        }
        if (((i || is_wg || is_loc) ? container->kind != TY_ARRAY : container->kind != TY_SLICE) ||
            index.kind != KP_INDEX || p->b->locals.items[index.a].type != TY_USIZE)
            return false;
        type = container->a;
        uint64_t stride;
        if (!element_layout(p->c, type, &stride))
            return false;
        if (is_sh) {
            if (i == 0) {
                if (is_wg) {
                    fprintf(p->f, "  { .reg .u32 si; cvt.u32.u64 si, d%u; mov.u32 saddr, wg%u_%u; mad.lo.u32 saddr, si, %" PRIu64 ", saddr; }\n",
                            index.a, p->site, place.base, stride);
                } else {
                    fprintf(p->f, "  { .reg .u32 si; cvt.u32.u64 si, d%u; cvt.u32.u64 saddr, d%u; mad.lo.u32 saddr, si, %" PRIu64 ", saddr; }\n",
                            index.a, place.base, stride);
                }
            } else {
                fprintf(p->f, "  { .reg .u32 si; cvt.u32.u64 si, d%u; mad.lo.u32 saddr, si, %" PRIu64 ", saddr; }\n",
                        index.a, stride);
            }
        } else if (i == 0) {
            if (is_loc) {
                fprintf(p->f, "  mul.lo.u64 addr, d%u, %" PRIu64 ";\n"
                              "  { .reg .u64 lb; mov.u64 lb, loc%u_%u; add.u64 addr, addr, lb; }\n",
                        index.a, stride, p->site, place.base);
            } else {
                fprintf(p->f, "  mul.lo.u64 addr, d%u, %" PRIu64 ";\n  add.u64 addr, addr, d%u;\n",
                        index.a, stride, place.base);
            }
        } else {
            fprintf(p->f, "  mad.lo.u64 addr, d%u, %" PRIu64 ", addr;\n", index.a, stride);
        }
    }
    if (type != place.type)
        return false;
    return true;
}

/* Materialize the operand in one of the reusable scratch registers. */
static bool operand(Ptx *p, KirOperand op, unsigned reg)
{
    if (half_pair(p->c, op.type)) {
        if ((op.kind != KO_COPY && op.kind != KO_MOVE) || op.place.base_kind != KB_LOCAL) return false;
        if (!op.place.nproj) {
            if (p->b->locals.items[op.place.base].is_workgroup)
                fprintf(p->f, "  ld.shared.b32 r%u, [wg%u_%u];\n", reg, p->site, op.place.base);
            else
                fprintf(p->f, "  mov.b32 r%u, r%u;\n", reg, op.place.base);
        } else if (indexed(p, op.place))
            fprintf(p->f, "  ld.%s.b32 r%u, [%s];\n",
                    place_space(p, op.place.base), reg, addr_reg(p, op.place.base));
        else
            return false;
        return true;
    }
    if (!scalar(op.type))
        return false;
    unsigned w = width(op.type);
    char r = bank(op.type);
    if (op.kind == KO_CONST) {
        ConstValue cv = p->b->consts.items[op.konst];
        uint64_t bits;
        if (op.type == TY_F16 && cv.kind == CV_FLOAT) {
            float v = (float)cv.f;
            uint32_t f;
            memcpy(&f, &v, sizeof f);
            uint32_t sign = (f >> 16) & 0x8000u;
            int exp = (int)((f >> 23) & 0xffu) - 127 + 15;
            uint32_t frac = (f >> 13) & 0x3ffu;
            uint32_t h = exp <= 0 ? sign : (exp >= 31 ? (sign | 0x7c00u) : (sign | ((uint32_t)exp << 10) | frac));
            fprintf(p->f, "  mov.b32 r%u, 0x%x;\n", reg, h);
            return true;
        }
        if (op.type == TY_F16 || op.type == TY_BF16) return false;
        if (cv.kind == CV_FLOAT && op.type == TY_F32) {
            float v = (float)cv.f;
            uint32_t word;
            memcpy(&word, &v, sizeof word);
            bits = word;
        } else if (cv.kind == CV_FLOAT && op.type == TY_F64) {
            double v = cv.f;
            memcpy(&bits, &v, sizeof bits);
        } else if (cv.kind == CV_BOOL || cv.kind == CV_INT) {
            bits = (uint64_t)cv.mag;
            if (cv.neg)
                bits = 0 - bits;
        } else
            return false;
        fprintf(p->f, "  mov.b%u %c%u, 0x%" PRIx64 ";\n", w, r, reg,
                w == 32 ? (uint64_t)(uint32_t)bits : bits);
        return true;
    }
    KirPlace q = op.place;
    if ((op.kind != KO_COPY && op.kind != KO_MOVE) || q.base_kind != KB_LOCAL)
        return false;
    if (!q.nproj) {
        if (p->b->locals.items[q.base].is_workgroup)
            fprintf(p->f, "  ld.shared.%s %c%u, [wg%u_%u];\n", memory_type(op.type), r, reg, p->site, q.base);
        else
            fprintf(p->f, "  mov.b%u %c%u, %c%u;\n", w, r, reg, r, q.base);
    } else if (q.nproj == 1 && fragment_type(p->c, p->b->locals.items[q.base].type) &&
             p->b->projs.items[q.first_proj].kind == KP_LANE && p->b->projs.items[q.first_proj].a < 4)
        fprintf(p->f, "  mov.b32 r%u, v%u_%u;\n", reg, q.base, p->b->projs.items[q.first_proj].a);
    else if (q.nproj == 1 && half_pair(p->c, p->b->locals.items[q.base].type) &&
             p->b->projs.items[q.first_proj].kind == KP_LANE && p->b->projs.items[q.first_proj].a < 2) {
        if (p->b->projs.items[q.first_proj].a == 0)
            fprintf(p->f, "  and.b32 r%u, r%u, 0xffff;\n", reg, q.base);
        else
            fprintf(p->f, "  shr.u32 r%u, r%u, 16;\n", reg, q.base);
    } else if (!p->helper && !p->site && q.base == p->b->nparams && q.nproj == 1 &&
             p->b->projs.items[q.first_proj].kind == KP_TUPLE) {
        unsigned axis = p->b->projs.items[q.first_proj].a;
        fprintf(p->f, "  cvt.%s.u32 %c%u, coord%u;\n", scalar(op.type), r, reg, axis);
    } else if (indexed(p, q))
        fprintf(p->f, "  ld.%s.%s %c%u, [%s];\n",
                place_space(p, q.base), memory_type(op.type), r, reg, addr_reg(p, q.base));
    else
        return false;
    return true;
}

static bool binary(Ptx *p, KirRvalue rv, TypeId t, unsigned a, unsigned b)
{
    const char *ty = scalar(t), *op;
    bool fp = ty[0] == 'f';
    bool cmp = false, bits = false;
    switch ((BinaryOp)rv.op) {
    case BOP_ADD:
    case BOP_ADD_WRAP:
        op = fp ? "add.rn" : "add";
        break;
    case BOP_SUB:
    case BOP_SUB_WRAP:
        op = fp ? "sub.rn" : "sub";
        break;
    case BOP_MUL:
    case BOP_MUL_WRAP:
        op = fp ? "mul.rn" : "mul.lo";
        break;
    case BOP_DIV:
        if (!fp) {
            char r = bank(t);
            fprintf(p->f, "  setp.eq.%s pred, %c%u, 0;\n  @pred bra bounds_error;\n", ty, r, b);
            if (ty[0] == 's') {
                const char *min_lit = width(t) == 32 ? "-2147483648" : "-9223372036854775808";
                fprintf(p->f, "  setp.eq.%s pred, %c%u, %s;\n  setp.eq.and.%s pred, %c%u, -1, pred;\n  @pred bra bounds_error;\n",
                        ty, r, a, min_lit, ty, r, b);
            }
            fprintf(p->f, "  div.%s %c%u, %c%u, %c%u;\n", ty, r, a, r, a, r, b);
            return true;
        }
        op = "div.rn";
        break;
    case BOP_REM:
        if (fp)
            return false;
        {
            char r = bank(t);
            fprintf(p->f, "  setp.eq.%s pred, %c%u, 0;\n  @pred bra bounds_error;\n", ty, r, b);
            if (ty[0] == 's') {
                const char *min_lit = width(t) == 32 ? "-2147483648" : "-9223372036854775808";
                fprintf(p->f, "  setp.eq.%s pred, %c%u, %s;\n  setp.eq.and.%s pred, %c%u, -1, pred;\n  @pred bra bounds_error;\n",
                        ty, r, a, min_lit, ty, r, b);
            }
            fprintf(p->f, "  rem.%s %c%u, %c%u, %c%u;\n", ty, r, a, r, a, r, b);
            return true;
        }
    case BOP_BIT_AND:
    case BOP_AND:
        op = "and";
        bits = true;
        break;
    case BOP_BIT_OR:
    case BOP_OR:
        op = "or";
        bits = true;
        break;
    case BOP_BIT_XOR:
        op = "xor";
        bits = true;
        break;
    case BOP_EQ:
        op = "eq";
        cmp = true;
        break;
    case BOP_NE:
        op = fp ? "neu" : "ne";
        cmp = true;
        break;
    case BOP_LT:
        op = "lt";
        cmp = true;
        break;
    case BOP_LE:
        op = "le";
        cmp = true;
        break;
    case BOP_GT:
        op = "gt";
        cmp = true;
        break;
    case BOP_GE:
        op = "ge";
        cmp = true;
        break;
    default:
        return false;
    }
    if (rv.flags & KRF_TOTAL)
        return false;
    char r = bank(t);
    if (cmp) {
        fprintf(p->f, "  setp.%s.%s pred, %c%u, %c%u;\n  selp.u32 r%u, 1, 0, pred;\n", op, ty, r, a, r, b, a);
    } else {
        if (bits)
            ty = width(t) == 32 ? "b32" : "b64";
        fprintf(p->f, "  %s.%s %c%u, %c%u, %c%u;\n", op, ty, r, a, r, a, r, b);
    }
    return true;
}

static bool std_math_fn(Compiler *c, KirOperand callee, const char *name)
{
    if (callee.kind != KO_FN || !callee.decl)
        return false;
    const Decl *decl = decl_get(c, callee.decl);
    const Module *mod = c->prog->modules.items[decl->module];
    return mod->path && !strcmp(sym_text(&c->names, mod->path), "std/math") &&
           !strcmp(sym_text(&c->names, decl->name), name);
}

static bool std_target_fn(Compiler *c, KirOperand callee, const char *name)
{
    if (callee.kind != KO_FN || !callee.decl)
        return false;
    const Decl *decl = decl_get(c, callee.decl);
    const Module *mod = c->prog->modules.items[decl->module];
    return mod->path && !strcmp(sym_text(&c->names, mod->path), "std/target") &&
           !strcmp(sym_text(&c->names, decl->name), name);
}

static bool ptx_eval_const_op(const KirBody *b, const uint8_t *known, const uint64_t *val, unsigned nl, KirOperand op, uint64_t *out)
{
    if (op.kind == KO_CONST) {
        ConstValue cv = b->consts.items[op.konst];
        if (cv.kind == CV_BOOL) { *out = cv.mag ? 1u : 0u; return true; }
        if (cv.kind == CV_INT && !cv.neg) { *out = (uint64_t)cv.mag; return true; }
        return false;
    }
    if ((op.kind == KO_COPY || op.kind == KO_MOVE) && op.place.base_kind == KB_LOCAL &&
        !op.place.nproj && op.place.base < nl && known[op.place.base]) {
        *out = val[op.place.base];
        return true;
    }
    return false;
}

/* Computes blocks reachable from block 0 after folding compile-time branches on
 * `std/target.ptx_sm()` and `std/target.metal_version()`.
 * `const_cond[bb]` (if non-NULL): 0 = dynamic, 1 = always true (`target`), 2 = always false (`other`). */
static void ptx_compute_reachable(Compiler *c, const KirBody *b, unsigned target_sm,
                                  uint8_t *reach, uint8_t *const_cond)
{
    unsigned nb = b->blocks.len;
    unsigned nl = b->locals.len;
    if (!nb) return;
    uint32_t *writes = calloc(nl ? nl : 1, sizeof *writes);
    for (unsigned bi = 0; bi < nb; bi++) {
        const KirBlock *bb = &b->blocks.items[bi];
        for (unsigned j = 0; j < bb->stmts.len; j++) {
            const KirStmt *s = &bb->stmts.items[j];
            if (s->kind == KS_ASSIGN && s->place.base_kind == KB_LOCAL && !s->place.nproj && s->place.base < nl)
                writes[s->place.base]++;
        }
    }
    uint8_t *known = calloc(nl ? nl : 1, sizeof *known);
    uint64_t *val = calloc(nl ? nl : 1, sizeof *val);
    unsigned *queue = malloc((size_t)nb * sizeof *queue);
    unsigned qh = 0, qt = 0;
    reach[0] = 1;
    queue[qt++] = 0;
    while (qh < qt) {
        unsigned bi = queue[qh++];
        const KirBlock *bb = &b->blocks.items[bi];
        for (unsigned j = 0; j < bb->stmts.len; j++) {
            const KirStmt *s = &bb->stmts.items[j];
            if (s->kind != KS_ASSIGN || s->place.base_kind != KB_LOCAL || s->place.nproj || s->place.base >= nl)
                continue;
            unsigned dst = s->place.base;
            if (writes[dst] != 1) continue;
            const KirOperand *ops = &b->operands.items[s->rv.first_op];
            uint64_t a = 0, bv = 0;
            if (s->rv.kind == KR_CALL && s->rv.nops == 1) {
                if (std_target_fn(c, ops[0], "ptx_sm")) {
                    known[dst] = 1; val[dst] = target_sm;
                } else if (std_target_fn(c, ops[0], "metal_version")) {
                    known[dst] = 1; val[dst] = 0;
                }
            } else if (s->rv.kind == KR_USE && s->rv.nops == 1) {
                if (ptx_eval_const_op(b, known, val, nl, ops[0], &a)) { known[dst] = 1; val[dst] = a; }
            } else if (s->rv.kind == KR_CAST && s->rv.nops == 1) {
                if (ptx_eval_const_op(b, known, val, nl, ops[0], &a)) { known[dst] = 1; val[dst] = a; }
            } else if (s->rv.kind == KR_UNARY && s->rv.nops == 1 && s->rv.op == UOP_NOT) {
                if (ptx_eval_const_op(b, known, val, nl, ops[0], &a)) { known[dst] = 1; val[dst] = a ? 0u : 1u; }
            } else if (s->rv.kind == KR_BINARY && s->rv.nops == 2 &&
                       ptx_eval_const_op(b, known, val, nl, ops[0], &a) &&
                       ptx_eval_const_op(b, known, val, nl, ops[1], &bv)) {
                bool ok_op = true;
                uint64_t r = 0;
                switch (s->rv.op) {
                case BOP_EQ: r = (a == bv) ? 1u : 0u; break;
                case BOP_NE: r = (a != bv) ? 1u : 0u; break;
                case BOP_LT: r = (a < bv) ? 1u : 0u; break;
                case BOP_LE: r = (a <= bv) ? 1u : 0u; break;
                case BOP_GT: r = (a > bv) ? 1u : 0u; break;
                case BOP_GE: r = (a >= bv) ? 1u : 0u; break;
                case BOP_BIT_AND: r = (a & bv); break;
                case BOP_BIT_OR: r = (a | bv); break;
                default: ok_op = false; break;
                }
                if (ok_op) { known[dst] = 1; val[dst] = r; }
            }
        }
        const KirTerm *t = &bb->term;
        if (t->kind == KT_GOTO && t->target < nb) {
            if (!reach[t->target]) { reach[t->target] = 1; queue[qt++] = t->target; }
        } else if (t->kind == KT_BRANCH) {
            uint64_t cv = 0;
            if (ptx_eval_const_op(b, known, val, nl, b->operands.items[t->first_op], &cv)) {
                if (const_cond) const_cond[bi] = cv ? 1u : 2u;
                unsigned next = cv ? t->target : t->other;
                if (next < nb && !reach[next]) { reach[next] = 1; queue[qt++] = next; }
            } else {
                if (t->target < nb && !reach[t->target]) { reach[t->target] = 1; queue[qt++] = t->target; }
                if (t->other < nb && !reach[t->other]) { reach[t->other] = 1; queue[qt++] = t->other; }
            }
        }
    }
    free(queue);
    free(val);
    free(known);
    free(writes);
}

static const char *math_instruction(Compiler *c, const KirRvalue *rv, const KirOperand *ops)
{
    if (rv->type != TY_F32 || ops[0].kind != KO_FN || !ops[0].decl)
        return NULL;
    const Decl *decl = decl_get(c, ops[0].decl);
    const Module *mod = c->prog->modules.items[decl->module];
    if (!mod->path || strcmp(sym_text(&c->names, mod->path), "std/math"))
        return NULL;
    const char *name = sym_text(&c->names, decl->name);
    if (rv->nops == 2 && ops[1].type == TY_F32) {
        if (!strcmp(name, "sqrt"))  return "sqrt.rn.f32";
        if (!strcmp(name, "rsqrt")) return "rsqrt.approx.f32";
        if (!strcmp(name, "sin"))   return "sin.approx.f32";
        if (!strcmp(name, "cos"))   return "cos.approx.f32";
        if (!strcmp(name, "abs"))   return "abs.f32";
        if (!strcmp(name, "floor")) return "cvt.rmi.f32.f32";
        if (!strcmp(name, "ceil"))  return "cvt.rpi.f32.f32";
        if (!strcmp(name, "trunc")) return "cvt.rzi.f32.f32";
        if (!strcmp(name, "round")) return "cvt.rni.f32.f32";
        if (!strcmp(name, "log2"))  return "lg2.approx.f32";
        if (!strcmp(name, "log"))   return "log";
        if (!strcmp(name, "exp"))   return "exp";
        if (!strcmp(name, "exp2"))  return "ex2.approx.f32";
    } else if (rv->nops == 3 && ops[1].type == TY_F32 && ops[2].type == TY_F32) {
        if (!strcmp(name, "min"))      return "min.f32";
        if (!strcmp(name, "max"))      return "max.f32";
        if (!strcmp(name, "copysign")) return "copysign";
        if (!strcmp(name, "pow"))      return "pow";
    } else if (rv->nops == 4 && ops[1].type == TY_F32 && ops[2].type == TY_F32 && ops[3].type == TY_F32) {
        if (!strcmp(name, "fma")) return "fma.rn.f32";
    }
    return NULL;
}

static bool blocks(Ptx *p);

static const KirBody *instance_body(const KirProgram *program, InstId instance)
{
    for (unsigned i = 0; i < program->bodies.len; i++)
        if (program->bodies.items[i]->inst == instance)
            return program->bodies.items[i];
    return NULL;
}

static bool slice_operand(Ptx *p, KirOperand op)
{
    return (op.kind == KO_COPY || op.kind == KO_MOVE) && op.place.base_kind == KB_LOCAL &&
           !op.place.nproj && slice_local(p, op.place.base);
}

static bool fragment_lane(Ptx *p, KirOperand op, unsigned lane, unsigned reg);

/* Stage arguments before introducing the callee's register scope. Inline
 * returns branch back to this site, including returns nested in loops. */
static bool inline_call(Ptx *p, const KirBody *h, const KirRvalue *rv, const KirOperand *ops, unsigned dst)
{
    unsigned scratch = p->b->locals.len;
    if (!h || h->closure || rv->nops != h->nparams + 1)
        return false;
    unsigned site = ++*p->next_site;
    FILE *f = p->f;
    fputs("  {\n", f);
    for (unsigned i = 1; i < rv->nops; i++) {
        const KirLocal *param = &h->locals.items[i];
        if (param->by_pointer || param->by_ref)
            return false;
        if (type_get(p->c, param->type)->kind == TY_SLICE) {
            if (!slice_operand(p, ops[i]))
                return false;
            fprintf(f, "  .reg .b64 in%u_%u, size%u_%u;\n  mov.b64 in%u_%u, d%u;\n"
                       "  mov.b64 size%u_%u, len%u;\n", site, i, site, i, site, i, ops[i].place.base,
                    site, i, ops[i].place.base);
        } else if (fragment_type(p->c, param->type)) {
            for (unsigned lane = 0; lane < 4; lane++) {
                if (!fragment_lane(p, ops[i], lane, scratch)) return false;
                fprintf(f, "  .reg .b32 in%u_%u_%u; mov.b32 in%u_%u_%u, r%u;\n",
                        site, i, lane, site, i, lane, scratch);
            }
        } else {
            if (!operand(p, ops[i], scratch))
                return false;
            unsigned w = width(param->type);
            fprintf(f, "  .reg .b%u in%u_%u;\n  mov.b%u in%u_%u, %c%u;\n", w, site, i, w, site, i, bank(param->type), scratch);
        }
    }
    bool vector_result = fragment_type(p->c, rv->type);
    if (vector_result)
        fprintf(f, "  .reg .b32 result%u_<4>;\n", site);
    else if (rv->type != TY_VOID)
        fprintf(f, "  .reg .b%u result%u;\n", width(rv->type), site);
    unsigned n = h->locals.len + 2;
    fprintf(f, "  {\n  .reg .b32 r<%u>;\n  .reg .b64 d<%u>, len<%u>;\n", n, n, n);
    for (unsigned i = 1; i < rv->nops; i++) {
        TypeId t = h->locals.items[i].type;
        if (type_get(p->c, t)->kind == TY_SLICE)
            fprintf(f, "  mov.b64 d%u, in%u_%u;\n  mov.b64 len%u, size%u_%u;\n", i, site, i, i, site, i);
        else if (!fragment_type(p->c, t))
            fprintf(f, "  mov.b%u %c%u, in%u_%u;\n", width(t), bank(t), i, site, i);
    }
    uint64_t *pmin = calloc(h->nparams + 1, sizeof *pmin);
    uint64_t *pmax = malloc((h->nparams + 1) * sizeof *pmax);
    for (unsigned i = 0; i <= h->nparams; i++) pmax[i] = UINT64_MAX;
    for (unsigned i = 1; i < rv->nops && i <= h->nparams; i++) {
        pmin[i] = ptx_op_min_u64(p, ops[i]);
        pmax[i] = ptx_op_max_u64(p, ops[i]);
    }
    Ptx callee = *p;
    callee.b = h;
    callee.site = site;
    callee.min_u64 = NULL;
    callee.max_u64 = NULL;
    callee.copy_of = NULL;
    callee.len_of = NULL;
    callee.shared_len = NULL;
    callee.ssa_writes = NULL;
    callee.param_min = pmin;
    callee.param_max = pmax;
    callee.cur_min = NULL;
    callee.cur_max = NULL;
    callee.is_wg_tid = NULL;
    callee.is_sg_idx = NULL;
    callee.is_sg_cnt = NULL;
    callee.init_nchecks = 0;
    /* Inherit proven (arg_idx < arg_slice.len) bounds checks from caller into inlined helper. */
    for (unsigned ci = 0; ci < p->blk_nchecks && callee.init_nchecks < 16; ci++) {
        if (p->blk_checks[ci].bound_kind != 2) continue;
        unsigned c_idx = p->blk_checks[ci].idx;
        unsigned c_sl = p->blk_checks[ci].bound;
        unsigned pi_idx = 0, pi_sl = 0;
        for (unsigned k = 1; k < rv->nops && k <= h->nparams; k++) {
            if ((ops[k].kind == KO_COPY || ops[k].kind == KO_MOVE) &&
                ops[k].place.base_kind == KB_LOCAL && !ops[k].place.nproj) {
                unsigned root = p->copy_of ? p->copy_of[ops[k].place.base] : ops[k].place.base;
                if (root == c_idx && ops[k].type == TY_USIZE) pi_idx = k;
                if (root == c_sl && type_get(p->c, ops[k].type)->kind == TY_SLICE) pi_sl = k;
            }
        }
        if (pi_idx && pi_sl) {
            callee.init_checks[callee.init_nchecks++] = (PtxCheckedBound){ pi_idx, pi_sl, 0, 2 };
        }
    }
    callee.entry_nchecks = 0;
    callee.blk_nchecks = 0;
    callee.shared_slice = calloc(h->locals.len ? h->locals.len : 1, sizeof(bool));
    for (unsigned i = 1; i < rv->nops; i++) {
        if (type_get(p->c, h->locals.items[i].type)->kind == TY_SLICE &&
            p->shared_slice && p->shared_slice[ops[i].place.base])
            callee.shared_slice[i] = true;
    }
    bool ok = blocks(&callee);
    /* Export bounds checks proven in callee's entry block (which always executes) back to caller. */
    if (ok && p->ssa_writes) {
        for (unsigned ci = 0; ci < callee.entry_nchecks && p->blk_nchecks < 64; ci++) {
            if (callee.entry_checks[ci].bound_kind != 2) continue;
            unsigned pi_idx = callee.entry_checks[ci].idx;
            unsigned pi_sl = callee.entry_checks[ci].bound;
            if (pi_idx >= 1 && pi_idx < rv->nops && pi_idx <= h->nparams &&
                pi_sl >= 1 && pi_sl < rv->nops && pi_sl <= h->nparams) {
                KirOperand oi = ops[pi_idx], os = ops[pi_sl];
                if ((oi.kind == KO_COPY || oi.kind == KO_MOVE) && oi.place.base_kind == KB_LOCAL && !oi.place.nproj &&
                    (os.kind == KO_COPY || os.kind == KO_MOVE) && os.place.base_kind == KB_LOCAL && !os.place.nproj &&
                    p->ssa_writes[oi.place.base] == 1 && p->ssa_writes[os.place.base] == 1) {
                    unsigned c_idx = p->copy_of ? p->copy_of[oi.place.base] : oi.place.base;
                    unsigned c_sl = p->copy_of ? p->copy_of[os.place.base] : os.place.base;
                    bool dup = false;
                    for (unsigned k = 0; k < p->blk_nchecks; k++) {
                        if (p->blk_checks[k].bound_kind == 2 &&
                            p->blk_checks[k].idx == c_idx && p->blk_checks[k].bound == c_sl) {
                            dup = true; break;
                        }
                    }
                    if (!dup)
                        p->blk_checks[p->blk_nchecks++] = (PtxCheckedBound){ c_idx, c_sl, 0, 2 };
                }
            }
        }
    }
    free(callee.shared_slice);
    free(pmin);
    free(pmax);
    if (!ok)
        return false;
    fprintf(f, "inline_end%u:\n  }\n", site);
    if (vector_result) {
        for (unsigned lane = 0; lane < 4; lane++)
            fprintf(f, "  mov.b32 v%u_%u, result%u_%u;\n", dst, lane, site, lane);
    } else if (rv->type != TY_VOID)
        fprintf(f, "  mov.b%u %c%u, result%u;\n", width(rv->type), bank(rv->type), dst, site);
    fputs("  }\n", f);
    return true;
}

/* PTX call parameters have block scope, so multiple call sites can reuse
 * their staging slots. A separate .func is emitted once per specialization. */
static bool call(Ptx *p, const KirRvalue *rv, const KirOperand *ops, unsigned scratch)
{
    if (ops[0].kind != KO_FN || (!scalar(rv->type) && rv->type != TY_VOID))
        return false;
    if (rv->nops == 1 && std_target_fn(p->c, ops[0], "ptx_sm")) {
        fprintf(p->f, "  mov.u32 r%u, %u;\n", scratch, p->target_sm);
        return true;
    }
    if (rv->nops == 1 && std_target_fn(p->c, ops[0], "metal_version")) {
        fprintf(p->f, "  mov.u32 r%u, 0;\n", scratch);
        return true;
    }
    if (rv->nops == 3 && std_math_fn(p->c, ops[0], "dot_i8x4")) {
        if (!operand(p, ops[1], scratch) || !operand(p, ops[2], scratch + 1))
            return false;
        fprintf(p->f, "  dp4a.s32.s32 r%u, r%u, r%u, 0;\n", scratch, scratch, scratch + 1);
        return true;
    }
    if (rv->nops == 5 && std_math_fn(p->c, ops[0], "pack_s8x4")) {
        fputs("  { .reg .b32 x, trunc, tail, step; .reg .b16 byte<4>; .reg .b8 packed<4>; .reg .pred adjust;\n", p->f);
        for (unsigned i = 0; i < 4; i++) {
            if (!operand(p, ops[i + 1], scratch))
                return false;
            fprintf(p->f, "  mov.b32 x, r%u; cvt.rzi.sat.s8.f32 byte%u, x; cvt.s32.s8 trunc, byte%u;\n"
                          "  cvt.rn.f32.s32 tail, trunc; sub.rn.f32 tail, x, tail; abs.f32 tail, tail;\n"
                          "  setp.ge.f32 adjust, tail, 0f3f000000; shr.s32 step, x, 31; or.b32 step, step, 1;\n"
                          "  @adjust add.s32 trunc, trunc, step; cvt.sat.s8.s32 byte%u, trunc; cvt.u8.u16 packed%u, byte%u;\n",
                    scratch, i, i, i, i, i);
        }
        fprintf(p->f, "  mov.b32 r%u, {packed0,packed1,packed2,packed3}; }\n", scratch);
        return true;
    }
    const char *mi = math_instruction(p->c, rv, ops);
    if (mi) {
        if (rv->nops == 2) {
            if (!operand(p, ops[1], scratch))
                return false;
            if (!strcmp(mi, "exp"))
                fprintf(p->f, "  mul.rn.f32 r%u, r%u, 0f3fb8aa3b;\n  ex2.approx.f32 r%u, r%u;\n",
                        scratch, scratch, scratch, scratch);
            else if (!strcmp(mi, "log"))
                fprintf(p->f, "  lg2.approx.f32 r%u, r%u;\n  mul.rn.f32 r%u, r%u, 0f3f317218;\n",
                        scratch, scratch, scratch, scratch);
            else
                fprintf(p->f, "  %s r%u, r%u;\n", mi, scratch, scratch);
            return true;
        }
        if (rv->nops == 3) {
            fputs("  {\n  .reg .b32 _ma, _mb;\n", p->f);
            if (!operand(p, ops[1], scratch))
                return false;
            fprintf(p->f, "  mov.b32 _ma, r%u;\n", scratch);
            if (!operand(p, ops[2], scratch))
                return false;
            fprintf(p->f, "  mov.b32 _mb, r%u;\n", scratch);
            if (!strcmp(mi, "copysign"))
                /* PTX copysign.f32 d, sgn, mag takes sign from first operand */
                fprintf(p->f, "  copysign.f32 r%u, _mb, _ma;\n  }\n", scratch);
            else if (!strcmp(mi, "pow"))
                fprintf(p->f,
                        "  .reg .f32 _p; .reg .pred _pz;\n"
                        "  setp.eq.f32 _pz, _mb, 0f00000000;\n"
                        "  lg2.approx.f32 _p, _ma;\n"
                        "  mul.rn.f32 _p, _p, _mb;\n"
                        "  ex2.approx.f32 _p, _p;\n"
                        "  selp.f32 r%u, 0f3f800000, _p, _pz;\n  }\n",
                        scratch);
            else
                fprintf(p->f, "  %s r%u, _ma, _mb;\n  }\n", mi, scratch);
            return true;
        }
        if (rv->nops == 4) {
            fputs("  {\n  .reg .b32 _ma, _mb, _mc;\n", p->f);
            if (!operand(p, ops[1], scratch))
                return false;
            fprintf(p->f, "  mov.b32 _ma, r%u;\n", scratch);
            if (!operand(p, ops[2], scratch))
                return false;
            fprintf(p->f, "  mov.b32 _mb, r%u;\n", scratch);
            if (!operand(p, ops[3], scratch))
                return false;
            fprintf(p->f, "  mov.b32 _mc, r%u;\n", scratch);
            fprintf(p->f, "  %s r%u, _ma, _mb, _mc;\n  }\n", mi, scratch);
            return true;
        }
    }
    if (decl_get(p->c, ops[0].decl)->attrs & DA_INLINE)
        return inline_call(p, instance_body(p->program, ops[0].inst), rv, ops, scratch);
    if (rv->type == TY_VOID)
        return false;
    fputs("  {\n", p->f);
    for (unsigned i = 1; i < rv->nops; i++) {
        TypeId t = ops[i].type;
        if (!scalar(t) || !operand(p, ops[i], scratch))
            return false;
        fprintf(p->f, "  .reg .b%u argv%u;\n  mov.b%u argv%u, %c%u;\n",
                width(t), i, width(t), i, bank(t), scratch);
    }
    const char *ret_p = p->helper ? "cretval" : "retval";
    const char *arg_p = p->helper ? "carg" : "arg";
    const char *live_p = p->helper ? "c_live_n" : "_live_n";
    const char *stat_p = p->helper ? "c_status" : "_status";
    fprintf(p->f, "  ld.param.u64 addr, [status];\n"
                  "  .param .align 8 .b8 %s[16];\n", ret_p);
    for (unsigned i = 1; i < rv->nops; i++)
        fprintf(p->f, "  .param .b%u %s%u;\n", width(ops[i].type), arg_p, i);
    fprintf(p->f, "  .param .b32 %s;\n  .param .u64 %s;\n", live_p, stat_p);
    for (unsigned i = 1; i < rv->nops; i++)
        fprintf(p->f, "  st.param.b%u [%s%u], argv%u;\n", width(ops[i].type), arg_p, i, i);
    fprintf(p->f, "  st.param.b32 [%s], live_n;\n"
                  "  st.param.u64 [%s], addr;\n", live_p, stat_p);
    fprintf(p->f, "  call (%s), helper%u, (", ret_p, ops[0].inst);
    for (unsigned i = 1; i < rv->nops; i++)
        fprintf(p->f, "%s%s%u", i == 1 ? "" : ", ", arg_p, i);
    fprintf(p->f, "%s%s, %s);\n"
                  "  ld.param.b%u %c%u, [%s+0];\n"
                  "  { .reg .b32 hfail; ld.param.b32 hfail, [%s+8]; setp.ne.u32 pred, hfail, 0; }\n"
                  "  @pred bra bounds_error;\n  }\n",
            rv->nops > 1 ? ", " : "", live_p, stat_p, width(rv->type), bank(rv->type), scratch, ret_p, ret_p);
    return true;
}

/* Only lower conversions whose entire input range is representable, or
 * whose language semantics specify rounding. Checked narrowing is rejected. */
static bool convert(Ptx *p, KirRvalue rv, TypeId from, unsigned reg)
{
    TypeId to = rv.type;
    const char *src = scalar(from), *dst = scalar(to);
    if (narrow_storage(to) || narrow_storage(from)) {
        if (from == to) return true;
        if (from == TY_F32 && to == TY_F16 && rv.op != KC_BITS && rv.op != KC_TRY) {
            fprintf(p->f, "  { .reg .b16 h; cvt.rn.f16.f32 h, r%u; cvt.u32.u16 r%u, h; }\n", reg, reg);
            return true;
        }
        if (to == TY_I8 && (from == TY_U32 || from == TY_I32 || from == TY_U8) && rv.op != KC_TRY) {
            fprintf(p->f, "  cvt.s32.s8 r%u, r%u;\n", reg, reg);
            return true;
        }
        /* ld.global.u16 zero-extends to the 32-bit carrier. */
        if (from == TY_U16 && to == TY_U32 && rv.op != KC_BITS && rv.op != KC_TRY) return true;
        if (to != TY_F32 || rv.op == KC_BITS || rv.op == KC_TRY) return false;
        if (from == TY_F16) {
            fprintf(p->f, "  { .reg .b16 h; cvt.u16.u32 h, r%u; cvt.f32.f16 r%u, h; }\n", reg, reg);
        } else if (from == TY_BF16) {
            fprintf(p->f, "  shl.b32 r%u, r%u, 16;\n", reg, reg);
        } else {
            fprintf(p->f, "  cvt.rn.f32.s32 r%u, r%u;\n", reg, reg);
        }
        return true;
    }
    if (to == TY_U8 || (from == TY_U8 && rv.op == KC_BITS))
        return from == to;
    if (rv.op == KC_BITS)
        return width(from) == width(to);
    if (rv.op == KC_TRY)
        return false;
    if (from == to)
        return true;
    const char *round = "";
    if (dst[0] == 'f') {
        if (src[0] != 'f' || width(to) < width(from))
            round = ".rn";
    } else if (src[0] == 'f') {
        round = ".rzi";
    } else if (width(from) == width(to)) {
        return true;
    }
    fprintf(p->f, "  cvt%s.%s.%s %c%u, %c%u;\n", round, dst, src, bank(to), reg, bank(from), reg);
    return true;
}

static bool fragment_lane(Ptx *p, KirOperand op, unsigned lane, unsigned reg)
{
    if (!fragment_type(p->c, op.type)) return false;
    if (op.kind == KO_CONST) {
        ConstValue cv = p->b->consts.items[op.konst];
        if (cv.kind != CV_AGGREGATE || (cv.nelems && cv.nelems != 4)) return false;
        uint32_t bits = 0;
        if (cv.nelems) {
            ConstValue elem = cv.elems[lane];
            if (elem.kind == CV_FLOAT) {
                float value = (float)elem.f;
                memcpy(&bits, &value, sizeof bits);
            } else if (elem.kind == CV_INT) {
                bits = (uint32_t)elem.mag;
                if (elem.neg) bits = 0u - bits;
            } else return false;
        }
        fprintf(p->f, "  mov.b32 r%u, 0x%x;\n", reg, bits);
    } else {
        if ((op.kind != KO_COPY && op.kind != KO_MOVE) || op.place.base_kind != KB_LOCAL)
            return false;
        if (!op.place.nproj) {
            fprintf(p->f, "  mov.b32 r%u, v%u_%u;\n", reg, op.place.base, lane);
        } else if (indexed(p, op.place)) {
            fprintf(p->f, "  ld.%s.b32 r%u, [%s+%u];\n",
                    place_space(p, op.place.base), reg, addr_reg(p, op.place.base), lane * 4u);
        } else {
            return false;
        }
    }
    return true;
}

/* Each lane owns four output registers. The SM75 16x8x8 instruction
 * takes two packed half pairs from A and one packed pair from B. */
static bool fragment_assign(Ptx *p, const KirStmt *s, const KirOperand *ops, unsigned scratch)
{
    if (s->place.base_kind != KB_LOCAL) return false;
    if (s->place.nproj) {
        if (!indexed(p, s->place)) return false;
        const char *sp = place_space(p, s->place.base);
        for (unsigned i = 0; i < 4; i++) {
            if (s->rv.kind == KR_USE) {
                if (!fragment_lane(p, ops[0], i, scratch)) return false;
            } else if (s->rv.kind == KR_AGGREGATE && s->rv.nops == 4) {
                if (!operand(p, ops[i], scratch)) return false;
            } else {
                return false;
            }
            fprintf(p->f, "  st.%s.b32 [%s+%u], r%u;\n", sp, addr_reg(p, s->place.base), i * 4u, scratch);
        }
        return true;
    }
    unsigned dst = s->place.base;
    if (s->rv.kind == KR_GPU_OP && s->rv.op == KG_SUBGROUP_SUM && s->rv.nops == 1) {
        KirOperand src = ops[0];
        if ((src.kind != KO_COPY && src.kind != KO_MOVE) || src.place.base_kind != KB_LOCAL || src.place.nproj)
            return false;
        fputs("  { .reg .b32 mask, rem, lane, bit, peer, orig<4>; .reg .pred p;\n", p->f);
        if (!p->helper && p->in_sg_uniform)
            fputs("    bar.warp.sync wmask;\n    mov.b32 mask, wmask;\n", p->f);
        else
            fputs("    activemask.b32 mask;\n", p->f);
        for (unsigned lane = 0; lane < 4; lane++)
            fprintf(p->f, "    mov.b32 orig%u, v%u_%u; mov.b32 v%u_%u, orig%u;\n",
                    lane, src.place.base, lane, dst, lane, lane);
        fputs("    setp.ne.u32 p, mask, 0xffffffff; @p bra.uni $part;\n", p->f);
        for (unsigned d = 16; d >= 1; d >>= 1)
            for (unsigned lane = 0; lane < 4; lane++)
                fprintf(p->f, "    shfl.sync.bfly.b32 peer, v%u_%u, %u, 31, mask; add.rn.f32 v%u_%u, v%u_%u, peer;\n",
                        dst, lane, d, dst, lane, dst, lane);
        fputs("    bra.uni $done;\n  $part: mov.b32 rem, mask; bfind.u32 lane, rem;\n", p->f);
        for (unsigned lane = 0; lane < 4; lane++)
            fprintf(p->f, "    shfl.sync.idx.b32 v%u_%u, orig%u, lane, 31, mask;\n", dst, lane, lane);
        fputs("    shl.b32 bit, 1, lane; xor.b32 rem, rem, bit; setp.eq.u32 p, rem, 0; @p bra.uni $done;\n"
              "  $loop: bfind.u32 lane, rem;\n", p->f);
        for (unsigned lane = 0; lane < 4; lane++)
            fprintf(p->f, "    shfl.sync.idx.b32 peer, orig%u, lane, 31, mask; add.rn.f32 v%u_%u, v%u_%u, peer;\n",
                    lane, dst, lane, dst, lane);
        fputs("    shl.b32 bit, 1, lane; xor.b32 rem, rem, bit; setp.ne.u32 p, rem, 0; @p bra.uni $loop;\n"
              "  $done: }\n", p->f);
        return true;
    }
    if (s->rv.kind == KR_CALL && ops[0].kind == KO_FN && (decl_get(p->c, ops[0].decl)->attrs & DA_INLINE))
        return inline_call(p, instance_body(p->program, ops[0].inst), &s->rv, ops, dst);
    for (unsigned i = 0; i < 4; i++) {
        if (s->rv.kind == KR_USE) {
            if (!fragment_lane(p, ops[0], i, scratch)) return false;
        } else if (s->rv.kind == KR_AGGREGATE && s->rv.nops == 4) {
            if (!operand(p, ops[i], scratch)) return false;
        } else {
            return false;
        }
        fprintf(p->f, "  mov.b32 v%u_%u, r%u;\n", dst,i,scratch);
    }
    return true;
}

static unsigned ptx_tile_slot(Ptx *p, unsigned local)
{
    return p->tile_slot ? p->tile_slot[local] : local;
}

static bool ptx_bare_tile_place(Ptx *p, KirPlace pl, unsigned *out_local)
{
    if (pl.base_kind != KB_LOCAL || pl.nproj != 0 || !tile_local(p, pl.base))
        return false;
    *out_local = pl.base;
    return true;
}

static bool ptx_bare_tile_op(Ptx *p, KirOperand op, unsigned *out_local)
{
    return (op.kind == KO_COPY || op.kind == KO_MOVE) && ptx_bare_tile_place(p, op.place, out_local);
}

static bool ptx_bare_loc_array_place(Ptx *p, KirPlace pl, unsigned *out_local)
{
    if (pl.base_kind != KB_LOCAL || pl.nproj != 0 || !local_array(p, pl.base))
        return false;
    *out_local = pl.base;
    return true;
}

static bool ptx_bare_loc_array_op(Ptx *p, KirOperand op, unsigned *out_local)
{
    return (op.kind == KO_COPY || op.kind == KO_MOVE) && ptx_bare_loc_array_place(p, op.place, out_local);
}

static unsigned ptx_log2_pow2(unsigned n)
{
    unsigned s = 0;
    while ((1u << s) < n) s++;
    return s;
}

static bool ptx_tile_op(Ptx *p, const KirStmt *s)
{
    KirRvalue rv = s->rv;
    const KirOperand *ops = rv.nops ? &p->b->operands.items[rv.first_op] : NULL;
    unsigned dst_l = 0;
    unsigned tmp0 = p->b->locals.len, tmp1 = tmp0 + 1;
    /* Emit warp base helper macro inline: lane = %laneid, wid = tid >> 5. */
    switch ((KirGpuOp)rv.op) {
    case KG_TILE_ZERO:
    case KG_TILE_FILL: {
        if (!ptx_bare_tile_place(p, s->place, &dst_l)) return false;
        TypeId tt = rv.type;
        TypeId et = type_elem(p->c, tt);
        unsigned cnt = type_tile_rows(p->c, tt) * type_tile_cols(p->c, tt);
        unsigned esz = et == TY_I8 ? 1u : et == TY_F16 ? 2u : 4u;
        if (ptx_tile_reg_kind(p, dst_l) != PTX_TREG_NONE) {
            unsigned nregs = ptx_tile_nregs(p, dst_l);
            if (rv.op == KG_TILE_ZERO) {
                for (unsigned k = 0; k < nregs; k++)
                    fprintf(p->f, "  mov.b32 tr%u_%u, 0;\n", dst_l, k);
                return true;
            }
            if (ptx_tile_reg_kind(p, dst_l) == PTX_TREG_ACC) {
                if (!operand(p, ops[0], tmp0))
                    return false;
                for (unsigned k = 0; k < nregs; k++)
                    fprintf(p->f, "  mov.b32 tr%u_%u, r%u;\n", dst_l, k, tmp0);
                return true;
            }
        }
        if (rv.op == KG_TILE_ZERO) {
            unsigned words = (cnt * esz) / 4u;
            fprintf(p->f,
                    "  { .reg .u32 lane, wid, idx; .reg .u64 base, off, a; .reg .pred lp;\n"
                    "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                    "    mov.u64 base, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 base, base, off;\n"
                    "    mov.u32 idx, lane;\n"
                    "$tzl: setp.ge.u32 lp, idx, %u; @lp bra $tzd;\n"
                    "    mul.wide.u32 off, idx, 4; add.u64 a, base, off; st.shared.b32 [a], 0;\n"
                    "    add.u32 idx, idx, 32; bra $tzl;\n"
                    "$tzd: bar.warp.sync 0xffffffff; }\n",
                    p->site, ptx_tile_slot(p, dst_l), cnt * esz, words);
            return true;
        }
        if (!operand(p, ops[0], tmp0))
            return false;
        fprintf(p->f,
                "  { .reg .u32 lane, wid, idx; .reg .u64 base, off, a; .reg .pred lp;\n"
                "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                "    mov.u64 base, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 base, base, off;\n"
                "    mov.u32 idx, lane;\n"
                "$tzl: setp.ge.u32 lp, idx, %u; @lp bra $tzd;\n"
                "    mul.wide.u32 off, idx, %u; add.u64 a, base, off;\n",
                p->site, ptx_tile_slot(p, dst_l), cnt * esz, cnt, esz);
        if (esz == 1) fprintf(p->f, "    st.shared.s8 [a], r%u;\n", tmp0);
        else if (esz == 2) fprintf(p->f, "    { .reg .b16 hv; cvt.u16.u32 hv, r%u; st.shared.b16 [a], hv; }\n", tmp0);
        else fprintf(p->f, "    st.shared.b32 [a], r%u;\n", tmp0);
        fputs("    add.u32 idx, idx, 32; bra $tzl;\n"
              "$tzd: bar.warp.sync 0xffffffff; }\n", p->f);
        return true;
    }
    case KG_TILE_LOAD:
    case KG_TILE_LOAD_T:
    case KG_TILE_LOAD_OR:
    case KG_TILE_LOAD_T_OR:
    case KG_TILE_LOAD_PACKED:
    case KG_TILE_LOAD_T_PACKED: {
        if (!ptx_bare_tile_place(p, s->place, &dst_l)) return false;
        TypeId tt = rv.type;
        TypeId et = type_elem(p->c, tt);
        unsigned rows = type_tile_rows(p->c, tt), cols = type_tile_cols(p->c, tt);
        unsigned cnt = rows * cols, esz = et == TY_I8 ? 1u : et == TY_F16 ? 2u : 4u;
        bool bounded = rv.op == KG_TILE_LOAD_OR || rv.op == KG_TILE_LOAD_T_OR;
        bool trans = rv.op == KG_TILE_LOAD_T || rv.op == KG_TILE_LOAD_T_OR || rv.op == KG_TILE_LOAD_T_PACKED;
        bool packed = rv.op == KG_TILE_LOAD_PACKED || rv.op == KG_TILE_LOAD_T_PACKED;
        if (!slice_operand(p, ops[0])) return false;
        unsigned src_l = ops[0].place.base;
        const char *sp = place_space(p, src_l);
        if (!operand(p, ops[1], tmp0) || !operand(p, ops[2], tmp1)) return false;
        fprintf(p->f,
                "  { .reg .u32 lane, wid, idx, tr, tc; .reg .u64 base, off, a, goff, ga, voff, vstr;\n"
                "    .reg .pred lp;\n"
                "    mov.b64 voff, d%u; mov.b64 vstr, d%u;\n",
                tmp0, tmp1);
        if (bounded) {
            fputs("    .reg .u64 vvr, vvc; .reg .b32 vpad; .reg .pred ib1, ib2;\n", p->f);
            if (!operand(p, ops[3], tmp0) || !operand(p, ops[4], tmp1)) return false;
            fprintf(p->f, "    mov.b64 vvr, d%u; mov.b64 vvc, d%u;\n", tmp0, tmp1);
            if (!operand(p, ops[5], tmp0)) return false;
            fprintf(p->f, "    mov.b32 vpad, r%u;\n", tmp0);
        }
        /* Whole-rectangle overflow + slice-bounds precondition before any lane touches memory. */
        {
            unsigned mr = trans ? cols : rows, mc = (trans ? rows : cols) / (packed ? 4u : 1u);
            if (bounded || !ptx_tile_bounds_safe(p, src_l, ops[1], ops[2], mr, mc)) {
            fprintf(p->f,
                    "    { .reg .u64 ar, ac, rlast, clast, rspan, rhi, loff, lidx;\n"
                    "      .reg .pred empty, ov1, ov2, ov3, oob;\n"
                    "      mov.u64 ar, %u; mov.u64 ac, %u;\n", mr, mc);
            if (bounded)
                fputs("      min.u64 ar, ar, vvr; min.u64 ac, ac, vvc;\n", p->f);
            fprintf(p->f,
                    "      setp.eq.u64 empty, ar, 0; @empty bra $tbok;\n"
                    "      setp.eq.u64 empty, ac, 0; @empty bra $tbok;\n"
                    "      sub.u64 rlast, ar, 1; sub.u64 clast, ac, 1;\n"
                    "      mul.hi.u64 rhi, rlast, vstr; setp.ne.u64 ov1, rhi, 0;\n"
                    "      mul.lo.u64 rspan, rlast, vstr;\n"
                    "      add.u64 loff, rspan, clast; setp.lt.u64 ov2, loff, rspan;\n"
                    "      add.u64 lidx, voff, loff; setp.lt.u64 ov3, lidx, voff;\n"
                    "      setp.ge.u64 oob, lidx, len%u;\n"
                    "      or.pred oob, oob, ov1; or.pred oob, oob, ov2; or.pred oob, oob, ov3;\n"
                    "      @oob bra bounds_error;\n$tbok: }\n", src_l);
            }
        }
        if (ptx_reg_tile(p, tt)) {
            unsigned nregs = cols == 8 ? 4u : 8u;
            fputs("    { .reg .u32 lane, gid, tid4, r0, r1, c0, c1;\n"
                  "      mov.u32 lane, %laneid; shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n"
                  "      add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n", p->f);
            if (!strcmp(sp, "shared"))
                fputs("      bar.warp.sync 0xffffffff;\n", p->f);
            for (unsigned pi = 0; pi < nregs; pi += 4) {
                unsigned nj = (pi / 4) * 8u;
                fprintf(p->f, "      shl.b32 c0, tid4, 1; add.u32 c0, c0, %u; add.u32 c1, c0, 1;\n", nj);
                const char *rs[4] = { "r0", "r0", "r1", "r1" };
                const char *cs[4] = { "c0", "c1", "c0", "c1" };
                for (unsigned e = 0; e < 4; e++) {
                    if (bounded) {
                        fprintf(p->f,
                                "      { .reg .u64 r64, c64; cvt.u64.u32 r64, %s; cvt.u64.u32 c64, %s;\n"
                                "        setp.lt.u64 ib1, r64, vvr; setp.lt.u64 ib2, c64, vvc; and.pred ib1, ib1, ib2;\n"
                                "        @!ib1 mov.b32 tr%u_%u, vpad; @!ib1 bra $rl%u_%u;\n"
                                "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                "        mul.lo.u64 goff, goff, 4; add.u64 ga, d%u, goff; ld.%s.b32 tr%u_%u, [ga];\n"
                                "      $rl%u_%u: }\n",
                                trans ? cs[e] : rs[e], trans ? rs[e] : cs[e],
                                dst_l, pi + e, pi, e, src_l, sp, dst_l, pi + e, pi, e);
                    } else {
                        fprintf(p->f,
                                "      { .reg .u64 r64, c64; cvt.u64.u32 r64, %s; cvt.u64.u32 c64, %s;\n"
                                "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                "        mul.lo.u64 goff, goff, 4; add.u64 ga, d%u, goff; ld.%s.b32 tr%u_%u, [ga]; }\n",
                                trans ? cs[e] : rs[e], trans ? rs[e] : cs[e], src_l, sp, dst_l, pi + e);
                    }
                }
            }
            fputs("    } }\n", p->f);
            return true;
        }
        if (ptx_tile_reg_kind(p, dst_l) == PTX_TREG_A) {
            fputs("    { .reg .u32 gid, tid4, r0, r1;\n"
                  "      mov.u32 lane, %laneid; shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n"
                  "      add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n", p->f);
            if (packed && !trans) {
                unsigned nregs = cols == 16 ? 2u : 4u;
                if (!strcmp(sp, "shared") && ptx_is_mult(p, ops[1], 4, 16) && ptx_is_mult(p, ops[2], 4, 16)) {
                    if (nregs == 4u) {
                        fprintf(p->f,
                                "      { .reg .u32 lr, lc, vs32, vo32, sb32, sa32;\n"
                                "        and.b32 lr, lane, 15; and.b32 lc, lane, 16;\n"
                                "        cvt.u32.u64 vs32, vstr; cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                                "        mad.lo.u32 sa32, lr, vs32, vo32; shl.b32 sa32, sa32, 2;\n"
                                "        add.u32 sa32, sa32, lc; add.u32 sa32, sb32, sa32;\n"
                                "        ldmatrix.sync.aligned.m8n8.x4.shared.b16 {tr%u_0, tr%u_1, tr%u_2, tr%u_3}, [sa32]; }\n",
                                src_l, dst_l, dst_l, dst_l, dst_l);
                    } else {
                        fprintf(p->f,
                                "      { .reg .u32 lr, vs32, vo32, sb32, sa32;\n"
                                "        and.b32 lr, lane, 15;\n"
                                "        cvt.u32.u64 vs32, vstr; cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                                "        mad.lo.u32 sa32, lr, vs32, vo32; shl.b32 sa32, sa32, 2;\n"
                                "        add.u32 sa32, sb32, sa32;\n"
                                "        ldmatrix.sync.aligned.m8n8.x2.shared.b16 {tr%u_0, tr%u_1}, [sa32]; }\n",
                                src_l, dst_l, dst_l);
                    }
                    fputs("    } }\n", p->f);
                    return true;
                }
                for (unsigned ri = 0; ri < nregs; ri++) {
                    const char *rr = (ri & 1u) ? "r1" : "r0";
                    unsigned woff = (ri >= 2u) ? 4u : 0u;
                    fprintf(p->f,
                            "      { .reg .u32 w0; .reg .u64 r64, c64; add.u32 w0, tid4, %u;\n"
                            "        cvt.u64.u32 r64, %s; cvt.u64.u32 c64, w0;\n"
                            "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                            "        shl.b64 goff, goff, 2; add.u64 ga, d%u, goff; ld.%s.b32 tr%u_%u, [ga]; }\n",
                            woff, rr, src_l, sp, dst_l, ri);
                }
                fputs("    } }\n", p->f);
                return true;
            }
            if (et == TY_I8) {
                unsigned nregs = cols == 16 ? 2u : 4u;
                if (!trans) {
                    fputs("      { .reg .u64 aln; .reg .pred bad;\n"
                          "        or.b64 aln, voff, vstr; and.b64 aln, aln, 3; setp.ne.u64 bad, aln, 0;\n", p->f);
                    if (bounded) {
                        fprintf(p->f,
                                "        { .reg .pred br, bc; setp.lt.u64 br, vvr, 16; setp.lt.u64 bc, vvc, %u;\n"
                                "          or.pred bad, bad, br; or.pred bad, bad, bc; }\n", cols);
                    }
                    fputs("        @bad bra $tla_s; }\n", p->f);
                    for (unsigned ri = 0; ri < nregs; ri++) {
                        const char *rr = (ri & 1u) ? "r1" : "r0";
                        unsigned coff = (ri >= 2u) ? 16u : 0u;
                        fprintf(p->f,
                                "      { .reg .u32 c0; .reg .u64 r64, c64; shl.b32 c0, tid4, 2; add.u32 c0, c0, %u;\n"
                                "        cvt.u64.u32 r64, %s; cvt.u64.u32 c64, c0;\n"
                                "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                "        add.u64 ga, d%u, goff; ld.%s.b32 tr%u_%u, [ga]; }\n",
                                coff, rr, src_l, sp, dst_l, ri);
                    }
                    fputs("      bra $tla_d;\n$tla_s:\n", p->f);
                }
                for (unsigned ri = 0; ri < nregs; ri++) {
                    const char *rr = (ri & 1u) ? "r1" : "r0";
                    unsigned coff = (ri >= 2u) ? 16u : 0u;
                    fprintf(p->f, "      { .reg .u32 c0, acc; .reg .b32 bv; mov.u32 acc, 0; shl.b32 c0, tid4, 2; add.u32 c0, c0, %u;\n", coff);
                    for (unsigned bi = 0; bi < 4; bi++) {
                        fprintf(p->f, "        { .reg .u32 cb; .reg .u64 r64, c64; add.u32 cb, c0, %u; cvt.u64.u32 r64, %s; cvt.u64.u32 c64, %s;\n",
                                bi, trans ? "cb" : rr, trans ? rr : "cb");
                        if (bounded) {
                            fprintf(p->f,
                                    "          setp.lt.u64 ib1, r64, vvr; setp.lt.u64 ib2, c64, vvc; and.pred ib1, ib1, ib2;\n"
                                    "          @!ib1 and.b32 bv, vpad, 0xff; @!ib1 bra $ab%u_%u;\n"
                                    "          mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                    "          add.u64 ga, d%u, goff; ld.%s.u8 bv, [ga];\n"
                                    "$ab%u_%u:\n", ri, bi, src_l, sp, ri, bi);
                        } else {
                            fprintf(p->f,
                                    "          mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                    "          add.u64 ga, d%u, goff; ld.%s.u8 bv, [ga];\n", src_l, sp);
                        }
                        if (bi > 0) fprintf(p->f, "          shl.b32 bv, bv, %u;\n", bi * 8u);
                        fputs("          or.b32 acc, acc, bv; }\n", p->f);
                    }
                    fprintf(p->f, "        mov.b32 tr%u_%u, acc; }\n", dst_l, ri);
                }
                if (!trans) fputs("$tla_d:\n", p->f);
            } else { /* TY_F16, 16x16 */
                if (!trans && !bounded && !strcmp(sp, "shared") &&
                    ptx_is_mult(p, ops[1], 8, 16) && ptx_is_mult(p, ops[2], 8, 16)) {
                    fprintf(p->f,
                            "      { .reg .u32 lr, lc, vs32, vo32, sb32, sa32;\n"
                            "        and.b32 lr, lane, 15; and.b32 lc, lane, 16;\n"
                            "        cvt.u32.u64 vs32, vstr; cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                            "        mad.lo.u32 sa32, lr, vs32, vo32; shl.b32 sa32, sa32, 1;\n"
                            "        add.u32 sa32, sa32, lc; add.u32 sa32, sb32, sa32;\n"
                            "        ldmatrix.sync.aligned.m8n8.x4.shared.b16 {tr%u_0, tr%u_1, tr%u_2, tr%u_3}, [sa32]; }\n"
                            "    } }\n",
                            src_l, dst_l, dst_l, dst_l, dst_l);
                    return true;
                }
                bool static_aln = !trans && !bounded &&
                                  ptx_is_mult(p, ops[1], 2, 16) && ptx_is_mult(p, ops[2], 2, 16);
                if (!trans) {
                    if (!static_aln) {
                        fputs("      { .reg .u64 aln; .reg .pred bad;\n"
                              "        or.b64 aln, voff, vstr; and.b64 aln, aln, 1; setp.ne.u64 bad, aln, 0;\n", p->f);
                        if (bounded) {
                            fputs("        { .reg .pred br, bc; setp.lt.u64 br, vvr, 16; setp.lt.u64 bc, vvc, 16;\n"
                                  "          or.pred bad, bad, br; or.pred bad, bad, bc; }\n", p->f);
                        }
                        fputs("        @bad bra $tla_s; }\n", p->f);
                    }
                    for (unsigned ri = 0; ri < 4; ri++) {
                        const char *rr = (ri & 1u) ? "r1" : "r0";
                        unsigned coff = (ri >= 2u) ? 8u : 0u;
                        fprintf(p->f,
                                "      { .reg .u32 c0; .reg .u64 r64, c64; shl.b32 c0, tid4, 1; add.u32 c0, c0, %u;\n"
                                "        cvt.u64.u32 r64, %s; cvt.u64.u32 c64, c0;\n"
                                "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                "        shl.b64 goff, goff, 1; add.u64 ga, d%u, goff; ld.%s.b32 tr%u_%u, [ga]; }\n",
                                coff, rr, src_l, sp, dst_l, ri);
                    }
                    if (static_aln) {
                        fputs("    } }\n", p->f);
                        return true;
                    }
                    fputs("      bra $tla_d;\n$tla_s:\n", p->f);
                }
                for (unsigned ri = 0; ri < 4; ri++) {
                    const char *rr = (ri & 1u) ? "r1" : "r0";
                    unsigned coff = (ri >= 2u) ? 8u : 0u;
                    fprintf(p->f, "      { .reg .u32 c0; .reg .b16 h0, h1; shl.b32 c0, tid4, 1; add.u32 c0, c0, %u;\n", coff);
                    for (unsigned bi = 0; bi < 2; bi++) {
                        fprintf(p->f, "        { .reg .u32 cb; .reg .u64 r64, c64; add.u32 cb, c0, %u; cvt.u64.u32 r64, %s; cvt.u64.u32 c64, %s;\n",
                                bi, trans ? "cb" : rr, trans ? rr : "cb");
                        if (bounded) {
                            fprintf(p->f,
                                    "          setp.lt.u64 ib1, r64, vvr; setp.lt.u64 ib2, c64, vvc; and.pred ib1, ib1, ib2;\n"
                                    "          @!ib1 cvt.u16.u32 h%u, vpad; @!ib1 bra $ah%u_%u;\n"
                                    "          mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                    "          shl.b64 goff, goff, 1; add.u64 ga, d%u, goff; ld.%s.b16 h%u, [ga];\n"
                                    "$ah%u_%u: }\n", bi, ri, bi, src_l, sp, bi, ri, bi);
                        } else {
                            fprintf(p->f,
                                    "          mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                    "          shl.b64 goff, goff, 1; add.u64 ga, d%u, goff; ld.%s.b16 h%u, [ga]; }\n", src_l, sp, bi);
                        }
                    }
                    fprintf(p->f, "        mov.b32 tr%u_%u, {h0, h1}; }\n", dst_l, ri);
                }
                if (!trans) fputs("$tla_d:\n", p->f);
            }
            fputs("    } }\n", p->f);
            return true;
        }
        if (ptx_tile_reg_kind(p, dst_l) == PTX_TREG_B) {
            fputs("    { .reg .u32 gid, tid4;\n"
                  "      mov.u32 lane, %laneid; shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n", p->f);
            unsigned npan = cols == 16 ? 2u : 1u;
            if (packed && trans) {
                unsigned nk = rows == 32 ? 2u : 1u;
                if (!strcmp(sp, "shared") && npan == 2u && ptx_is_mult(p, ops[1], 4, 16) && ptx_is_mult(p, ops[2], 4, 16)) {
                    if (nk == 2u) {
                        fprintf(p->f,
                                "      { .reg .u32 lc, lk, hi, vs32, vo32, sb32, sa32;\n"
                                "        and.b32 hi, lane, 16; shr.u32 hi, hi, 1; and.b32 lc, lane, 7; or.b32 lc, lc, hi;\n"
                                "        and.b32 lk, lane, 8; shl.b32 lk, lk, 1;\n"
                                "        cvt.u32.u64 vs32, vstr; cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                                "        mad.lo.u32 sa32, lc, vs32, vo32; shl.b32 sa32, sa32, 2;\n"
                                "        add.u32 sa32, sa32, lk; add.u32 sa32, sb32, sa32;\n"
                                "        ldmatrix.sync.aligned.m8n8.x4.shared.b16 {tr%u_0, tr%u_1, tr%u_2, tr%u_3}, [sa32]; }\n",
                                src_l, dst_l, dst_l, dst_l, dst_l);
                    } else {
                        fprintf(p->f,
                                "      { .reg .u32 lc, vs32, vo32, sb32, sa32;\n"
                                "        and.b32 lc, lane, 15;\n"
                                "        cvt.u32.u64 vs32, vstr; cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                                "        mad.lo.u32 sa32, lc, vs32, vo32; shl.b32 sa32, sa32, 2;\n"
                                "        add.u32 sa32, sb32, sa32;\n"
                                "        ldmatrix.sync.aligned.m8n8.x2.shared.b16 {tr%u_0, tr%u_1}, [sa32]; }\n",
                                src_l, dst_l, dst_l);
                    }
                    fputs("    } }\n", p->f);
                    return true;
                }
                for (unsigned pi = 0; pi < npan; pi++) {
                    for (unsigned ki = 0; ki < nk; ki++) {
                        unsigned ri = pi * nk + ki;
                        fprintf(p->f,
                                "      { .reg .u32 cn, kw; .reg .u64 r64, c64; add.u32 cn, gid, %u; add.u32 kw, tid4, %u;\n"
                                "        cvt.u64.u32 r64, cn; cvt.u64.u32 c64, kw;\n"
                                "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                "        shl.b64 goff, goff, 2; add.u64 ga, d%u, goff; ld.%s.b32 tr%u_%u, [ga]; }\n",
                                pi * 8u, ki * 4u, src_l, sp, dst_l, ri);
                    }
                }
                fputs("    } }\n", p->f);
                return true;
            }
            if (et == TY_I8) {
                unsigned nk = rows == 32 ? 2u : 1u;
                if (trans) {
                    fputs("      { .reg .u64 aln; .reg .pred bad;\n"
                          "        or.b64 aln, voff, vstr; and.b64 aln, aln, 3; setp.ne.u64 bad, aln, 0;\n", p->f);
                    if (bounded) {
                        fprintf(p->f,
                                "        { .reg .pred br, bc; setp.lt.u64 br, vvr, %u; setp.lt.u64 bc, vvc, %u;\n"
                                "          or.pred bad, bad, br; or.pred bad, bad, bc; }\n",
                                cols, rows);
                    }
                    fputs("        @bad bra $tlb_s; }\n", p->f);
                    for (unsigned pi = 0; pi < npan; pi++) {
                        for (unsigned ki = 0; ki < nk; ki++) {
                            unsigned ri = pi * nk + ki;
                            fprintf(p->f,
                                    "      { .reg .u32 cn, k0; .reg .u64 r64, c64; add.u32 cn, gid, %u; shl.b32 k0, tid4, 2; add.u32 k0, k0, %u;\n"
                                    "        cvt.u64.u32 r64, cn; cvt.u64.u32 c64, k0;\n"
                                    "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                    "        add.u64 ga, d%u, goff; ld.%s.b32 tr%u_%u, [ga]; }\n",
                                    pi * 8u, ki * 16u, src_l, sp, dst_l, ri);
                        }
                    }
                    fputs("      bra $tlb_d;\n$tlb_s:\n", p->f);
                }
                for (unsigned pi = 0; pi < npan; pi++) {
                    for (unsigned ki = 0; ki < nk; ki++) {
                        unsigned ri = pi * nk + ki;
                        fprintf(p->f, "      { .reg .u32 cn, k0, acc; .reg .b32 bv; mov.u32 acc, 0; add.u32 cn, gid, %u; shl.b32 k0, tid4, 2; add.u32 k0, k0, %u;\n",
                                pi * 8u, ki * 16u);
                        for (unsigned bi = 0; bi < 4; bi++) {
                            fprintf(p->f, "        { .reg .u32 kb; .reg .u64 r64, c64; add.u32 kb, k0, %u; cvt.u64.u32 r64, %s; cvt.u64.u32 c64, %s;\n",
                                    bi, trans ? "cn" : "kb", trans ? "kb" : "cn");
                            if (bounded) {
                                fprintf(p->f,
                                        "          setp.lt.u64 ib1, r64, vvr; setp.lt.u64 ib2, c64, vvc; and.pred ib1, ib1, ib2;\n"
                                        "          @!ib1 and.b32 bv, vpad, 0xff; @!ib1 bra $bb%u_%u;\n"
                                        "          mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                        "          add.u64 ga, d%u, goff; ld.%s.u8 bv, [ga];\n"
                                        "$bb%u_%u:\n", ri, bi, src_l, sp, ri, bi);
                            } else {
                                fprintf(p->f,
                                        "          mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                        "          add.u64 ga, d%u, goff; ld.%s.u8 bv, [ga];\n", src_l, sp);
                            }
                            if (bi > 0) fprintf(p->f, "          shl.b32 bv, bv, %u;\n", bi * 8u);
                            fputs("          or.b32 acc, acc, bv; }\n", p->f);
                        }
                        fprintf(p->f, "        mov.b32 tr%u_%u, acc; }\n", dst_l, ri);
                    }
                }
                if (trans) fputs("$tlb_d:\n", p->f);
            } else { /* TY_F16, 16x8 or 16x16 */
                if (!bounded && npan == 2u && !strcmp(sp, "shared") &&
                    ptx_is_mult(p, ops[1], 8, 16) && ptx_is_mult(p, ops[2], 8, 16)) {
                    if (trans) {
                        fprintf(p->f,
                                "      { .reg .u32 lc, lk, hi, vs32, vo32, sb32, sa32;\n"
                                "        and.b32 hi, lane, 16; shr.u32 hi, hi, 1; and.b32 lc, lane, 7; or.b32 lc, lc, hi;\n"
                                "        and.b32 lk, lane, 8; shl.b32 lk, lk, 1;\n"
                                "        cvt.u32.u64 vs32, vstr; cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                                "        mad.lo.u32 sa32, lc, vs32, vo32; shl.b32 sa32, sa32, 1;\n"
                                "        add.u32 sa32, sa32, lk; add.u32 sa32, sb32, sa32;\n"
                                "        ldmatrix.sync.aligned.m8n8.x4.shared.b16 {tr%u_0, tr%u_1, tr%u_2, tr%u_3}, [sa32]; }\n"
                                "    } }\n",
                                src_l, dst_l, dst_l, dst_l, dst_l);
                    } else {
                        fprintf(p->f,
                                "      { .reg .u32 lr, lc, vs32, vo32, sb32, sa32;\n"
                                "        and.b32 lr, lane, 15; and.b32 lc, lane, 16;\n"
                                "        cvt.u32.u64 vs32, vstr; cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                                "        mad.lo.u32 sa32, lr, vs32, vo32; shl.b32 sa32, sa32, 1;\n"
                                "        add.u32 sa32, sa32, lc; add.u32 sa32, sb32, sa32;\n"
                                "        ldmatrix.sync.aligned.m8n8.x4.trans.shared.b16 {tr%u_0, tr%u_1, tr%u_2, tr%u_3}, [sa32]; }\n"
                                "    } }\n",
                                src_l, dst_l, dst_l, dst_l, dst_l);
                    }
                    return true;
                }
                bool static_aln = trans && !bounded &&
                                  ptx_is_mult(p, ops[1], 2, 16) && ptx_is_mult(p, ops[2], 2, 16);
                if (trans) {
                    if (!static_aln) {
                        fputs("      { .reg .u64 aln; .reg .pred bad;\n"
                              "        or.b64 aln, voff, vstr; and.b64 aln, aln, 1; setp.ne.u64 bad, aln, 0;\n", p->f);
                        if (bounded) {
                            fprintf(p->f,
                                    "        { .reg .pred br, bc; setp.lt.u64 br, vvr, %u; setp.lt.u64 bc, vvc, 16;\n"
                                    "          or.pred bad, bad, br; or.pred bad, bad, bc; }\n",
                                    cols);
                        }
                        fputs("        @bad bra $tlb_s; }\n", p->f);
                    }
                    for (unsigned pi = 0; pi < npan; pi++) {
                        for (unsigned ki = 0; ki < 2; ki++) {
                            unsigned ri = pi * 2u + ki;
                            fprintf(p->f,
                                    "      { .reg .u32 cn, k0; .reg .u64 r64, c64; add.u32 cn, gid, %u; shl.b32 k0, tid4, 1; add.u32 k0, k0, %u;\n"
                                    "        cvt.u64.u32 r64, cn; cvt.u64.u32 c64, k0;\n"
                                    "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                    "        shl.b64 goff, goff, 1; add.u64 ga, d%u, goff; ld.%s.b32 tr%u_%u, [ga]; }\n",
                                    pi * 8u, ki * 8u, src_l, sp, dst_l, ri);
                        }
                    }
                    if (static_aln) {
                        fputs("    } }\n", p->f);
                        return true;
                    }
                    fputs("      bra $tlb_d;\n$tlb_s:\n", p->f);
                }
                for (unsigned pi = 0; pi < npan; pi++) {
                    for (unsigned ki = 0; ki < 2; ki++) {
                        unsigned ri = pi * 2u + ki;
                        fprintf(p->f, "      { .reg .u32 cn, k0; .reg .b16 h0, h1; add.u32 cn, gid, %u; shl.b32 k0, tid4, 1; add.u32 k0, k0, %u;\n",
                                pi * 8u, ki * 8u);
                        for (unsigned bi = 0; bi < 2; bi++) {
                            fprintf(p->f, "        { .reg .u32 kb; .reg .u64 r64, c64; add.u32 kb, k0, %u; cvt.u64.u32 r64, %s; cvt.u64.u32 c64, %s;\n",
                                    bi, trans ? "cn" : "kb", trans ? "kb" : "cn");
                            if (bounded) {
                                fprintf(p->f,
                                        "          setp.lt.u64 ib1, r64, vvr; setp.lt.u64 ib2, c64, vvc; and.pred ib1, ib1, ib2;\n"
                                        "          @!ib1 cvt.u16.u32 h%u, vpad; @!ib1 bra $bh%u_%u;\n"
                                        "          mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                        "          shl.b64 goff, goff, 1; add.u64 ga, d%u, goff; ld.%s.b16 h%u, [ga];\n"
                                        "$bh%u_%u: }\n", bi, ri, bi, src_l, sp, bi, ri, bi);
                            } else {
                                fprintf(p->f,
                                        "          mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                        "          shl.b64 goff, goff, 1; add.u64 ga, d%u, goff; ld.%s.b16 h%u, [ga]; }\n", src_l, sp, bi);
                            }
                        }
                        fprintf(p->f, "        mov.b32 tr%u_%u, {h0, h1}; }\n", dst_l, ri);
                    }
                }
                if (trans) fputs("$tlb_d:\n", p->f);
            }
            fputs("    } }\n", p->f);
            return true;
        }
        fprintf(p->f,
                "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                "    mov.u64 base, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 base, base, off;\n",
                p->site, ptx_tile_slot(p, dst_l), cnt * esz);
        if (!strcmp(sp, "shared"))
            fputs("    bar.warp.sync 0xffffffff;\n", p->f);
        if (!bounded && !trans && !packed && (esz == 1 || esz == 2) && (cols * esz) % 4u == 0) {
            unsigned pack = 4u / esz;
            unsigned wcols = cols / pack;
            unsigned wcnt = cnt / pack;
            fprintf(p->f,
                    "    { .reg .u64 aln; .reg .pred unaln;\n"
                    "      or.b64 aln, voff, vstr; and.b64 aln, aln, %u; setp.ne.u64 unaln, aln, 0; @unaln bra $tll_s;\n"
                    "      mov.u32 idx, lane;\n"
                    "$tll_w: setp.ge.u32 lp, idx, %u; @lp bra $tld;\n"
                    "      shr.u32 tr, idx, %u; and.b32 tc, idx, %u; shl.b32 tc, tc, %u;\n"
                    "      mul.wide.u32 off, idx, 4; add.u64 a, base, off;\n"
                    "      { .reg .u64 r64, c64; .reg .b32 wv; cvt.u64.u32 r64, tr; cvt.u64.u32 c64, tc;\n"
                    "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                    "        mul.lo.u64 goff, goff, %u; add.u64 ga, d%u, goff;\n"
                    "        ld.%s.b32 wv, [ga]; st.shared.b32 [a], wv; }\n"
                    "      add.u32 idx, idx, 32; bra $tll_w;\n"
                    "$tll_s: }\n",
                    pack - 1u, wcnt, ptx_log2_pow2(wcols), wcols - 1u, ptx_log2_pow2(pack), esz, src_l, sp);
        }
        fprintf(p->f,
                "    mov.u32 idx, lane;\n"
                "$tll: setp.ge.u32 lp, idx, %u; @lp bra $tld;\n"
                "    shr.u32 tr, idx, %u; and.b32 tc, idx, %u;\n"
                "    mul.wide.u32 off, idx, %u; add.u64 a, base, off;\n",
                cnt, ptx_log2_pow2(cols), cols - 1u, esz);
        if (bounded) {
            fprintf(p->f,
                    "    { .reg .u64 r64, c64; cvt.u64.u32 r64, %s; cvt.u64.u32 c64, %s;\n"
                    "      setp.lt.u64 ib1, r64, vvr; setp.lt.u64 ib2, c64, vvc; and.pred ib1, ib1, ib2;\n"
                    "      @!ib1 bra $tlpad;\n"
                    "      mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                    "      mul.lo.u64 goff, goff, %u; add.u64 ga, d%u, goff;\n",
                    trans ? "tc" : "tr", trans ? "tr" : "tc", esz, src_l);
            if (esz == 1) fprintf(p->f, "      { .reg .b32 bv; ld.%s.s8 bv, [ga]; st.shared.s8 [a], bv; }\n", sp);
            else if (esz == 2) fprintf(p->f, "      { .reg .b16 hv; ld.%s.b16 hv, [ga]; st.shared.b16 [a], hv; }\n", sp);
            else fprintf(p->f, "      { .reg .b32 fv; ld.%s.b32 fv, [ga]; st.shared.b32 [a], fv; }\n", sp);
            fputs("      bra $tlnx;\n$tlpad:\n", p->f);
            if (esz == 1) fputs("      st.shared.s8 [a], vpad;\n", p->f);
            else if (esz == 2) fputs("      { .reg .b16 hv; cvt.u16.u32 hv, vpad; st.shared.b16 [a], hv; }\n", p->f);
            else fputs("      st.shared.b32 [a], vpad;\n", p->f);
            fputs("$tlnx: }\n", p->f);
        } else if (packed) {
            fprintf(p->f,
                    "    { .reg .u32 sw, sb; .reg .u64 r64, c64; .reg .b32 wv;\n"
                    "      shr.u32 sw, %s, 2; and.b32 sb, %s, 3; shl.b32 sb, sb, 3;\n"
                    "      cvt.u64.u32 r64, %s; cvt.u64.u32 c64, sw;\n"
                    "      mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                    "      shl.b64 goff, goff, 2; add.u64 ga, d%u, goff;\n"
                    "      ld.%s.b32 wv, [ga]; shr.u32 wv, wv, sb; st.shared.s8 [a], wv; }\n",
                    trans ? "tr" : "tc", trans ? "tr" : "tc", trans ? "tc" : "tr", src_l, sp);
        } else {
            fprintf(p->f,
                    "    { .reg .u64 r64, c64; cvt.u64.u32 r64, %s; cvt.u64.u32 c64, %s;\n"
                    "      mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                    "      mul.lo.u64 goff, goff, %u; add.u64 ga, d%u, goff;\n",
                    trans ? "tc" : "tr", trans ? "tr" : "tc", esz, src_l);
            if (esz == 1) fprintf(p->f, "      { .reg .b32 bv; ld.%s.s8 bv, [ga]; st.shared.s8 [a], bv; } }\n", sp);
            else if (esz == 2) fprintf(p->f, "      { .reg .b16 hv; ld.%s.b16 hv, [ga]; st.shared.b16 [a], hv; } }\n", sp);
            else fprintf(p->f, "      { .reg .b32 fv; ld.%s.b32 fv, [ga]; st.shared.b32 [a], fv; } }\n", sp);
        }
        fputs("    add.u32 idx, idx, 32; bra $tll;\n"
              "$tld: bar.warp.sync 0xffffffff; }\n", p->f);
        return true;
    }
    case KG_TILE_STORE:
    case KG_TILE_STORE_BOUNDS: {
        TypeId tt = ops[0].type;
        TypeId et = type_elem(p->c, tt);
        unsigned rows = type_tile_rows(p->c, tt), cols = type_tile_cols(p->c, tt);
        unsigned cnt = rows * cols, esz = et == TY_I8 ? 1u : et == TY_F16 ? 2u : 4u;
        bool bounded = rv.op == KG_TILE_STORE_BOUNDS;
        if (!slice_operand(p, ops[1])) return false;
        unsigned tv_l = 0, dp_l = ops[1].place.base;
        const char *sp = place_space(p, dp_l);
        if (!ptx_bare_tile_op(p, ops[0], &tv_l)) return false;
        if (!operand(p, ops[2], tmp0) || !operand(p, ops[3], tmp1)) return false;
        fprintf(p->f,
                "  { .reg .u32 lane, wid, idx, tr, tc; .reg .u64 base, off, a, goff, ga, voff, vstr;\n"
                "    .reg .pred lp;\n"
                "    mov.b64 voff, d%u; mov.b64 vstr, d%u;\n",
                tmp0, tmp1);
        if (bounded) {
            fputs("    .reg .u64 vvr, vvc; .reg .pred ib1, ib2;\n", p->f);
            if (!operand(p, ops[4], tmp0) || !operand(p, ops[5], tmp1)) return false;
            fprintf(p->f, "    mov.b64 vvr, d%u; mov.b64 vvc, d%u;\n", tmp0, tmp1);
        }
        /* Whole-rectangle overflow + slice-bounds precondition before any lane stores to memory. */
        if (bounded || !ptx_tile_bounds_safe(p, dp_l, ops[2], ops[3], rows, cols)) {
            fprintf(p->f,
                    "    { .reg .u64 ar, ac, rlast, clast, rspan, rhi, loff, lidx;\n"
                    "      .reg .pred empty, ov1, ov2, ov3, oob;\n"
                    "      mov.u64 ar, %u; mov.u64 ac, %u;\n", rows, cols);
            if (bounded)
                fputs("      min.u64 ar, ar, vvr; min.u64 ac, ac, vvc;\n", p->f);
            fprintf(p->f,
                    "      setp.eq.u64 empty, ar, 0; @empty bra $tbok;\n"
                    "      setp.eq.u64 empty, ac, 0; @empty bra $tbok;\n"
                    "      sub.u64 rlast, ar, 1; sub.u64 clast, ac, 1;\n"
                    "      mul.hi.u64 rhi, rlast, vstr; setp.ne.u64 ov1, rhi, 0;\n"
                    "      mul.lo.u64 rspan, rlast, vstr;\n"
                    "      add.u64 loff, rspan, clast; setp.lt.u64 ov2, loff, rspan;\n"
                    "      add.u64 lidx, voff, loff; setp.lt.u64 ov3, lidx, voff;\n"
                    "      setp.ge.u64 oob, lidx, len%u;\n"
                    "      or.pred oob, oob, ov1; or.pred oob, oob, ov2; or.pred oob, oob, ov3;\n"
                    "      @oob bra bounds_error;\n$tbok: }\n", dp_l);
        }
        if (ptx_reg_tile(p, tt)) {
            unsigned nregs = cols == 8 ? 4u : 8u;
            fputs("    { .reg .u32 lane, gid, tid4, r0, r1, c0, c1;\n"
                  "      mov.u32 lane, %laneid; shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n"
                  "      add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n", p->f);
            for (unsigned pi = 0; pi < nregs; pi += 4) {
                unsigned nj = (pi / 4) * 8u;
                fprintf(p->f, "      shl.b32 c0, tid4, 1; add.u32 c0, c0, %u; add.u32 c1, c0, 1;\n", nj);
                const char *rs[4] = { "r0", "r0", "r1", "r1" };
                const char *cs[4] = { "c0", "c1", "c0", "c1" };
                for (unsigned e = 0; e < 4; e++) {
                    if (bounded) {
                        fprintf(p->f,
                                "      { .reg .u64 r64, c64; cvt.u64.u32 r64, %s; cvt.u64.u32 c64, %s;\n"
                                "        setp.lt.u64 ib1, r64, vvr; setp.lt.u64 ib2, c64, vvc; and.pred ib1, ib1, ib2;\n"
                                "        @!ib1 bra $rs%u_%u;\n"
                                "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                "        mul.lo.u64 goff, goff, 4; add.u64 ga, d%u, goff; st.%s.b32 [ga], tr%u_%u;\n"
                                "      $rs%u_%u: }\n",
                                rs[e], cs[e], pi, e, dp_l, sp, tv_l, pi + e, pi, e);
                    } else if (!strcmp(sp, "shared")) {
                        fprintf(p->f,
                                "      { .reg .u32 vs32, vo32, sb32, sa32;\n"
                                "        cvt.u32.u64 vs32, vstr; cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                                "        mad.lo.u32 sa32, %s, vs32, %s; add.u32 sa32, sa32, vo32;\n"
                                "        mad.lo.u32 sa32, sa32, 4, sb32; st.shared.b32 [sa32], tr%u_%u; }\n",
                                dp_l, rs[e], cs[e], tv_l, pi + e);
                    } else {
                        fprintf(p->f,
                                "      { .reg .u64 r64, c64; cvt.u64.u32 r64, %s; cvt.u64.u32 c64, %s;\n"
                                "        mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                                "        mul.lo.u64 goff, goff, 4; add.u64 ga, d%u, goff; st.%s.b32 [ga], tr%u_%u; }\n",
                                rs[e], cs[e], dp_l, sp, tv_l, pi + e);
                    }
                }
            }
            if (!strcmp(sp, "shared"))
                fputs("      bar.warp.sync 0xffffffff;\n", p->f);
            fputs("    } }\n", p->f);
            return true;
        }
        fprintf(p->f,
                "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                "    mov.u64 base, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 base, base, off;\n"
                "    mov.u32 idx, lane;\n"
                "$tsl: setp.ge.u32 lp, idx, %u; @lp bra $tsd;\n"
                "    shr.u32 tr, idx, %u; and.b32 tc, idx, %u;\n"
                "    mul.wide.u32 off, idx, %u; add.u64 a, base, off;\n"
                "    { .reg .u64 r64, c64; cvt.u64.u32 r64, tr; cvt.u64.u32 c64, tc;\n",
                p->site, ptx_tile_slot(p, tv_l), cnt * esz, cnt, ptx_log2_pow2(cols), cols - 1u, esz);
        if (bounded)
            fputs("      setp.lt.u64 ib1, r64, vvr; setp.lt.u64 ib2, c64, vvc; and.pred ib1, ib1, ib2;\n"
                  "      @!ib1 bra $tsnx;\n", p->f);
        fprintf(p->f,
                "      mad.lo.u64 goff, r64, vstr, c64; add.u64 goff, goff, voff;\n"
                "      mul.lo.u64 goff, goff, %u; add.u64 ga, d%u, goff;\n",
                esz, dp_l);
        if (esz == 1) fprintf(p->f, "      { .reg .b32 bv; ld.shared.s8 bv, [a]; st.%s.s8 [ga], bv; }\n", sp);
        else if (esz == 2) fprintf(p->f, "      { .reg .b16 hv; ld.shared.b16 hv, [a]; st.%s.b16 [ga], hv; }\n", sp);
        else fprintf(p->f, "      { .reg .b32 fv; ld.shared.b32 fv, [a]; st.%s.b32 [ga], fv; }\n", sp);
        fputs("$tsnx: }\n    add.u32 idx, idx, 32; bra $tsl;\n"
              "$tsd: bar.warp.sync 0xffffffff; }\n", p->f);
        return true;
    }
    case KG_TILE_MMA: {
        if (!ptx_bare_tile_place(p, s->place, &dst_l)) return false;
        TypeId ta = ops[0].type, tc = rv.type;
        TypeId ea = type_elem(p->c, ta);
        unsigned m = type_tile_rows(p->c, tc), n = type_tile_cols(p->c, tc), k = type_tile_cols(p->c, ta);
        unsigned la = 0, lb = 0, lc = 0;
        if (!ptx_bare_tile_op(p, ops[0], &la) || !ptx_bare_tile_op(p, ops[1], &lb) || !ptx_bare_tile_op(p, ops[2], &lc))
            return false;
        if (ea == TY_I8 && m == 16 && (k == 16 || k == 32) && ptx_reg_tile(p, tc)) {
            /* Hardware INT8 Tensor Core mma.sync.aligned.m16n8k16/k32 with register-resident accumulator */
            bool a_reg = ptx_tile_reg_kind(p, la) == PTX_TREG_A;
            bool b_reg = ptx_tile_reg_kind(p, lb) == PTX_TREG_B;
            if (a_reg && b_reg) {
                unsigned nk = k == 32 ? 2u : 1u;
                for (unsigned nj = 0, pi = 0, pan = 0; nj < n; nj += 8, pi += 4, pan++) {
                    if (k == 32) {
                        fprintf(p->f,
                                "  mma.sync.aligned.m16n8k32.row.col.s32.s8.s8.s32 "
                                "{tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u}, "
                                "{tr%u_0, tr%u_1, tr%u_2, tr%u_3}, "
                                "{tr%u_%u, tr%u_%u}, "
                                "{tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u};\n",
                                dst_l, pi, dst_l, pi + 1, dst_l, pi + 2, dst_l, pi + 3,
                                la, la, la, la,
                                lb, pan * nk, lb, pan * nk + 1,
                                lc, pi, lc, pi + 1, lc, pi + 2, lc, pi + 3);
                    } else {
                        fprintf(p->f,
                                "  mma.sync.aligned.m16n8k16.row.col.s32.s8.s8.s32 "
                                "{tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u}, "
                                "{tr%u_0, tr%u_1}, "
                                "{tr%u_%u}, "
                                "{tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u};\n",
                                dst_l, pi, dst_l, pi + 1, dst_l, pi + 2, dst_l, pi + 3,
                                la, la,
                                lb, pan,
                                lc, pi, lc, pi + 1, lc, pi + 2, lc, pi + 3);
                    }
                }
            } else {
                fprintf(p->f,
                        "  { .reg .u32 lane, wid, gid, tid4, r0, r1;\n"
                        "    .reg .u64 ba, bb, off, pa, pb;\n"
                        "    .reg .b32 a0, a1, a2, a3, b0, b1;\n"
                        "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                        "    shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n"
                        "    add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n");
                if (a_reg) {
                    fprintf(p->f, "    mov.b32 a0, tr%u_0; mov.b32 a1, tr%u_1;\n", la, la);
                    if (k == 32) fprintf(p->f, "    mov.b32 a2, tr%u_2; mov.b32 a3, tr%u_3;\n", la, la);
                } else {
                    fprintf(p->f,
                            "    mov.u64 ba, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 ba, ba, off;\n"
                            "    { .reg .u32 kc; shl.b32 kc, tid4, 2;\n"
                            "      mul.wide.u32 off, r0, %u; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a0, [pa];\n"
                            "      mul.wide.u32 off, r1, %u; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a1, [pa];\n",
                            p->site, ptx_tile_slot(p, la), m * k, k, k);
                    if (k == 32) {
                        fputs("      mul.wide.u32 off, r0, 32; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a2, [pa+16];\n"
                              "      mul.wide.u32 off, r1, 32; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a3, [pa+16];\n", p->f);
                    }
                    fputs("    }\n", p->f);
                }
                if (!b_reg) {
                    fprintf(p->f, "    mov.u64 bb, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bb, bb, off;\n",
                            p->site, ptx_tile_slot(p, lb), k * n);
                }
                unsigned nk = k == 32 ? 2u : 1u;
                for (unsigned nj = 0, pi = 0, pan = 0; nj < n; nj += 8, pi += 4, pan++) {
                    if (b_reg) {
                        fprintf(p->f, "    mov.b32 b0, tr%u_%u;\n", lb, pan * nk);
                        if (k == 32) fprintf(p->f, "    mov.b32 b1, tr%u_%u;\n", lb, pan * nk + 1);
                    } else {
                        fprintf(p->f,
                                "    { .reg .u32 kc, bn, t0, t1, t2, t3; shl.b32 kc, tid4, 2; add.u32 bn, gid, %u;\n"
                                "      mul.wide.u32 off, kc, %u; add.u64 pb, bb, off; cvt.u64.u32 off, bn; add.u64 pb, pb, off;\n"
                                "      ld.shared.u8 t0, [pb+0]; ld.shared.u8 t1, [pb+%u]; ld.shared.u8 t2, [pb+%u]; ld.shared.u8 t3, [pb+%u];\n"
                                "      shl.b32 t1, t1, 8; shl.b32 t2, t2, 16; shl.b32 t3, t3, 24; or.b32 b0, t0, t1; or.b32 t2, t2, t3; or.b32 b0, b0, t2;\n",
                                nj, n, n, 2u * n, 3u * n);
                        if (k == 32) {
                            fprintf(p->f,
                                    "      add.u64 pb, pb, %u;\n"
                                    "      ld.shared.u8 t0, [pb+0]; ld.shared.u8 t1, [pb+%u]; ld.shared.u8 t2, [pb+%u]; ld.shared.u8 t3, [pb+%u];\n"
                                    "      shl.b32 t1, t1, 8; shl.b32 t2, t2, 16; shl.b32 t3, t3, 24; or.b32 b1, t0, t1; or.b32 t2, t2, t3; or.b32 b1, b1, t2;\n",
                                    16u * n, n, 2u * n, 3u * n);
                        }
                        fputs("    }\n", p->f);
                    }
                    if (k == 32) {
                        fprintf(p->f,
                                "    mma.sync.aligned.m16n8k32.row.col.s32.s8.s8.s32 {tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u}, {a0, a1, a2, a3}, {b0, b1}, {tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u};\n",
                                dst_l, pi, dst_l, pi + 1, dst_l, pi + 2, dst_l, pi + 3,
                                lc, pi, lc, pi + 1, lc, pi + 2, lc, pi + 3);
                    } else {
                        fprintf(p->f,
                                "    mma.sync.aligned.m16n8k16.row.col.s32.s8.s8.s32 {tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u}, {a0, a1}, {b0}, {tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u};\n",
                                dst_l, pi, dst_l, pi + 1, dst_l, pi + 2, dst_l, pi + 3,
                                lc, pi, lc, pi + 1, lc, pi + 2, lc, pi + 3);
                    }
                }
                fputs("  }\n", p->f);
            }
        } else if (ea == TY_F16 && m == 16 && k == 16 && ptx_reg_tile(p, tc)) {
            /* Hardware FP16 Tensor Core mma.sync.aligned.m16n8k16 with register-resident accumulator */
            bool a_reg = ptx_tile_reg_kind(p, la) == PTX_TREG_A;
            bool b_reg = ptx_tile_reg_kind(p, lb) == PTX_TREG_B;
            if (a_reg && b_reg) {
                for (unsigned nj = 0, pi = 0, pan = 0; nj < n; nj += 8, pi += 4, pan++) {
                    fprintf(p->f,
                            "  mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32 "
                            "{tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u}, "
                            "{tr%u_0, tr%u_1, tr%u_2, tr%u_3}, "
                            "{tr%u_%u, tr%u_%u}, "
                            "{tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u};\n",
                            dst_l, pi, dst_l, pi + 1, dst_l, pi + 2, dst_l, pi + 3,
                            la, la, la, la,
                            lb, pan * 2u, lb, pan * 2u + 1,
                            lc, pi, lc, pi + 1, lc, pi + 2, lc, pi + 3);
                }
            } else {
                fprintf(p->f,
                        "  { .reg .u32 lane, wid, gid, tid4, r0, r1;\n"
                        "    .reg .u64 ba, bb, off, pa, pb;\n"
                        "    .reg .b32 a0, a1, a2, a3, b0, b1; .reg .b16 h0, h1;\n"
                        "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                        "    shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n"
                        "    add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n");
                if (a_reg) {
                    fprintf(p->f, "    mov.b32 a0, tr%u_0; mov.b32 a1, tr%u_1; mov.b32 a2, tr%u_2; mov.b32 a3, tr%u_3;\n", la, la, la, la);
                } else {
                    fprintf(p->f,
                            "    mov.u64 ba, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 ba, ba, off;\n"
                            "    { .reg .u32 kc; shl.b32 kc, tid4, 2;\n"
                            "      mul.wide.u32 off, r0, 32; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a0, [pa]; ld.shared.b32 a2, [pa+16];\n"
                            "      mul.wide.u32 off, r1, 32; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a1, [pa]; ld.shared.b32 a3, [pa+16]; }\n",
                            p->site, ptx_tile_slot(p, la), m * k * 2u);
                }
                if (!b_reg) {
                    fprintf(p->f, "    mov.u64 bb, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bb, bb, off;\n",
                            p->site, ptx_tile_slot(p, lb), k * n * 2u);
                }
                for (unsigned nj = 0, pi = 0, pan = 0; nj < n; nj += 8, pi += 4, pan++) {
                    if (b_reg) {
                        fprintf(p->f, "    mov.b32 b0, tr%u_%u; mov.b32 b1, tr%u_%u;\n", lb, pan * 2u, lb, pan * 2u + 1);
                    } else {
                        fprintf(p->f,
                                "    { .reg .u32 kc0, bn; shl.b32 kc0, tid4, 1; add.u32 bn, gid, %u;\n"
                                "      mul.wide.u32 off, kc0, %u; add.u64 pb, bb, off; mul.wide.u32 off, bn, 2; add.u64 pb, pb, off;\n"
                                "      ld.shared.b16 h0, [pb+0]; ld.shared.b16 h1, [pb+%u]; mov.b32 b0, {h0, h1};\n"
                                "      add.u64 pb, pb, %u; ld.shared.b16 h0, [pb+0]; ld.shared.b16 h1, [pb+%u]; mov.b32 b1, {h0, h1}; }\n",
                                nj, n * 2u, n * 2u, 16u * n, n * 2u);
                    }
                    fprintf(p->f,
                            "    mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32 {tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u}, {a0, a1, a2, a3}, {b0, b1}, {tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u};\n",
                            dst_l, pi, dst_l, pi + 1, dst_l, pi + 2, dst_l, pi + 3,
                            lc, pi, lc, pi + 1, lc, pi + 2, lc, pi + 3);
                }
                fputs("  }\n", p->f);
            }
        } else if (ea == TY_F16 && m == 16 && ptx_reg_tile(p, tc)) {
            /* Hardware FP16 Tensor Core mma.sync.aligned.m16n8k8 with register-resident accumulator */
            fprintf(p->f,
                    "  { .reg .u32 lane, wid, gid, tid4, r0, r1;\n"
                    "    .reg .u64 ba, bb, off, pa, pb;\n"
                    "    .reg .b32 a0, a1, b0; .reg .b16 h0, h1;\n"
                    "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                    "    shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n"
                    "    mov.u64 ba, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 ba, ba, off;\n"
                    "    mov.u64 bb, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bb, bb, off;\n"
                    "    add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n",
                    p->site, ptx_tile_slot(p, la), m * k * 2u, p->site, ptx_tile_slot(p, lb), k * n * 2u);
            for (unsigned nj = 0, pi = 0; nj < n; nj += 8, pi += 4) {
                for (unsigned kk = 0; kk < k; kk += 8) {
                    unsigned src_c = (kk == 0) ? lc : dst_l;
                    fprintf(p->f,
                            "    { .reg .u32 kc0, kc1, bn; shl.b32 kc0, tid4, 1; add.u32 kc0, kc0, %u; add.u32 kc1, kc0, 1; add.u32 bn, gid, %u;\n"
                            "      mul.wide.u32 off, r0, %u; add.u64 pa, ba, off; mul.wide.u32 off, kc0, 2; add.u64 pa, pa, off; ld.shared.b32 a0, [pa];\n"
                            "      mul.wide.u32 off, r1, %u; add.u64 pa, ba, off; mul.wide.u32 off, kc0, 2; add.u64 pa, pa, off; ld.shared.b32 a1, [pa];\n"
                            "      mul.wide.u32 off, kc0, %u; add.u64 pb, bb, off; mul.wide.u32 off, bn, 2; add.u64 pb, pb, off; ld.shared.b16 h0, [pb];\n"
                            "      mul.wide.u32 off, kc1, %u; add.u64 pb, bb, off; mul.wide.u32 off, bn, 2; add.u64 pb, pb, off; ld.shared.b16 h1, [pb];\n"
                            "      mov.b32 b0, {h0, h1};\n"
                            "      mma.sync.aligned.m16n8k8.row.col.f32.f16.f16.f32 {tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u}, {a0, a1}, {b0}, {tr%u_%u, tr%u_%u, tr%u_%u, tr%u_%u}; }\n",
                            kk, nj, k * 2u, k * 2u, n * 2u, n * 2u,
                            dst_l, pi, dst_l, pi + 1, dst_l, pi + 2, dst_l, pi + 3,
                            src_c, pi, src_c, pi + 1, src_c, pi + 2, src_c, pi + 3);
                }
            }
            fputs("  }\n", p->f);
        } else if (ea == TY_I8 && m == 16 && (k == 16 || k == 32)) {
            /* Hardware INT8 Tensor Core mma.sync.aligned.m16n8k16/k32.row.col.s32.s8.s8.s32 */
            fprintf(p->f,
                    "  { .reg .u32 lane, wid, gid, tid4, r0, r1, c0, c1;\n"
                    "    .reg .u64 ba, bb, bc, bd, off, pa, pb, pc, pd;\n"
                    "    .reg .b32 a0, a1, a2, a3, b0, b1; .reg .s32 i0, i1, i2, i3;\n"
                    "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                    "    shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n"
                    "    mov.u64 ba, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 ba, ba, off;\n"
                    "    mov.u64 bb, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bb, bb, off;\n"
                    "    mov.u64 bc, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bc, bc, off;\n"
                    "    mov.u64 bd, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bd, bd, off;\n"
                    "    add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n"
                    "    { .reg .u32 kc; shl.b32 kc, tid4, 2;\n"
                    "      mul.wide.u32 off, r0, %u; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a0, [pa];\n"
                    "      mul.wide.u32 off, r1, %u; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a1, [pa];\n",
                    p->site, ptx_tile_slot(p, la), m * k, p->site, ptx_tile_slot(p, lb), k * n,
                    p->site, ptx_tile_slot(p, lc), m * n * 4u, p->site, ptx_tile_slot(p, dst_l), m * n * 4u,
                    k, k);
            if (k == 32) {
                fprintf(p->f,
                        "      mul.wide.u32 off, r0, 32; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a2, [pa+16];\n"
                        "      mul.wide.u32 off, r1, 32; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a3, [pa+16];\n");
            }
            fputs("    }\n", p->f);
            for (unsigned nj = 0; nj < n; nj += 8) {
                fprintf(p->f,
                        "    shl.b32 c0, tid4, 1; add.u32 c0, c0, %u; add.u32 c1, c0, 1;\n"
                        "    mul.wide.u32 off, r0, %u; add.u64 pc, bc, off; mul.wide.u32 off, c0, 4; add.u64 pc, pc, off; ld.shared.s32 i0, [pc];\n"
                        "    mul.wide.u32 off, r0, %u; add.u64 pc, bc, off; mul.wide.u32 off, c1, 4; add.u64 pc, pc, off; ld.shared.s32 i1, [pc];\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pc, bc, off; mul.wide.u32 off, c0, 4; add.u64 pc, pc, off; ld.shared.s32 i2, [pc];\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pc, bc, off; mul.wide.u32 off, c1, 4; add.u64 pc, pc, off; ld.shared.s32 i3, [pc];\n"
                        "    { .reg .u32 kc, bn, t0, t1, t2, t3; shl.b32 kc, tid4, 2; add.u32 bn, gid, %u;\n"
                        "      mul.wide.u32 off, kc, %u; add.u64 pb, bb, off; cvt.u64.u32 off, bn; add.u64 pb, pb, off;\n"
                        "      ld.shared.u8 t0, [pb+0]; ld.shared.u8 t1, [pb+%u]; ld.shared.u8 t2, [pb+%u]; ld.shared.u8 t3, [pb+%u];\n"
                        "      shl.b32 t1, t1, 8; shl.b32 t2, t2, 16; shl.b32 t3, t3, 24; or.b32 b0, t0, t1; or.b32 t2, t2, t3; or.b32 b0, b0, t2;\n",
                        nj, n * 4u, n * 4u, n * 4u, n * 4u, nj, n, n, 2u * n, 3u * n);
                if (k == 32) {
                    fprintf(p->f,
                            "      add.u64 pb, pb, %u;\n"
                            "      ld.shared.u8 t0, [pb+0]; ld.shared.u8 t1, [pb+%u]; ld.shared.u8 t2, [pb+%u]; ld.shared.u8 t3, [pb+%u];\n"
                            "      shl.b32 t1, t1, 8; shl.b32 t2, t2, 16; shl.b32 t3, t3, 24; or.b32 b1, t0, t1; or.b32 t2, t2, t3; or.b32 b1, b1, t2;\n"
                            "      mma.sync.aligned.m16n8k32.row.col.s32.s8.s8.s32 {i0, i1, i2, i3}, {a0, a1, a2, a3}, {b0, b1}, {i0, i1, i2, i3}; }\n",
                            16u * n, n, 2u * n, 3u * n);
                } else {
                    fputs("      mma.sync.aligned.m16n8k16.row.col.s32.s8.s8.s32 {i0, i1, i2, i3}, {a0, a1}, {b0}, {i0, i1, i2, i3}; }\n", p->f);
                }
                fprintf(p->f,
                        "    mul.wide.u32 off, r0, %u; add.u64 pd, bd, off; mul.wide.u32 off, c0, 4; add.u64 pd, pd, off; st.shared.s32 [pd], i0;\n"
                        "    mul.wide.u32 off, r0, %u; add.u64 pd, bd, off; mul.wide.u32 off, c1, 4; add.u64 pd, pd, off; st.shared.s32 [pd], i1;\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pd, bd, off; mul.wide.u32 off, c0, 4; add.u64 pd, pd, off; st.shared.s32 [pd], i2;\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pd, bd, off; mul.wide.u32 off, c1, 4; add.u64 pd, pd, off; st.shared.s32 [pd], i3;\n",
                        n * 4u, n * 4u, n * 4u, n * 4u);
            }
            fputs("    bar.warp.sync 0xffffffff; }\n", p->f);
        } else if (ea == TY_F16 && m == 16 && k == 16) {
            /* Hardware FP16 Tensor Core mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32 */
            fprintf(p->f,
                    "  { .reg .u32 lane, wid, gid, tid4, r0, r1, c0, c1;\n"
                    "    .reg .u64 ba, bb, bc, bd, off, pa, pb, pc, pd;\n"
                    "    .reg .b32 a0, a1, a2, a3, b0, b1; .reg .f32 f0, f1, f2, f3;\n"
                    "    .reg .b16 h0, h1;\n"
                    "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                    "    shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n"
                    "    mov.u64 ba, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 ba, ba, off;\n"
                    "    mov.u64 bb, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bb, bb, off;\n"
                    "    mov.u64 bc, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bc, bc, off;\n"
                    "    mov.u64 bd, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bd, bd, off;\n"
                    "    add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n"
                    "    { .reg .u32 kc; shl.b32 kc, tid4, 2;\n"
                    "      mul.wide.u32 off, r0, 32; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a0, [pa]; ld.shared.b32 a2, [pa+16];\n"
                    "      mul.wide.u32 off, r1, 32; add.u64 pa, ba, off; cvt.u64.u32 off, kc; add.u64 pa, pa, off; ld.shared.b32 a1, [pa]; ld.shared.b32 a3, [pa+16]; }\n",
                    p->site, ptx_tile_slot(p, la), m * k * 2u, p->site, ptx_tile_slot(p, lb), k * n * 2u,
                    p->site, ptx_tile_slot(p, lc), m * n * 4u, p->site, ptx_tile_slot(p, dst_l), m * n * 4u);
            for (unsigned nj = 0; nj < n; nj += 8) {
                fprintf(p->f,
                        "    shl.b32 c0, tid4, 1; add.u32 c0, c0, %u; add.u32 c1, c0, 1;\n"
                        "    mul.wide.u32 off, r0, %u; add.u64 pc, bc, off; mul.wide.u32 off, c0, 4; add.u64 pc, pc, off; ld.shared.f32 f0, [pc];\n"
                        "    mul.wide.u32 off, r0, %u; add.u64 pc, bc, off; mul.wide.u32 off, c1, 4; add.u64 pc, pc, off; ld.shared.f32 f1, [pc];\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pc, bc, off; mul.wide.u32 off, c0, 4; add.u64 pc, pc, off; ld.shared.f32 f2, [pc];\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pc, bc, off; mul.wide.u32 off, c1, 4; add.u64 pc, pc, off; ld.shared.f32 f3, [pc];\n"
                        "    { .reg .u32 kc0, bn; shl.b32 kc0, tid4, 1; add.u32 bn, gid, %u;\n"
                        "      mul.wide.u32 off, kc0, %u; add.u64 pb, bb, off; mul.wide.u32 off, bn, 2; add.u64 pb, pb, off;\n"
                        "      ld.shared.b16 h0, [pb+0]; ld.shared.b16 h1, [pb+%u]; mov.b32 b0, {h0, h1};\n"
                        "      add.u64 pb, pb, %u; ld.shared.b16 h0, [pb+0]; ld.shared.b16 h1, [pb+%u]; mov.b32 b1, {h0, h1};\n"
                        "      mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32 {f0, f1, f2, f3}, {a0, a1, a2, a3}, {b0, b1}, {f0, f1, f2, f3}; }\n"
                        "    mul.wide.u32 off, r0, %u; add.u64 pd, bd, off; mul.wide.u32 off, c0, 4; add.u64 pd, pd, off; st.shared.f32 [pd], f0;\n"
                        "    mul.wide.u32 off, r0, %u; add.u64 pd, bd, off; mul.wide.u32 off, c1, 4; add.u64 pd, pd, off; st.shared.f32 [pd], f1;\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pd, bd, off; mul.wide.u32 off, c0, 4; add.u64 pd, pd, off; st.shared.f32 [pd], f2;\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pd, bd, off; mul.wide.u32 off, c1, 4; add.u64 pd, pd, off; st.shared.f32 [pd], f3;\n",
                        nj, n * 4u, n * 4u, n * 4u, n * 4u, nj, n * 2u, n * 2u, 16u * n, n * 2u,
                        n * 4u, n * 4u, n * 4u, n * 4u);
            }
            fputs("    bar.warp.sync 0xffffffff; }\n", p->f);
        } else if (ea == TY_F16 && m == 16) {
            /* Hardware Tensor Core mma.sync.aligned.m16n8k8.row.col.f32.f16.f16.f32 */
            fprintf(p->f,
                    "  { .reg .u32 lane, wid, gid, tid4, r0, r1, c0, c1;\n"
                    "    .reg .u64 ba, bb, bc, bd, off, pa, pb, pc, pd;\n"
                    "    .reg .b32 a0, a1, b0; .reg .f32 f0, f1, f2, f3;\n"
                    "    .reg .b16 h0, h1;\n"
                    "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                    "    shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n"
                    "    mov.u64 ba, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 ba, ba, off;\n"
                    "    mov.u64 bb, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bb, bb, off;\n"
                    "    mov.u64 bc, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bc, bc, off;\n"
                    "    mov.u64 bd, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bd, bd, off;\n",
                    p->site, ptx_tile_slot(p, la), m * k * 2u, p->site, ptx_tile_slot(p, lb), k * n * 2u,
                    p->site, ptx_tile_slot(p, lc), m * n * 4u, p->site, ptx_tile_slot(p, dst_l), m * n * 4u);
            for (unsigned nj = 0; nj < n; nj += 8) {
                fprintf(p->f,
                        "    add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n"
                        "    shl.b32 c0, tid4, 1; add.u32 c0, c0, %u; add.u32 c1, c0, 1;\n"
                        "    mul.wide.u32 off, r0, %u; add.u64 pc, bc, off; mul.wide.u32 off, c0, 4; add.u64 pc, pc, off; ld.shared.f32 f0, [pc];\n"
                        "    mul.wide.u32 off, r0, %u; add.u64 pc, bc, off; mul.wide.u32 off, c1, 4; add.u64 pc, pc, off; ld.shared.f32 f1, [pc];\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pc, bc, off; mul.wide.u32 off, c0, 4; add.u64 pc, pc, off; ld.shared.f32 f2, [pc];\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pc, bc, off; mul.wide.u32 off, c1, 4; add.u64 pc, pc, off; ld.shared.f32 f3, [pc];\n",
                        nj, n * 4u, n * 4u, n * 4u, n * 4u);
                for (unsigned kk = 0; kk < k; kk += 8) {
                    fprintf(p->f,
                            "    { .reg .u32 kc0, kc1, bn; shl.b32 kc0, tid4, 1; add.u32 kc0, kc0, %u; add.u32 kc1, kc0, 1; add.u32 bn, gid, %u;\n"
                            "      mul.wide.u32 off, r0, %u; add.u64 pa, ba, off; mul.wide.u32 off, kc0, 2; add.u64 pa, pa, off; ld.shared.b16 h0, [pa];\n"
                            "      mul.wide.u32 off, r0, %u; add.u64 pa, ba, off; mul.wide.u32 off, kc1, 2; add.u64 pa, pa, off; ld.shared.b16 h1, [pa];\n"
                            "      mov.b32 a0, {h0, h1};\n"
                            "      mul.wide.u32 off, r1, %u; add.u64 pa, ba, off; mul.wide.u32 off, kc0, 2; add.u64 pa, pa, off; ld.shared.b16 h0, [pa];\n"
                            "      mul.wide.u32 off, r1, %u; add.u64 pa, ba, off; mul.wide.u32 off, kc1, 2; add.u64 pa, pa, off; ld.shared.b16 h1, [pa];\n"
                            "      mov.b32 a1, {h0, h1};\n"
                            "      mul.wide.u32 off, kc0, %u; add.u64 pb, bb, off; mul.wide.u32 off, bn, 2; add.u64 pb, pb, off; ld.shared.b16 h0, [pb];\n"
                            "      mul.wide.u32 off, kc1, %u; add.u64 pb, bb, off; mul.wide.u32 off, bn, 2; add.u64 pb, pb, off; ld.shared.b16 h1, [pb];\n"
                            "      mov.b32 b0, {h0, h1};\n"
                            "      mma.sync.aligned.m16n8k8.row.col.f32.f16.f16.f32 {f0, f1, f2, f3}, {a0, a1}, {b0}, {f0, f1, f2, f3}; }\n",
                            kk, nj, k * 2u, k * 2u, k * 2u, k * 2u, n * 2u, n * 2u);
                }
                fprintf(p->f,
                        "    mul.wide.u32 off, r0, %u; add.u64 pd, bd, off; mul.wide.u32 off, c0, 4; add.u64 pd, pd, off; st.shared.f32 [pd], f0;\n"
                        "    mul.wide.u32 off, r0, %u; add.u64 pd, bd, off; mul.wide.u32 off, c1, 4; add.u64 pd, pd, off; st.shared.f32 [pd], f1;\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pd, bd, off; mul.wide.u32 off, c0, 4; add.u64 pd, pd, off; st.shared.f32 [pd], f2;\n"
                        "    mul.wide.u32 off, r1, %u; add.u64 pd, bd, off; mul.wide.u32 off, c1, 4; add.u64 pd, pd, off; st.shared.f32 [pd], f3;\n",
                        n * 4u, n * 4u, n * 4u, n * 4u);
            }
            fputs("    bar.warp.sync 0xffffffff; }\n", p->f);
        } else if (ea == TY_I8) {
            /* Warp-cooperative integer loop for non-16x{16,32} i8 tiles */
            fprintf(p->f,
                    "  { .reg .u32 lane, wid, idx, tr, tc, tk; .reg .u64 ba, bb, bc, bd, off, pa, pb, pc, pd;\n"
                    "    .reg .s32 acc, va, vb; .reg .pred lp, kp;\n"
                    "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                    "    mov.u64 ba, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 ba, ba, off;\n"
                    "    mov.u64 bb, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bb, bb, off;\n"
                    "    mov.u64 bc, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bc, bc, off;\n"
                    "    mov.u64 bd, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bd, bd, off;\n"
                    "    mov.u32 idx, lane;\n"
                    "$tml: setp.ge.u32 lp, idx, %u; @lp bra $tmd;\n"
                    "    div.u32 tr, idx, %u; rem.u32 tc, idx, %u;\n"
                    "    mul.wide.u32 off, idx, 4; add.u64 pc, bc, off; ld.shared.s32 acc, [pc];\n"
                    "    mov.u32 tk, 0;\n"
                    "$tmk: setp.ge.u32 kp, tk, %u; @kp bra $tmw;\n"
                    "    { .reg .u32 ia, ib; mad.lo.u32 ia, tr, %u, tk; mad.lo.u32 ib, tk, %u, tc;\n"
                    "      cvt.u64.u32 off, ia; add.u64 pa, ba, off; ld.shared.s8 va, [pa];\n"
                    "      cvt.u64.u32 off, ib; add.u64 pb, bb, off; ld.shared.s8 vb, [pb];\n"
                    "      mad.lo.s32 acc, va, vb, acc; }\n"
                    "    add.u32 tk, tk, 1; bra $tmk;\n"
                    "$tmw: mul.wide.u32 off, idx, 4; add.u64 pd, bd, off; st.shared.s32 [pd], acc;\n"
                    "    add.u32 idx, idx, 32; bra $tml;\n"
                    "$tmd: bar.warp.sync 0xffffffff; }\n",
                    p->site, ptx_tile_slot(p, la), m * k, p->site, ptx_tile_slot(p, lb), k * n,
                    p->site, ptx_tile_slot(p, lc), m * n * 4u, p->site, ptx_tile_slot(p, dst_l), m * n * 4u,
                    m * n, n, n, k, k, n);
        } else {
            /* Warp-cooperative FMA loop for f32*f32->f32 or M==8 */
            unsigned esz = ea == TY_F16 ? 2u : 4u;
            fprintf(p->f,
                    "  { .reg .u32 lane, wid, idx, tr, tc, tk; .reg .u64 ba, bb, bc, bd, off, pa, pb, pc, pd;\n"
                    "    .reg .f32 acc, va, vb; .reg .pred lp, kp;\n"
                    "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                    "    mov.u64 ba, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 ba, ba, off;\n"
                    "    mov.u64 bb, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bb, bb, off;\n"
                    "    mov.u64 bc, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bc, bc, off;\n"
                    "    mov.u64 bd, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bd, bd, off;\n"
                    "    mov.u32 idx, lane;\n"
                    "$tml: setp.ge.u32 lp, idx, %u; @lp bra $tmd;\n"
                    "    div.u32 tr, idx, %u; rem.u32 tc, idx, %u;\n"
                    "    mul.wide.u32 off, idx, 4; add.u64 pc, bc, off; ld.shared.f32 acc, [pc];\n"
                    "    mov.u32 tk, 0;\n"
                    "$tmk: setp.ge.u32 kp, tk, %u; @kp bra $tmw;\n"
                    "    { .reg .u32 ia, ib; mad.lo.u32 ia, tr, %u, tk; mad.lo.u32 ib, tk, %u, tc;\n"
                    "      mul.wide.u32 off, ia, %u; add.u64 pa, ba, off;\n"
                    "      mul.wide.u32 off, ib, %u; add.u64 pb, bb, off;\n",
                    p->site, ptx_tile_slot(p, la), m * k * esz, p->site, ptx_tile_slot(p, lb), k * n * esz,
                    p->site, ptx_tile_slot(p, lc), m * n * 4u, p->site, ptx_tile_slot(p, dst_l), m * n * 4u,
                    m * n, n, n, k, k, n, esz, esz);
            if (ea == TY_F16)
                fputs("      { .reg .b16 ha, hb; ld.shared.b16 ha, [pa]; ld.shared.b16 hb, [pb]; cvt.f32.f16 va, ha; cvt.f32.f16 vb, hb; }\n", p->f);
            else
                fputs("      ld.shared.f32 va, [pa]; ld.shared.f32 vb, [pb];\n", p->f);
            fputs("      fma.rn.f32 acc, va, vb, acc; }\n"
                  "    add.u32 tk, tk, 1; bra $tmk;\n"
                  "$tmw: mul.wide.u32 off, idx, 4; add.u64 pd, bd, off; st.shared.f32 [pd], acc;\n"
                  "    add.u32 idx, idx, 32; bra $tml;\n"
                  "$tmd: bar.warp.sync 0xffffffff; }\n", p->f);
        }
        return true;
    }
    case KG_TILE_ROW_MAX:
    case KG_TILE_ROW_SUM: {
        if (!ptx_bare_loc_array_place(p, s->place, &dst_l)) return false;
        TypeId tt = ops[0].type;
        unsigned rows = type_tile_rows(p->c, tt), cols = type_tile_cols(p->c, tt);
        unsigned tv_l = 0;
        if (!ptx_bare_tile_op(p, ops[0], &tv_l)) return false;
        if (ptx_reg_tile(p, tt)) {
            const char *op = rv.op == KG_TILE_ROW_MAX ? "max.f32" : "add.rn.f32";
            fprintf(p->f,
                    "  { .reg .f32 vt, vb, peer, r0v, r8v; .reg .u64 lb;\n"
                    "    %s vt, tr%u_0, tr%u_1; %s vb, tr%u_2, tr%u_3;\n",
                    op, tv_l, tv_l, op, tv_l, tv_l);
            if (cols == 16) {
                fprintf(p->f,
                        "    %s peer, tr%u_4, tr%u_5; %s vt, vt, peer;\n"
                        "    %s peer, tr%u_6, tr%u_7; %s vb, vb, peer;\n",
                        op, tv_l, tv_l, op, op, tv_l, tv_l, op);
            }
            fprintf(p->f,
                    "    shfl.sync.bfly.b32 peer, vt, 2, 31, 0xffffffff; %s vt, vt, peer;\n"
                    "    shfl.sync.bfly.b32 peer, vt, 1, 31, 0xffffffff; %s vt, vt, peer;\n"
                    "    shfl.sync.bfly.b32 peer, vb, 2, 31, 0xffffffff; %s vb, vb, peer;\n"
                    "    shfl.sync.bfly.b32 peer, vb, 1, 31, 0xffffffff; %s vb, vb, peer;\n"
                    "    mov.u64 lb, loc%u_%u;\n",
                    op, op, op, op, p->site, dst_l);
            for (unsigned r = 0; r < 8; r++) {
                fprintf(p->f,
                        "    shfl.sync.idx.b32 r0v, vt, %u, 31, 0xffffffff; st.local.f32 [lb+%u], r0v;\n"
                        "    shfl.sync.idx.b32 r8v, vb, %u, 31, 0xffffffff; st.local.f32 [lb+%u], r8v;\n",
                        r * 4u, r * 4u, r * 4u, (r + 8u) * 4u);
            }
            fputs("  }\n", p->f);
            return true;
        }
        fprintf(p->f,
                "  { .reg .u32 wid, tr, tc, i0; .reg .u64 base, lb, off, pa, pl; .reg .f32 acc, val; .reg .pred rp, cp;\n"
                "    shr.u32 wid, linear_tid, 5;\n"
                "    mov.u64 base, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 base, base, off;\n"
                "    mov.u64 lb, loc%u_%u; mov.u32 tr, 0;\n"
                "$trl: setp.ge.u32 rp, tr, %u; @rp bra $trd;\n",
                p->site, ptx_tile_slot(p, tv_l), rows * cols * 4u, p->site, dst_l, rows);
        if (rv.op == KG_TILE_ROW_MAX) {
            fprintf(p->f,
                    "    mul.lo.u32 i0, tr, %u; mul.wide.u32 off, i0, 4; add.u64 pa, base, off; ld.shared.f32 acc, [pa];\n"
                    "    mov.u32 tc, 1;\n"
                    "$tcl: setp.ge.u32 cp, tc, %u; @cp bra $tcw;\n"
                    "    add.u32 i0, i0, 1; mul.wide.u32 off, i0, 4; add.u64 pa, base, off; ld.shared.f32 val, [pa];\n"
                    "    max.f32 acc, acc, val; add.u32 tc, tc, 1; bra $tcl;\n",
                    cols, cols);
        } else {
            fprintf(p->f,
                    "    mov.f32 acc, 0f00000000; mov.u32 tc, 0;\n"
                    "$tcl: setp.ge.u32 cp, tc, %u; @cp bra $tcw;\n"
                    "    mad.lo.u32 i0, tr, %u, tc; mul.wide.u32 off, i0, 4; add.u64 pa, base, off; ld.shared.f32 val, [pa];\n"
                    "    add.rn.f32 acc, acc, val; add.u32 tc, tc, 1; bra $tcl;\n",
                    cols, cols);
        }
        fputs("$tcw: mul.wide.u32 off, tr, 4; add.u64 pl, lb, off; st.local.f32 [pl], acc;\n"
              "    add.u32 tr, tr, 1; bra $trl;\n$trd: }\n", p->f);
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
    case KG_TILE_MASK_CAUSAL:
    case KG_TILE_CAST_F32:
    case KG_TILE_CAST_F16: {
        if (!ptx_bare_tile_place(p, s->place, &dst_l)) return false;
        TypeId tt = ops[0].type;
        unsigned rows = type_tile_rows(p->c, tt), cols = type_tile_cols(p->c, tt);
        unsigned cnt = rows * cols;
        unsigned tv_l = 0, v_l = 0;
        if (!ptx_bare_tile_op(p, ops[0], &tv_l)) return false;
        if ((rv.op == KG_TILE_SUB_ROWS || rv.op == KG_TILE_MUL_ROWS || rv.op == KG_TILE_MUL_COLS) && !ptx_bare_loc_array_op(p, ops[1], &v_l))
            return false;
        if ((rv.op == KG_TILE_MUL_ROWS_SLICE || rv.op == KG_TILE_MUL_COLS_SLICE)) {
            if (!slice_operand(p, ops[1])) return false;
            v_l = ops[1].place.base;
        }
        if (rv.op == KG_TILE_ADD && !ptx_bare_tile_op(p, ops[1], &v_l))
            return false;
        if (ptx_reg_tile(p, tt)) {
            unsigned nregs = cols == 8 ? 4u : 8u;
            if (rv.op == KG_TILE_CAST_F32) {
                for (unsigned k = 0; k < nregs; k++)
                    fprintf(p->f, "  cvt.rn.f32.s32 tr%u_%u, tr%u_%u;\n", dst_l, k, tv_l, k);
                return true;
            }
            if (rv.op == KG_TILE_ADD) {
                for (unsigned k = 0; k < nregs; k++)
                    fprintf(p->f, "  add.rn.f32 tr%u_%u, tr%u_%u, tr%u_%u;\n", dst_l, k, tv_l, k, v_l, k);
                return true;
            }
            if (rv.op == KG_TILE_SCALE) {
                if (!operand(p, ops[1], tmp0)) return false;
                for (unsigned k = 0; k < nregs; k++)
                    fprintf(p->f, "  mul.rn.f32 tr%u_%u, tr%u_%u, r%u;\n", dst_l, k, tv_l, k, tmp0);
                return true;
            }
            if (rv.op == KG_TILE_EXP) {
                for (unsigned k = 0; k < nregs; k++)
                    fprintf(p->f, "  mul.rn.f32 tr%u_%u, tr%u_%u, 0f3fb8aa3b; ex2.approx.f32 tr%u_%u, tr%u_%u;\n",
                            dst_l, k, tv_l, k, dst_l, k, dst_l, k);
                return true;
            }
            if (rv.op == KG_TILE_SUB_ROWS || rv.op == KG_TILE_MUL_ROWS) {
                const char *op = rv.op == KG_TILE_SUB_ROWS ? "sub.rn.f32" : "mul.rn.f32";
                fprintf(p->f,
                        "  { .reg .u32 lane, gid; .reg .u64 pl, off; .reg .f32 r0v, r1v;\n"
                        "    mov.u32 lane, %%laneid; shr.u32 gid, lane, 2;\n"
                        "    mov.u64 pl, loc%u_%u; mul.wide.u32 off, gid, 4; add.u64 pl, pl, off;\n"
                        "    ld.local.f32 r0v, [pl+0]; ld.local.f32 r1v, [pl+32];\n"
                        "    %s tr%u_0, tr%u_0, r0v; %s tr%u_1, tr%u_1, r0v;\n"
                        "    %s tr%u_2, tr%u_2, r1v; %s tr%u_3, tr%u_3, r1v;\n",
                        p->site, v_l, op, dst_l, tv_l, op, dst_l, tv_l, op, dst_l, tv_l, op, dst_l, tv_l);
                if (nregs == 8) {
                    fprintf(p->f,
                            "    %s tr%u_4, tr%u_4, r0v; %s tr%u_5, tr%u_5, r0v;\n"
                            "    %s tr%u_6, tr%u_6, r1v; %s tr%u_7, tr%u_7, r1v;\n",
                            op, dst_l, tv_l, op, dst_l, tv_l, op, dst_l, tv_l, op, dst_l, tv_l);
                }
                fputs("  }\n", p->f);
                return true;
            }
            if (rv.op == KG_TILE_MUL_COLS) {
                fprintf(p->f,
                        "  { .reg .u32 lane, tid4, c0; .reg .u64 pl, off; .reg .f32 c0v, c1v;\n"
                        "    mov.u32 lane, %%laneid; and.b32 tid4, lane, 3; shl.b32 c0, tid4, 1;\n"
                        "    mov.u64 pl, loc%u_%u; mul.wide.u32 off, c0, 4; add.u64 pl, pl, off;\n"
                        "    ld.local.f32 c0v, [pl+0]; ld.local.f32 c1v, [pl+4];\n"
                        "    mul.rn.f32 tr%u_0, tr%u_0, c0v; mul.rn.f32 tr%u_2, tr%u_2, c0v;\n"
                        "    mul.rn.f32 tr%u_1, tr%u_1, c1v; mul.rn.f32 tr%u_3, tr%u_3, c1v;\n",
                        p->site, v_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l);
                if (nregs == 8) {
                    fprintf(p->f,
                            "    ld.local.f32 c0v, [pl+32]; ld.local.f32 c1v, [pl+36];\n"
                            "    mul.rn.f32 tr%u_4, tr%u_4, c0v; mul.rn.f32 tr%u_6, tr%u_6, c0v;\n"
                            "    mul.rn.f32 tr%u_5, tr%u_5, c1v; mul.rn.f32 tr%u_7, tr%u_7, c1v;\n",
                            dst_l, tv_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l);
                }
                fputs("  }\n", p->f);
                return true;
            }
            if (rv.op == KG_TILE_MUL_ROWS_SLICE || rv.op == KG_TILE_MUL_COLS_SLICE) {
                bool by_row = rv.op == KG_TILE_MUL_ROWS_SLICE;
                unsigned need = by_row ? rows : cols;
                const char *sp = place_space(p, v_l);
                if (!operand(p, ops[2], tmp0)) return false;
                uint64_t sl = (p->shared_len && v_l < p->b->locals.len) ? p->shared_len[v_l] : 0;
                uint64_t mo = ptx_op_max_u64(p, ops[2]);
                bool safe_slice = sl > 0 && mo != UINT64_MAX && mo <= sl && need <= sl - mo;
                if (safe_slice) {
                    fprintf(p->f, "  { .reg .u64 voff, pa, off; mov.b64 voff, d%u;\n", tmp0);
                } else {
                    fprintf(p->f,
                            "  { .reg .u64 voff, end_i, pa, off; .reg .pred oob;\n"
                            "    mov.b64 voff, d%u; add.u64 end_i, voff, %u;\n"
                            "    setp.lt.u64 oob, end_i, voff; @oob bra bounds_error;\n"
                            "    setp.gt.u64 oob, end_i, len%u; @oob bra bounds_error;\n",
                            tmp0, need, v_l);
                }
                bool is_sh = strcmp(sp, "shared") == 0;
                if (by_row) {
                    if (is_sh) {
                        fprintf(p->f,
                                "    .reg .u32 lane, gid, vo32, sb32, pa32; .reg .f32 r0v, r1v;\n"
                                "    mov.u32 lane, %%laneid; shr.u32 gid, lane, 2;\n"
                                "    cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                                "    add.u32 pa32, vo32, gid; mad.lo.u32 pa32, pa32, 4, sb32;\n"
                                "    ld.shared.f32 r0v, [pa32+0]; ld.shared.f32 r1v, [pa32+32];\n"
                                "    mul.rn.f32 tr%u_0, tr%u_0, r0v; mul.rn.f32 tr%u_1, tr%u_1, r0v;\n"
                                "    mul.rn.f32 tr%u_2, tr%u_2, r1v; mul.rn.f32 tr%u_3, tr%u_3, r1v;\n",
                                v_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l);
                    } else {
                        fprintf(p->f,
                                "    .reg .u32 lane, gid; .reg .f32 r0v, r1v;\n"
                                "    mov.u32 lane, %%laneid; shr.u32 gid, lane, 2;\n"
                                "    cvt.u64.u32 off, gid; add.u64 off, voff, off; mul.lo.u64 off, off, 4; add.u64 pa, d%u, off;\n"
                                "    ld.%s.f32 r0v, [pa+0]; ld.%s.f32 r1v, [pa+32];\n"
                                "    mul.rn.f32 tr%u_0, tr%u_0, r0v; mul.rn.f32 tr%u_1, tr%u_1, r0v;\n"
                                "    mul.rn.f32 tr%u_2, tr%u_2, r1v; mul.rn.f32 tr%u_3, tr%u_3, r1v;\n",
                                v_l, sp, sp, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l);
                    }
                    if (nregs == 8) {
                        fprintf(p->f,
                                "    mul.rn.f32 tr%u_4, tr%u_4, r0v; mul.rn.f32 tr%u_5, tr%u_5, r0v;\n"
                                "    mul.rn.f32 tr%u_6, tr%u_6, r1v; mul.rn.f32 tr%u_7, tr%u_7, r1v;\n",
                                dst_l, tv_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l);
                    }
                } else {
                    if (is_sh) {
                        bool v2_ok = sl > 0 && ptx_is_mult(p, ops[2], 2, 16);
                        fprintf(p->f,
                                "    .reg .u32 lane, tid4, c0, vo32, sb32, pa32; .reg .f32 c0v, c1v;\n"
                                "    mov.u32 lane, %%laneid; and.b32 tid4, lane, 3; shl.b32 c0, tid4, 1;\n"
                                "    cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                                "    add.u32 pa32, vo32, c0; mad.lo.u32 pa32, pa32, 4, sb32;\n"
                                "    %s\n"
                                "    mul.rn.f32 tr%u_0, tr%u_0, c0v; mul.rn.f32 tr%u_2, tr%u_2, c0v;\n"
                                "    mul.rn.f32 tr%u_1, tr%u_1, c1v; mul.rn.f32 tr%u_3, tr%u_3, c1v;\n",
                                v_l,
                                v2_ok ? "ld.shared.v2.f32 {c0v, c1v}, [pa32+0];"
                                      : "ld.shared.f32 c0v, [pa32+0]; ld.shared.f32 c1v, [pa32+4];",
                                dst_l, tv_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l);
                        if (nregs == 8) {
                            fprintf(p->f,
                                    "    %s\n"
                                    "    mul.rn.f32 tr%u_4, tr%u_4, c0v; mul.rn.f32 tr%u_6, tr%u_6, c0v;\n"
                                    "    mul.rn.f32 tr%u_5, tr%u_5, c1v; mul.rn.f32 tr%u_7, tr%u_7, c1v;\n",
                                    v2_ok ? "ld.shared.v2.f32 {c0v, c1v}, [pa32+32];"
                                          : "ld.shared.f32 c0v, [pa32+32]; ld.shared.f32 c1v, [pa32+36];",
                                    dst_l, tv_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l);
                        }
                    } else {
                        fprintf(p->f,
                                "    .reg .u32 lane, tid4, c0; .reg .f32 c0v, c1v;\n"
                                "    mov.u32 lane, %%laneid; and.b32 tid4, lane, 3; shl.b32 c0, tid4, 1;\n"
                                "    cvt.u64.u32 off, c0; add.u64 off, voff, off; mul.lo.u64 off, off, 4; add.u64 pa, d%u, off;\n"
                                "    ld.%s.f32 c0v, [pa+0]; ld.%s.f32 c1v, [pa+4];\n"
                                "    mul.rn.f32 tr%u_0, tr%u_0, c0v; mul.rn.f32 tr%u_2, tr%u_2, c0v;\n"
                                "    mul.rn.f32 tr%u_1, tr%u_1, c1v; mul.rn.f32 tr%u_3, tr%u_3, c1v;\n",
                                v_l, sp, sp, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l);
                        if (nregs == 8) {
                            fprintf(p->f,
                                    "    ld.%s.f32 c0v, [pa+32]; ld.%s.f32 c1v, [pa+36];\n"
                                    "    mul.rn.f32 tr%u_4, tr%u_4, c0v; mul.rn.f32 tr%u_6, tr%u_6, c0v;\n"
                                    "    mul.rn.f32 tr%u_5, tr%u_5, c1v; mul.rn.f32 tr%u_7, tr%u_7, c1v;\n",
                                    sp, sp, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l, dst_l, tv_l);
                        }
                    }
                }
                fputs("  }\n", p->f);
                return true;
            }
            if (rv.op == KG_TILE_MASK_CAUSAL) {
                fputs("  { .reg .u32 lane, gid, tid4, r0, r1, c0, c1; .reg .u64 vqr, vkc, vvc, qr, kc, tc64; .reg .f32 rv; .reg .pred mp1, mp2;\n", p->f);
                if (!operand(p, ops[1], tmp0) || !operand(p, ops[2], tmp1)) return false;
                fprintf(p->f, "    mov.b64 vqr, d%u; mov.b64 vkc, d%u;\n", tmp0, tmp1);
                if (!operand(p, ops[3], tmp0) || !operand(p, ops[4], tmp1)) return false;
                fprintf(p->f,
                        "    mov.b64 vvc, d%u; mov.b32 rv, r%u;\n"
                        "    mov.u32 lane, %%laneid; shr.u32 gid, lane, 2; and.b32 tid4, lane, 3;\n"
                        "    add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n", tmp0, tmp1);
                for (unsigned pi = 0; pi < nregs; pi += 4) {
                    unsigned nj = (pi / 4) * 8u;
                    fprintf(p->f, "    shl.b32 c0, tid4, 1; add.u32 c0, c0, %u; add.u32 c1, c0, 1;\n", nj);
                    const char *rs[4] = { "r0", "r0", "r1", "r1" };
                    const char *cs[4] = { "c0", "c1", "c0", "c1" };
                    for (unsigned e = 0; e < 4; e++) {
                        fprintf(p->f,
                                "    cvt.u64.u32 qr, %s; add.u64 qr, qr, vqr;\n"
                                "    cvt.u64.u32 tc64, %s; add.u64 kc, tc64, vkc;\n"
                                "    setp.gt.u64 mp1, kc, qr; setp.ge.u64 mp2, tc64, vvc; or.pred mp1, mp1, mp2;\n"
                                "    selp.f32 tr%u_%u, rv, tr%u_%u, mp1;\n",
                                rs[e], cs[e], dst_l, pi + e, tv_l, pi + e);
                    }
                }
                fputs("  }\n", p->f);
                return true;
            }
            if (rv.op == KG_TILE_CAST_F16) {
                fprintf(p->f,
                        "  { .reg .u32 lane, wid, gid, tid4, r0, r1, c0, c1; .reg .u64 bd, off, pd; .reg .b16 hv;\n"
                        "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                        "    shr.u32 gid, lane, 2; and.b32 tid4, lane, 3; add.u32 r0, gid, 0; add.u32 r1, gid, 8;\n"
                        "    mov.u64 bd, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bd, bd, off;\n",
                        p->site, ptx_tile_slot(p, dst_l), cnt * 2u);
                for (unsigned pi = 0; pi < nregs; pi += 4) {
                    unsigned nj = (pi / 4) * 8u;
                    fprintf(p->f, "    shl.b32 c0, tid4, 1; add.u32 c0, c0, %u; add.u32 c1, c0, 1;\n", nj);
                    const char *rs[4] = { "r0", "r0", "r1", "r1" };
                    const char *cs[4] = { "c0", "c1", "c0", "c1" };
                    for (unsigned e = 0; e < 4; e++) {
                        fprintf(p->f,
                                "    mul.wide.u32 off, %s, %u; add.u64 pd, bd, off; mul.wide.u32 off, %s, 2; add.u64 pd, pd, off;\n"
                                "    cvt.rn.f16.f32 hv, tr%u_%u; st.shared.b16 [pd], hv;\n",
                                rs[e], cols * 2u, cs[e], tv_l, pi + e);
                    }
                }
                fputs("    bar.warp.sync 0xffffffff; }\n", p->f);
                return true;
            }
            return false;
        }
        unsigned d_esz = rv.op == KG_TILE_CAST_F16 ? 2u : 4u;
        fprintf(p->f,
                "  { .reg .u32 lane, wid, idx, tr, tc; .reg .u64 bs, bd, off, ps, pd; .reg .f32 val, rv; .reg .pred lp;\n");
        if (rv.op == KG_TILE_MUL_ROWS_SLICE || rv.op == KG_TILE_MUL_COLS_SLICE) {
            if (!operand(p, ops[2], tmp0)) return false;
            unsigned need = rv.op == KG_TILE_MUL_ROWS_SLICE ? rows : cols;
            uint64_t sl = (p->shared_len && v_l < p->b->locals.len) ? p->shared_len[v_l] : 0;
            uint64_t mo = ptx_op_max_u64(p, ops[2]);
            bool safe_slice = sl > 0 && mo != UINT64_MAX && mo <= sl && need <= sl - mo;
            if (safe_slice) {
                fprintf(p->f, "    .reg .u64 voff;\n    mov.b64 voff, d%u;\n", tmp0);
            } else {
                fprintf(p->f,
                        "    .reg .u64 voff, end_i; .reg .pred oob;\n"
                        "    mov.b64 voff, d%u; add.u64 end_i, voff, %u;\n"
                        "    setp.lt.u64 oob, end_i, voff; @oob bra bounds_error;\n"
                        "    setp.gt.u64 oob, end_i, len%u; @oob bra bounds_error;\n",
                        tmp0, need, v_l);
            }
        }
        if (rv.op == KG_TILE_ADD)
            fputs("    .reg .u64 bs2, ps2;\n", p->f);
        if (rv.op == KG_TILE_SCALE) {
            if (!operand(p, ops[1], tmp0)) return false;
            fprintf(p->f, "    mov.b32 rv, r%u;\n", tmp0);
        } else if (rv.op == KG_TILE_MASK_CAUSAL) {
            fputs("    .reg .u64 vqr, vkc, vvc; .reg .pred mp1, mp2;\n", p->f);
            if (!operand(p, ops[1], tmp0) || !operand(p, ops[2], tmp1)) return false;
            fprintf(p->f, "    mov.b64 vqr, d%u; mov.b64 vkc, d%u;\n", tmp0, tmp1);
            if (!operand(p, ops[3], tmp0) || !operand(p, ops[4], tmp1)) return false;
            fprintf(p->f, "    mov.b64 vvc, d%u; mov.b32 rv, r%u;\n", tmp0, tmp1);
        }
        fprintf(p->f,
                "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                "    mov.u64 bs, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bs, bs, off;\n"
                "    mov.u64 bd, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bd, bd, off;\n",
                p->site, ptx_tile_slot(p, tv_l), cnt * 4u, p->site, ptx_tile_slot(p, dst_l), cnt * d_esz);
        if (rv.op == KG_TILE_ADD)
            fprintf(p->f, "    mov.u64 bs2, tile%u_%u; mul.wide.u32 off, wid, %u; add.u64 bs2, bs2, off;\n",
                    p->site, ptx_tile_slot(p, v_l), cnt * 4u);
        fprintf(p->f,
                "    mov.u32 idx, lane;\n"
                "$tel: setp.ge.u32 lp, idx, %u; @lp bra $ted;\n"
                "    shr.u32 tr, idx, %u; and.b32 tc, idx, %u;\n"
                "    mul.wide.u32 off, idx, 4; add.u64 ps, bs, off;\n",
                cnt, ptx_log2_pow2(cols), cols - 1u);
        if (rv.op == KG_TILE_CAST_F32) {
            fputs("    { .reg .s32 iv; ld.shared.s32 iv, [ps]; cvt.rn.f32.s32 val, iv; }\n", p->f);
        } else {
            fputs("    ld.shared.f32 val, [ps];\n", p->f);
        }
        if (rv.op == KG_TILE_SCALE) {
            fputs("    mul.rn.f32 val, val, rv;\n", p->f);
        } else if (rv.op == KG_TILE_SUB_ROWS || rv.op == KG_TILE_MUL_ROWS) {
            fprintf(p->f,
                    "    { .reg .u64 pl; mov.u64 pl, loc%u_%u; mul.wide.u32 off, tr, 4; add.u64 pl, pl, off; ld.local.f32 rv, [pl]; }\n"
                    "    %s val, val, rv;\n",
                    p->site, v_l, rv.op == KG_TILE_SUB_ROWS ? "sub.rn.f32" : "mul.rn.f32");
        } else if (rv.op == KG_TILE_MUL_COLS) {
            fprintf(p->f,
                    "    { .reg .u64 pl; mov.u64 pl, loc%u_%u; mul.wide.u32 off, tc, 4; add.u64 pl, pl, off; ld.local.f32 rv, [pl]; }\n"
                    "    mul.rn.f32 val, val, rv;\n",
                    p->site, v_l);
        } else if (rv.op == KG_TILE_MUL_ROWS_SLICE || rv.op == KG_TILE_MUL_COLS_SLICE) {
            const char *sp = place_space(p, v_l);
            fprintf(p->f,
                    "    { .reg .u64 pa; cvt.u64.u32 pa, %s; add.u64 pa, voff, pa; mul.lo.u64 pa, pa, 4; add.u64 pa, d%u, pa; ld.%s.f32 rv, [pa]; }\n"
                    "    mul.rn.f32 val, val, rv;\n",
                    rv.op == KG_TILE_MUL_ROWS_SLICE ? "tr" : "tc", v_l, sp);
        } else if (rv.op == KG_TILE_ADD) {
            fputs("    add.u64 ps2, bs2, off; ld.shared.f32 rv, [ps2]; add.rn.f32 val, val, rv;\n", p->f);
        } else if (rv.op == KG_TILE_EXP) {
            fputs("    mul.rn.f32 val, val, 0f3fb8aa3b; ex2.approx.f32 val, val;\n", p->f);
        } else if (rv.op == KG_TILE_MASK_CAUSAL) {
            fputs("    { .reg .u64 qr, kc, tc64; cvt.u64.u32 qr, tr; add.u64 qr, qr, vqr;\n"
                  "      cvt.u64.u32 tc64, tc; add.u64 kc, tc64, vkc;\n"
                  "      setp.gt.u64 mp1, kc, qr; setp.ge.u64 mp2, tc64, vvc; or.pred mp1, mp1, mp2;\n"
                  "      selp.f32 val, rv, val, mp1; }\n", p->f);
        }
        if (rv.op == KG_TILE_CAST_F16) {
            fputs("    mul.wide.u32 off, idx, 2; add.u64 pd, bd, off;\n"
                  "    { .reg .b16 hv; cvt.rn.f16.f32 hv, val; st.shared.b16 [pd], hv; }\n", p->f);
        } else {
            fputs("    mul.wide.u32 off, idx, 4; add.u64 pd, bd, off; st.shared.f32 [pd], val;\n", p->f);
        }
        fputs("    add.u32 idx, idx, 32; bra $tel;\n"
              "$ted: bar.warp.sync 0xffffffff; }\n", p->f);
        return true;
    }
    default:
        return false;
    }
}

static bool statement(Ptx *p, const KirStmt *s)
{
    unsigned a = p->b->locals.len, b = a + 1;
    if (s->kind == KS_STORAGE_DEAD)
        return true;
    if (s->kind == KS_BARRIER) {
        fputs("  bar.sync 0;\n", p->f);
        return true;
    }
    if (s->kind == KS_CHECK_BOUNDS) {
        const KirOperand *ops = &p->b->operands.items[s->first_op];
        if (ops[0].type != TY_USIZE || ops[1].type != TY_USIZE)
            return false;
        uint64_t bk = 0;
        bool b_const = ptx_op_const_u64(p, ops[1], &bk);
        uint64_t imax = ptx_op_max_u64(p, ops[0]);
        if (b_const && imax < bk)
            return true;
        bool can_cache = false;
        unsigned c_idx = 0, c_bnd = 0;
        unsigned char c_kind = 0;
        if ((ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) && ops[0].place.base_kind == KB_LOCAL &&
            !ops[0].place.nproj && p->ssa_writes && p->ssa_writes[ops[0].place.base] == 1) {
            c_idx = p->copy_of ? p->copy_of[ops[0].place.base] : ops[0].place.base;
            if (b_const) {
                can_cache = true;
                c_kind = 1;
            } else if ((ops[1].kind == KO_COPY || ops[1].kind == KO_MOVE) && ops[1].place.base_kind == KB_LOCAL &&
                       !ops[1].place.nproj && p->ssa_writes[ops[1].place.base] == 1) {
                unsigned bl = ops[1].place.base;
                if (p->len_of && p->len_of[bl]) {
                    c_bnd = p->len_of[bl] - 1u;
                    c_kind = 2;
                } else {
                    c_bnd = p->copy_of ? p->copy_of[bl] : bl;
                    c_kind = 0;
                }
                can_cache = true;
            }
        }
        if (can_cache) {
            for (unsigned ci = 0; ci < p->blk_nchecks; ci++) {
                if (p->blk_checks[ci].idx == c_idx && p->blk_checks[ci].bound_kind == c_kind &&
                    (c_kind == 1 ? p->blk_checks[ci].bound_k >= bk : p->blk_checks[ci].bound == c_bnd))
                    return true;
            }
            if (p->blk_nchecks < 64) {
                p->blk_checks[p->blk_nchecks++] = (PtxCheckedBound){ c_idx, c_bnd, bk, c_kind };
            }
        }
        if (!operand(p, ops[0], a) || !operand(p, ops[1], b))
            return false;
        fprintf(p->f, "  setp.ge.u64 pred, d%u, d%u;\n  @pred bra bounds_error;\n", a, b);
        return true;
    }
    if (s->kind != KS_ASSIGN)
        return false;
    KirRvalue rv = s->rv;
    if ((s->place.type == TY_U8 || narrow_storage(s->place.type)) && rv.kind != KR_USE &&
        !(s->place.type == TY_F16 && (rv.kind == KR_CAST || rv.kind == KR_CALL)) &&
        !(s->place.type == TY_I8 && rv.kind == KR_CAST))
        return false; /* Narrow arithmetic needs truncation or overflow checks. */
    if (!rv.nops && rv.kind != KR_GPU_OP && rv.kind != KR_AGGREGATE)
        return false;
    const KirOperand *ops = rv.nops ? &p->b->operands.items[rv.first_op] : NULL;
    if (rv.nops && (rv.kind == KR_BINARY || rv.kind == KR_UNARY) && narrow_storage(ops[0].type))
        return false;
    TypeId t = s->place.type;
    if (half_pair(p->c, t)) {
        if (rv.kind == KR_CALL && rv.nops == 2 && std_math_fn(p->c, ops[0], "decode_e4m3x2")) {
            if (!operand(p, ops[1], a))
                return false;
            fprintf(p->f, "  { .reg .b16 e2; cvt.u16.u32 e2, r%u; cvt.rn.f16x2.e4m3x2 r%u, e2; }\n", a, a);
        } else if (rv.kind == KR_CALL && ops[0].kind == KO_FN && (decl_get(p->c, ops[0].decl)->attrs & DA_INLINE)) {
            if (!inline_call(p, instance_body(p->program, ops[0].inst), &rv, ops, a))
                return false;
        } else if (rv.kind == KR_AGGREGATE && rv.nops == 2) {
            if (!operand(p, ops[0], a) || !operand(p, ops[1], b)) return false;
            fprintf(p->f, "  { .reg .b16 lo, hi; cvt.u16.u32 lo, r%u; cvt.u16.u32 hi, r%u;"
                          " mov.b32 r%u, {lo,hi}; }\n", a, b, a);
        } else if (rv.kind != KR_USE || !operand(p, ops[0], a))
            return false;
        if (s->place.base_kind == KB_LOCAL && !s->place.nproj) {
            if (p->b->locals.items[s->place.base].is_workgroup)
                fprintf(p->f, "  st.shared.b32 [wg%u_%u], r%u;\n", p->site, s->place.base, a);
            else
                fprintf(p->f, "  mov.b32 r%u, r%u;\n", s->place.base, a);
        } else if (indexed(p, s->place))
            fprintf(p->f, "  st.%s.b32 [%s], r%u;\n",
                    place_space(p, s->place.base), addr_reg(p, s->place.base), a);
        else
            return false;
        return true;
    }
    if (rv.kind == KR_GPU_OP && rv.op == KG_SUBGROUP_BARRIER) {
        if (!p->helper)
            fputs("  bar.warp.sync wmask;\n", p->f);
        return true;
    }
    if (rv.kind == KR_GPU_OP && rv.op >= KG_TILE_ZERO && rv.op <= KG_TILE_CAST_F16)
        return ptx_tile_op(p, s);
    if (s->place.base_kind == KB_LOCAL && !s->place.nproj && tile_local(p, s->place.base) && rv.kind == KR_USE &&
        (ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) && ops[0].place.base_kind == KB_LOCAL &&
        tile_local(p, ops[0].place.base)) {
        if (ptx_tile_reg_kind(p, s->place.base) != PTX_TREG_NONE &&
            ptx_tile_reg_kind(p, s->place.base) == ptx_tile_reg_kind(p, ops[0].place.base)) {
            unsigned nregs = ptx_tile_nregs(p, s->place.base);
            if (s->place.base != ops[0].place.base) {
                for (unsigned k = 0; k < nregs; k++)
                    fprintf(p->f, "  mov.b32 tr%u_%u, tr%u_%u;\n", s->place.base, k, ops[0].place.base, k);
            }
            return true;
        }
        unsigned src_slot = ptx_tile_slot(p, ops[0].place.base);
        unsigned dst_slot = ptx_tile_slot(p, s->place.base);
        if (src_slot == dst_slot)
            return true;
        uint64_t bytes = 0, align = 1;
        type_layout(p->c, s->place.type, &bytes, &align);
        fprintf(p->f,
                "  { .reg .u32 lane, wid, idx; .reg .u64 bs, bd, off, ps, pd; .reg .b16 v16; .reg .pred lp;\n"
                "    mov.u32 lane, %%laneid; shr.u32 wid, linear_tid, 5;\n"
                "    mov.u64 bs, tile%u_%u; mul.wide.u32 off, wid, %" PRIu64 "; add.u64 bs, bs, off;\n"
                "    mov.u64 bd, tile%u_%u; mul.wide.u32 off, wid, %" PRIu64 "; add.u64 bd, bd, off;\n"
                "    mov.u32 idx, lane;\n"
                "$tclp: setp.ge.u32 lp, idx, %" PRIu64 "; @lp bra $tcd;\n"
                "    mul.wide.u32 off, idx, 2; add.u64 ps, bs, off; add.u64 pd, bd, off;\n"
                "    ld.shared.b16 v16, [ps]; st.shared.b16 [pd], v16;\n"
                "    add.u32 idx, idx, 32; bra $tclp;\n"
                "$tcd: bar.warp.sync 0xffffffff; }\n",
                p->site, src_slot, bytes, p->site, dst_slot, bytes, bytes / 2u);
        return true;
    }
    if (s->place.base_kind == KB_LOCAL && !s->place.nproj && local_array(p, s->place.base)) {
        TypeId et = type_elem(p->c, s->place.type);
        uint64_t n_el = type_get(p->c, s->place.type)->n;
        uint64_t esz = 0, eal = 1;
        type_layout(p->c, et, &esz, &eal);
        if (rv.kind == KR_USE && (ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) &&
            ops[0].place.base_kind == KB_LOCAL && local_array(p, ops[0].place.base)) {
            unsigned eb = (unsigned)(esz * 8u);
            fprintf(p->f,
                    "  { .reg .u32 i; .reg .u64 bs, bd, off, ps, pd; .reg .b%u vel; .reg .pred lp;\n"
                    "    mov.u64 bs, loc%u_%u; mov.u64 bd, loc%u_%u; mov.u32 i, 0;\n"
                    "$lac: setp.ge.u32 lp, i, %" PRIu64 "; @lp bra $lad;\n"
                    "    mul.wide.u32 off, i, %" PRIu64 "; add.u64 ps, bs, off; add.u64 pd, bd, off;\n"
                    "    ld.local.b%u vel, [ps]; st.local.b%u [pd], vel; add.u32 i, i, 1; bra $lac;\n$lad: }\n",
                    eb, p->site, ops[0].place.base, p->site, s->place.base, n_el, esz, eb, eb);
            return true;
        }
        if (rv.kind == KR_AGGREGATE && rv.nops == 0) {
            fprintf(p->f,
                    "  { .reg .u32 i; .reg .u64 bd, off, pd; .reg .pred lp;\n"
                    "    mov.u64 bd, loc%u_%u; mov.u32 i, 0;\n"
                    "$lar: setp.ge.u32 lp, i, %" PRIu64 "; @lp bra $lard;\n"
                    "    mul.wide.u32 off, i, %" PRIu64 "; add.u64 pd, bd, off;\n"
                    "    st.local.%s [pd], 0; add.u32 i, i, 1; bra $lar;\n$lard: }\n",
                    p->site, s->place.base, n_el, esz, memory_type(et));
            return true;
        }
        if (rv.kind == KR_AGGREGATE && rv.nops == n_el) {
            for (unsigned i = 0; i < n_el; i++) {
                if (!operand(p, ops[i], a)) return false;
                fprintf(p->f, "  { .reg .u64 pd; mov.u64 pd, loc%u_%u; add.u64 pd, pd, %" PRIu64 "; st.local.%s [pd], %c%u; }\n",
                        p->site, s->place.base, (uint64_t)i * esz, memory_type(et), bank(et), a);
            }
            return true;
        }
    }
    if (fragment_type(p->c, t)) return fragment_assign(p, s, ops, a);
    if (rv.kind == KR_SLICE && rv.nops == 2 && type_get(p->c, t)->kind == TY_SLICE &&
        s->place.base_kind == KB_LOCAL && !s->place.nproj && slice_local(p, s->place.base) &&
        rv.place.base_kind == KB_LOCAL && !rv.place.nproj &&
        p->b->locals.items[rv.place.base].is_workgroup &&
        type_get(p->c, rv.place.type)->kind == TY_ARRAY) {
        uint64_t stride = 0;
        if (!element_layout(p->c, type_elem(p->c, rv.place.type), &stride) ||
            !operand(p, ops[0], a) || !operand(p, ops[1], b))
            return false;
        fprintf(p->f, "  mov.u64 d%u, wg%u_%u;\n  mad.lo.u64 d%u, d%u, %" PRIu64 ", d%u;\n"
                      "  sub.u64 len%u, d%u, d%u;\n",
                s->place.base, p->site, rv.place.base,
                s->place.base, a, stride, s->place.base,
                s->place.base, b, a);
        if (p->shared_slice)
            p->shared_slice[s->place.base] = true;
        return true;
    }
    if (rv.kind == KR_SLICE && rv.nops == 2 && type_get(p->c, t)->kind == TY_SLICE &&
        s->place.base_kind == KB_LOCAL && !s->place.nproj && slice_local(p, s->place.base) &&
        rv.place.base_kind == KB_LOCAL && !rv.place.nproj &&
        slice_local(p, rv.place.base) && type_get(p->c, rv.place.type)->kind == TY_SLICE) {
        uint64_t stride = 0;
        if (!element_layout(p->c, type_elem(p->c, rv.place.type), &stride) ||
            !operand(p, ops[0], a) || !operand(p, ops[1], b))
            return false;
        fprintf(p->f, "  mad.lo.u64 d%u, d%u, %" PRIu64 ", d%u;\n"
                      "  sub.u64 len%u, d%u, d%u;\n",
                s->place.base, a, stride, rv.place.base,
                s->place.base, b, a);
        if (p->shared_slice && p->shared_slice[rv.place.base])
            p->shared_slice[s->place.base] = true;
        return true;
    }
    if (rv.kind == KR_USE && type_get(p->c, t)->kind == TY_SLICE && s->place.base_kind == KB_LOCAL &&
        !s->place.nproj && slice_operand(p, ops[0])) {
        fprintf(p->f, "  mov.b64 d%u, d%u;\n  mov.b64 len%u, len%u;\n",
                s->place.base, ops[0].place.base, s->place.base, ops[0].place.base);
        if (p->shared_slice && p->shared_slice[ops[0].place.base])
            p->shared_slice[s->place.base] = true;
        return true;
    }
    if (t == TY_VOID && rv.kind == KR_CALL)
        return call(p, &rv, ops, a);
    if (!scalar(t))
        return false;
    if (rv.kind == KR_CALL) {
        if (!call(p, &rv, ops, a))
            return false;
    } else if (rv.kind == KR_LEN) {
        KirPlace q = ops[0].place;
        if ((ops[0].kind != KO_COPY && ops[0].kind != KO_MOVE) || q.base_kind != KB_LOCAL || q.nproj ||
            !slice_local(p, q.base))
            return false;
        fprintf(p->f, "  mov.b64 d%u, len%u;\n", a, q.base);
    } else if (rv.kind == KR_GPU_OP && rv.nops == 0) {
        switch ((KirGpuOp)rv.op) {
        case KG_WG_ID_X:
            fprintf(p->f, "  { .reg .u32 g; mov.u32 g, %%ctaid.x; cvt.u64.u32 d%u, g; }\n", a);
            break;
        case KG_WG_ID_Y:
            fprintf(p->f, "  { .reg .u32 g; mov.u32 g, %%ctaid.y; cvt.u64.u32 d%u, g; }\n", a);
            break;
        case KG_WG_ID_Z:
            fprintf(p->f, "  { .reg .u32 g; mov.u32 g, %%ctaid.z; cvt.u64.u32 d%u, g; }\n", a);
            break;
        case KG_WG_LOCAL_ID_X:
            fprintf(p->f, "  { .reg .u32 g; mov.u32 g, %%tid.x; cvt.u64.u32 d%u, g; }\n", a);
            break;
        case KG_WG_LOCAL_ID_Y:
            fprintf(p->f, "  { .reg .u32 g; mov.u32 g, %%tid.y; cvt.u64.u32 d%u, g; }\n", a);
            break;
        case KG_WG_LOCAL_ID_Z:
            fprintf(p->f, "  { .reg .u32 g; mov.u32 g, %%tid.z; cvt.u64.u32 d%u, g; }\n", a);
            break;
        case KG_WG_SIZE_X:
            fprintf(p->f, "  { .reg .u32 g; mov.u32 g, %%ntid.x; cvt.u64.u32 d%u, g; }\n", a);
            break;
        case KG_WG_SIZE_Y:
            fprintf(p->f, "  { .reg .u32 g; mov.u32 g, %%ntid.y; cvt.u64.u32 d%u, g; }\n", a);
            break;
        case KG_WG_SIZE_Z:
            fprintf(p->f, "  { .reg .u32 g; mov.u32 g, %%ntid.z; cvt.u64.u32 d%u, g; }\n", a);
            break;
        case KG_WG_LOCAL_INDEX:
            fprintf(p->f, "  { .reg .u32 tx, ty, tz, nx, ny, lin;\n"
                          "    mov.u32 tx, %%tid.x; mov.u32 ty, %%tid.y; mov.u32 tz, %%tid.z;\n"
                          "    mov.u32 nx, %%ntid.x; mov.u32 ny, %%ntid.y;\n"
                          "    mad.lo.u32 lin, tz, ny, ty; mad.lo.u32 lin, lin, nx, tx;\n"
                          "    cvt.u64.u32 d%u, lin; }\n", a);
            break;
        case KG_SG_LANE:
            fprintf(p->f, "  mov.u32 r%u, %%laneid;\n", a);
            break;
        case KG_SG_INDEX:
            fprintf(p->f, "  { .reg .u32 tx, ty, tz, nx, ny, lin;\n"
                          "    mov.u32 tx, %%tid.x; mov.u32 ty, %%tid.y; mov.u32 tz, %%tid.z;\n"
                          "    mov.u32 nx, %%ntid.x; mov.u32 ny, %%ntid.y;\n"
                          "    mad.lo.u32 lin, tz, ny, ty; mad.lo.u32 lin, lin, nx, tx;\n"
                          "    shr.u32 r%u, lin, 5; }\n", a);
            break;
        case KG_WG_SUBGROUP_COUNT:
            fprintf(p->f, "  { .reg .u32 x, y, z; mov.u32 x, %%ntid.x; mov.u32 y, %%ntid.y; mov.u32 z, %%ntid.z;\n"
                          "    mul.lo.u32 x, x, y; mad.lo.u32 x, x, z, 31; shr.u32 r%u, x, 5; }\n", a);
            break;
        case KG_SG_SIZE:
            fprintf(p->f, "  mov.u32 r%u, WARP_SZ;\n", a);
            break;
        default:
            return false;
        }
    } else {
        if (!operand(p, ops[0], a))
            return false;
        if (rv.kind == KR_BINARY) {
            uint64_t rmin = 0, rmax = UINT64_MAX;
            ptx_eval_stmt_range(p, s, &rmin, &rmax);
            if (rv.op == BOP_SHR || rv.op == BOP_SHL) {
                TypeId lhs = ops[0].type;
                if (lhs == TY_U8)
                    return false;
                const char *ins = rv.op == BOP_SHL ? "shl.b" : scalar(lhs)[0] == 's' ? "shr.s" : "shr.u";
                if (ops[1].kind == KO_CONST) {
                    ConstValue shift = p->b->consts.items[ops[1].konst];
                    if (shift.kind != CV_INT || shift.neg || shift.mag >= width(lhs))
                        return false;
                    if (lhs == TY_USIZE && ptx_op_max_u64(p, ops[0]) <= UINT32_MAX && rmax <= UINT32_MAX) {
                        fprintf(p->f, "  { .reg .u32 na; cvt.u32.u64 na, d%u; %s32 na, na, %u; cvt.u64.u32 d%u, na; }\n",
                                a, ins, (unsigned)shift.mag, a);
                    } else {
                        fprintf(p->f, "  %s%u %c%u, %c%u, %u;\n", ins, width(lhs), bank(lhs), a, bank(lhs), a,
                                (unsigned)shift.mag);
                    }
                } else {
                    if (!operand(p, ops[1], b))
                        return false;
                    if (width(ops[1].type) == 64)
                        fprintf(p->f, "  cvt.u32.u64 r%u, d%u;\n", b, b);
                    fprintf(p->f, "  %s%u %c%u, %c%u, r%u;\n", ins, width(lhs), bank(lhs), a, bank(lhs), a, b);
                }
            } else if (ops[0].type != ops[1].type || !operand(p, ops[1], b)) {
                return false;
            } else if (ops[0].type == TY_USIZE &&
                       ptx_op_max_u64(p, ops[0]) <= UINT32_MAX &&
                       ptx_op_max_u64(p, ops[1]) <= UINT32_MAX &&
                       (rmax <= UINT32_MAX ||
                        rv.op == BOP_EQ || rv.op == BOP_NE || rv.op == BOP_LT ||
                        rv.op == BOP_LE || rv.op == BOP_GT || rv.op == BOP_GE)) {
                /* Narrow provably 32-bit usize arithmetic/comparisons to native 32-bit PTX ops. */
                if (rv.op == BOP_EQ || rv.op == BOP_NE || rv.op == BOP_LT ||
                    rv.op == BOP_LE || rv.op == BOP_GT || rv.op == BOP_GE) {
                    const char *cc = rv.op == BOP_EQ ? "eq" : rv.op == BOP_NE ? "ne" :
                                     rv.op == BOP_LT ? "lt" : rv.op == BOP_LE ? "le" :
                                     rv.op == BOP_GT ? "gt" : "ge";
                    fprintf(p->f, "  { .reg .u32 na, nb; cvt.u32.u64 na, d%u; cvt.u32.u64 nb, d%u;\n"
                                  "    setp.%s.u32 pred, na, nb; selp.u32 r%u, 1, 0, pred; }\n",
                            a, b, cc, a);
                } else {
                    const char *ins32 = NULL;
                    switch (rv.op) {
                    case BOP_ADD: case BOP_ADD_WRAP: ins32 = "add.u32"; break;
                    case BOP_SUB: case BOP_SUB_WRAP: ins32 = "sub.u32"; break;
                    case BOP_MUL: case BOP_MUL_WRAP: ins32 = "mul.lo.u32"; break;
                    case BOP_BIT_AND: ins32 = "and.b32"; break;
                    case BOP_BIT_OR:  ins32 = "or.b32"; break;
                    case BOP_BIT_XOR: ins32 = "xor.b32"; break;
                    case BOP_DIV:     ins32 = "div.u32"; break;
                    case BOP_REM:     ins32 = "rem.u32"; break;
                    default: break;
                    }
                    if (ins32) {
                        fprintf(p->f, "  { .reg .u32 na, nb; cvt.u32.u64 na, d%u; cvt.u32.u64 nb, d%u;\n"
                                      "    %s na, na, nb; cvt.u64.u32 d%u, na; }\n",
                                a, b, ins32, a);
                    } else if (!binary(p, rv, ops[0].type, a, b)) {
                        return false;
                    }
                }
            } else if (!binary(p, rv, ops[0].type, a, b))
                return false;
        } else if (rv.kind == KR_CAST) {
            if (!convert(p, rv, ops[0].type, a))
                return false;
        } else if (rv.kind == KR_UNARY) {
            if (rv.op == UOP_NOT) {
                fprintf(p->f, "  xor.b32 r%u, r%u, 1;\n", a, a);
            } else if (rv.op == UOP_BITNOT) {
                fprintf(p->f, "  not.b%u %c%u, %c%u;\n", width(t), bank(t), a, bank(t), a);
            } else if (rv.op == UOP_NEG && (scalar(t)[0] == 'f' || !(rv.flags & KRF_CHECKED))) {
                fprintf(p->f, "  neg.%c%u %c%u, %c%u;\n", scalar(t)[0] == 'f' ? 'f' : 's', width(t), bank(t),
                        a, bank(t), a);
            } else
                return false;
        } else if (rv.kind == KR_GPU_OP) {
            if (!operand(p, ops[0], a))
                return false;
            switch ((KirGpuOp)rv.op) {
            case KG_SUBGROUP_COUNT:
            case KG_SUBGROUP_PREFIX_COUNT:
                fputs("  { .reg .b32 amask, mask; .reg .pred sel;\n", p->f);
                if (!p->helper && p->in_sg_uniform)
                    fputs("    bar.warp.sync wmask;\n    mov.b32 amask, wmask;\n", p->f);
                else
                    fputs("    activemask.b32 amask;\n", p->f);
                fprintf(p->f, "    setp.ne.u32 sel, r%u, 0;\n"
                              "    vote.sync.ballot.b32 mask, sel, amask;\n", a);
                if (rv.op == KG_SUBGROUP_PREFIX_COUNT)
                    fputs("    .reg .b32 lo; mov.u32 lo, %lanemask_lt; and.b32 mask, mask, lo;\n", p->f);
                fprintf(p->f, "    popc.b32 r%u, mask; }\n", a);
                break;
            case KG_SUBGROUP_BROADCAST:
                if (rv.nops != 2 || !operand(p, ops[1], b))
                    return false;
                fputs("  { .reg .b32 amask, bit, first, src; .reg .pred live;\n", p->f);
                if (!p->helper && p->in_sg_uniform)
                    fputs("    bar.warp.sync wmask;\n    mov.b32 amask, wmask;\n", p->f);
                else
                    fputs("    activemask.b32 amask;\n", p->f);
                fprintf(p->f, "    shr.u32 bit, amask, r%u; and.b32 bit, bit, 1;\n"
                              "    setp.ne.u32 live, bit, 0; brev.b32 first, amask; bfind.u32 first, first;\n"
                              "    sub.u32 first, 31, first; selp.b32 src, r%u, first, live;\n"
                              "    shfl.sync.idx.b32 r%u, r%u, src, 31, amask; }\n", b, b, a, a);
                break;
            case KG_SUBGROUP_SUM:
            case KG_SUBGROUP_MAX:
            case KG_SUBGROUP_MIN: {
                const char *op = NULL;
                if (t == TY_F32)
                    op = rv.op == KG_SUBGROUP_SUM ? "add.rn.f32" : (rv.op == KG_SUBGROUP_MAX ? "max.f32" : "min.f32");
                else if (t == TY_U32)
                    op = rv.op == KG_SUBGROUP_SUM ? "add.u32" : (rv.op == KG_SUBGROUP_MAX ? "max.u32" : "min.u32");
                else if (t == TY_I32)
                    op = rv.op == KG_SUBGROUP_SUM ? "add.s32" : (rv.op == KG_SUBGROUP_MAX ? "max.s32" : "min.s32");
                else
                    return false;
                fprintf(p->f,
                        "  { .reg .b32 mask, rem, lane, bit, peer, orig; .reg .pred p;\n"
                        "    mov.b32 orig, r%u;%s\n",
                        a, (!p->helper && p->in_sg_uniform) ? " bar.warp.sync wmask; mov.b32 mask, wmask;" : " activemask.b32 mask;");
                fprintf(p->f,
                        "    setp.ne.u32 p, mask, 0xffffffff; @p bra.uni $spart;\n"
                        "    shfl.sync.bfly.b32 peer, r%u, 16, 31, mask; %s r%u, r%u, peer;\n"
                        "    shfl.sync.bfly.b32 peer, r%u, 8, 31, mask; %s r%u, r%u, peer;\n"
                        "    shfl.sync.bfly.b32 peer, r%u, 4, 31, mask; %s r%u, r%u, peer;\n"
                        "    shfl.sync.bfly.b32 peer, r%u, 2, 31, mask; %s r%u, r%u, peer;\n"
                        "    shfl.sync.bfly.b32 peer, r%u, 1, 31, mask; %s r%u, r%u, peer;\n"
                        "    bra.uni $sdone;\n"
                        "  $spart: mov.b32 rem, mask; bfind.u32 lane, rem;\n"
                        "    shfl.sync.idx.b32 r%u, orig, lane, 31, mask;\n"
                        "    shl.b32 bit, 1, lane; xor.b32 rem, rem, bit;\n"
                        "    setp.eq.u32 p, rem, 0; @p bra.uni $sdone;\n"
                        "  $sloop: bfind.u32 lane, rem;\n"
                        "    shfl.sync.idx.b32 peer, orig, lane, 31, mask; %s r%u, r%u, peer;\n"
                        "    shl.b32 bit, 1, lane; xor.b32 rem, rem, bit;\n"
                        "    setp.ne.u32 p, rem, 0; @p bra.uni $sloop;\n"
                        "  $sdone: }\n",
                        a, op, a, a, a, op, a, a, a, op, a, a, a, op, a, a, a, op, a, a,
                        a, op, a, a);
                break;
            }
            case KG_WORKGROUP_SUM:
            case KG_WORKGROUP_MAX:
            case KG_WORKGROUP_MIN: {
                const char *op = NULL;
                if (t == TY_F32)
                    op = rv.op == KG_WORKGROUP_SUM ? "add.rn.f32" : (rv.op == KG_WORKGROUP_MAX ? "max.f32" : "min.f32");
                else if (t == TY_U32)
                    op = rv.op == KG_WORKGROUP_SUM ? "add.u32" : (rv.op == KG_WORKGROUP_MAX ? "max.u32" : "min.u32");
                else if (t == TY_I32)
                    op = rv.op == KG_WORKGROUP_SUM ? "add.s32" : (rv.op == KG_WORKGROUP_MAX ? "max.s32" : "min.s32");
                else
                    return false;
                /* Active-lane-safe warp reduction followed by workgroup reduction
                 * bounded by live_count (min(%ntid.x, count - %ctaid.x * %ntid.x))
                 * so partial tail warps and tail blocks never read uninitialized slots. */
                fprintf(p->f,
                        "  { .reg .b32 mask, rem, lane, bit, peer, orig, ltid, warp, sa, idx; .reg .pred p, ok;\n"
                        "    mov.b32 orig, r%u;%s\n",
                        a, !p->helper ? " bar.warp.sync wmask; mov.b32 mask, wmask;" : " activemask.b32 mask;");
                fprintf(p->f,
                        "    setp.ne.u32 p, mask, 0xffffffff; @p bra.uni $wpart;\n"
                        "    shfl.sync.bfly.b32 peer, r%u, 16, 31, mask; %s r%u, r%u, peer;\n"
                        "    shfl.sync.bfly.b32 peer, r%u, 8, 31, mask; %s r%u, r%u, peer;\n"
                        "    shfl.sync.bfly.b32 peer, r%u, 4, 31, mask; %s r%u, r%u, peer;\n"
                        "    shfl.sync.bfly.b32 peer, r%u, 2, 31, mask; %s r%u, r%u, peer;\n"
                        "    shfl.sync.bfly.b32 peer, r%u, 1, 31, mask; %s r%u, r%u, peer;\n"
                        "    bra.uni $wdone;\n"
                        "  $wpart: mov.b32 rem, mask; bfind.u32 lane, rem;\n"
                        "    shfl.sync.idx.b32 r%u, orig, lane, 31, mask;\n"
                        "    shl.b32 bit, 1, lane; xor.b32 rem, rem, bit;\n"
                        "    setp.eq.u32 p, rem, 0; @p bra.uni $wdone;\n"
                        "  $wloop: bfind.u32 lane, rem;\n"
                        "    shfl.sync.idx.b32 peer, orig, lane, 31, mask; %s r%u, r%u, peer;\n"
                        "    shl.b32 bit, 1, lane; xor.b32 rem, rem, bit;\n"
                        "    setp.ne.u32 p, rem, 0; @p bra.uni $wloop;\n"
                        "  $wdone:\n"
                        "    mov.u32 ltid, linear_tid; and.b32 lane, ltid, 31; shr.u32 warp, ltid, 5;\n"
                        "    mov.u32 sa, wgr%u; mad.lo.u32 sa, warp, 4, sa;\n"
                        "    setp.eq.u32 ok, lane, 0; @ok st.shared.b32 [sa], r%u; bar.sync 0;\n"
                        "    mov.u32 sa, wgr%u; ld.shared.b32 r%u, [sa]; mov.u32 idx, 32;\n"
                        "  $wgr_l: setp.ge.u32 p, idx, live_n; @p bra.uni $wgr_d;\n"
                        "    add.u32 sa, sa, 4; ld.shared.b32 peer, [sa]; %s r%u, r%u, peer;\n"
                        "    add.u32 idx, idx, 32; bra.uni $wgr_l;\n"
                        "  $wgr_d: bar.sync 0; }\n",
                        a, op, a, a, a, op, a, a, a, op, a, a, a, op, a, a, a, op, a, a,
                        a, op, a, a,
                        p->site, a, p->site, a, op, a, a);
                break;
            }
            default:
                return false;
            }
        } else if (rv.kind != KR_USE)
            return false;
    }
    KirPlace dest = s->place;
    if (dest.base_kind != KB_LOCAL)
        return false;
    if (!dest.nproj) {
        if (p->b->locals.items[dest.base].is_workgroup)
            fprintf(p->f, "  st.shared.%s [wg%u_%u], %c%u;\n", memory_type(t), p->site, dest.base, bank(t), a);
        else
            fprintf(p->f, "  mov.b%u %c%u, %c%u;\n", width(t), bank(t), dest.base, bank(t), a);
    } else if (indexed(p, dest))
        fprintf(p->f, "  st.%s.%s [%s], %c%u;\n",
                place_space(p, dest.base), memory_type(t), addr_reg(p, dest.base), bank(t), a);
    else
        return false;
    return true;
}

static unsigned char *ptx_analyze_tile_regs(Ptx *p)
{
    const KirBody *b = p->b;
    unsigned nl = b->locals.len;
    unsigned char *reg = calloc(nl ? nl : 1, 1);
    if (p->helper || !nl) return reg;
    unsigned char *use_a = calloc(nl, 1);
    unsigned char *use_b = calloc(nl, 1);
    unsigned char *bad = calloc(nl, 1);
    for (unsigned i = 0; i < nl; i++) {
        if (ptx_reg_tile(p, b->locals.items[i].type))
            reg[i] = PTX_TREG_ACC;
    }
    for (unsigned bi = 0; bi < b->blocks.len; bi++) {
        const KirBlock *bb = &b->blocks.items[bi];
        for (unsigned si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN) {
                const KirRvalue *rv = &st->rv;
                const KirOperand *ops = rv->nops ? &b->operands.items[rv->first_op] : NULL;
                if (rv->kind == KR_GPU_OP && rv->op == KG_TILE_MMA && rv->nops >= 3) {
                    unsigned la = 0, lb = 0;
                    TypeId ta = ops[0].type, tc = rv->type;
                    TypeId ea = type_elem(p->c, ta);
                    unsigned m = type_tile_rows(p->c, tc), k = type_tile_cols(p->c, ta);
                    bool hw = ptx_reg_tile(p, tc) &&
                              ((ea == TY_I8 && m == 16 && (k == 16 || k == 32)) ||
                               (ea == TY_F16 && m == 16 && k == 16));
                    if (ptx_bare_tile_op(p, ops[0], &la)) {
                        if (hw) use_a[la] = 1; else bad[la] = 1;
                    }
                    if (ptx_bare_tile_op(p, ops[1], &lb)) {
                        if (hw) use_b[lb] = 1; else bad[lb] = 1;
                    }
                    continue;
                }
                if (rv->kind == KR_GPU_OP &&
                    (rv->op == KG_TILE_LOAD || rv->op == KG_TILE_LOAD_T ||
                     rv->op == KG_TILE_LOAD_OR || rv->op == KG_TILE_LOAD_T_OR ||
                     rv->op == KG_TILE_LOAD_PACKED || rv->op == KG_TILE_LOAD_T_PACKED ||
                     rv->op == KG_TILE_ZERO)) {
                    continue;
                }
                if (rv->kind == KR_USE && rv->nops >= 1 &&
                    st->place.base_kind == KB_LOCAL && !st->place.nproj && tile_local(p, st->place.base) &&
                    (ops[0].kind == KO_COPY || ops[0].kind == KO_MOVE) &&
                    ops[0].place.base_kind == KB_LOCAL && !ops[0].place.nproj && tile_local(p, ops[0].place.base)) {
                    continue;
                }
                if (st->place.base_kind == KB_LOCAL && st->place.base < nl && tile_local(p, st->place.base))
                    bad[st->place.base] = 1;
                for (unsigned oi = 0; oi < rv->nops; oi++) {
                    if ((ops[oi].kind == KO_COPY || ops[oi].kind == KO_MOVE) &&
                        ops[oi].place.base_kind == KB_LOCAL && ops[oi].place.base < nl &&
                        tile_local(p, ops[oi].place.base))
                        bad[ops[oi].place.base] = 1;
                }
            }
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (unsigned bi = 0; bi < b->blocks.len; bi++) {
            const KirBlock *bb = &b->blocks.items[bi];
            for (unsigned si = 0; si < bb->stmts.len; si++) {
                const KirStmt *st = &bb->stmts.items[si];
                if (st->kind != KS_ASSIGN || st->rv.kind != KR_USE || st->rv.nops < 1) continue;
                const KirOperand *op0 = &b->operands.items[st->rv.first_op];
                if (st->place.base_kind != KB_LOCAL || st->place.nproj || !tile_local(p, st->place.base)) continue;
                if ((op0->kind != KO_COPY && op0->kind != KO_MOVE) || op0->place.base_kind != KB_LOCAL ||
                    op0->place.nproj || !tile_local(p, op0->place.base)) continue;
                unsigned d = st->place.base, s = op0->place.base;
                if (use_a[d] != use_a[s]) { use_a[d] = use_a[s] = 1; changed = true; }
                if (use_b[d] != use_b[s]) { use_b[d] = use_b[s] = 1; changed = true; }
                if (bad[d] != bad[s]) { bad[d] = bad[s] = 1; changed = true; }
            }
        }
    }
    for (unsigned i = 0; i < nl; i++) {
        if (reg[i] != PTX_TREG_NONE || !tile_local(p, i) || bad[i]) continue;
        TypeId t = b->locals.items[i].type;
        TypeId e = type_elem(p->c, t);
        unsigned m = type_tile_rows(p->c, t), n = type_tile_cols(p->c, t);
        if (use_a[i] && !use_b[i]) {
            if ((e == TY_I8 && m == 16 && (n == 16 || n == 32)) ||
                (e == TY_F16 && m == 16 && n == 16))
                reg[i] = PTX_TREG_A;
        } else if (use_b[i] && !use_a[i]) {
            if ((e == TY_I8 && (m == 16 || m == 32) && (n == 8 || n == 16)) ||
                (e == TY_F16 && m == 16 && (n == 8 || n == 16)))
                reg[i] = PTX_TREG_B;
        }
    }
    free(use_a); free(use_b); free(bad);
    return reg;
}

static unsigned *ptx_color_tiles(Ptx *p, uint64_t **slot_bytes_out, unsigned *nslots_out)
{
    const KirBody *b = p->b;
    unsigned nl = b->locals.len;
    unsigned *tidx = malloc((nl ? nl : 1) * sizeof *tidx);
    unsigned *tloc = malloc((nl ? nl : 1) * sizeof *tloc);
    uint64_t *tbytes = malloc((nl ? nl : 1) * sizeof *tbytes);
    unsigned nt = 0;
    for (unsigned i = 0; i < nl; i++) {
        if (tile_local(p, i) && ptx_tile_reg_kind(p, i) == PTX_TREG_NONE) {
            uint64_t sz = 0, al = 1;
            type_layout(p->c, b->locals.items[i].type, &sz, &al);
            tidx[i] = nt;
            tloc[nt] = i;
            tbytes[nt] = sz ? sz : 16;
            nt++;
        } else {
            tidx[i] = UINT32_MAX;
        }
    }
    if (nt == 0) {
        free(tidx); free(tloc); free(tbytes);
        *slot_bytes_out = NULL; *nslots_out = 0;
        return NULL;
    }
    unsigned nb = b->blocks.len;
    unsigned w = (nt + 63u) / 64u;
    uint64_t *live_in = calloc((size_t)nb * w, sizeof(uint64_t));
    uint64_t *live_out = calloc((size_t)nb * w, sizeof(uint64_t));
    uint64_t *cur = calloc(w, sizeof(uint64_t));
    bool changed = true;
    while (changed) {
        changed = false;
        for (unsigned bi = nb; bi-- > 0;) {
            const KirBlock *bb = &b->blocks.items[bi];
            uint64_t *lo = live_out + (size_t)bi * w;
            memset(lo, 0, w * sizeof(uint64_t));
            const KirTerm *t = &bb->term;
            if (t->kind == KT_GOTO && t->target < nb) {
                for (unsigned k = 0; k < w; k++) lo[k] |= live_in[(size_t)t->target * w + k];
            } else if (t->kind == KT_BRANCH) {
                if (t->target < nb) for (unsigned k = 0; k < w; k++) lo[k] |= live_in[(size_t)t->target * w + k];
                if (t->other < nb) for (unsigned k = 0; k < w; k++) lo[k] |= live_in[(size_t)t->other * w + k];
            } else if (t->kind == KT_SWITCH) {
                if (t->other < nb) for (unsigned k = 0; k < w; k++) lo[k] |= live_in[(size_t)t->other * w + k];
                for (unsigned ci = 0; ci < t->cases.len; ci++) {
                    unsigned tg = t->cases.items[ci].target;
                    if (tg < nb) for (unsigned k = 0; k < w; k++) lo[k] |= live_in[(size_t)tg * w + k];
                }
            }
            memcpy(cur, lo, w * sizeof(uint64_t));
            for (unsigned si = bb->stmts.len; si-- > 0;) {
                const KirStmt *st = &bb->stmts.items[si];
                if (st->kind != KS_ASSIGN) continue;
                if (st->place.base_kind == KB_LOCAL && !st->place.nproj && st->place.base < nl) {
                    unsigned d = tidx[st->place.base];
                    if (d != UINT32_MAX) cur[d >> 6] &= ~(1ull << (d & 63u));
                }
                const KirOperand *ops = st->rv.nops ? &b->operands.items[st->rv.first_op] : NULL;
                for (unsigned oi = 0; oi < st->rv.nops; oi++) {
                    if ((ops[oi].kind == KO_COPY || ops[oi].kind == KO_MOVE) &&
                        ops[oi].place.base_kind == KB_LOCAL && ops[oi].place.base < nl) {
                        unsigned u = tidx[ops[oi].place.base];
                        if (u != UINT32_MAX) cur[u >> 6] |= 1ull << (u & 63u);
                    }
                }
            }
            uint64_t *li = live_in + (size_t)bi * w;
            for (unsigned k = 0; k < w; k++) {
                if (li[k] != cur[k]) { li[k] = cur[k]; changed = true; }
            }
        }
    }
    uint8_t *interf = calloc((size_t)nt * nt, 1);
    for (unsigned bi = 0; bi < nb; bi++) {
        const KirBlock *bb = &b->blocks.items[bi];
        memcpy(cur, live_out + (size_t)bi * w, w * sizeof(uint64_t));
        for (unsigned si = bb->stmts.len; si-- > 0;) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind != KS_ASSIGN) continue;
            unsigned d = (st->place.base_kind == KB_LOCAL && !st->place.nproj && st->place.base < nl)
                       ? tidx[st->place.base] : UINT32_MAX;
            const KirOperand *ops = st->rv.nops ? &b->operands.items[st->rv.first_op] : NULL;
            if (d != UINT32_MAX) {
                for (unsigned v = 0; v < nt; v++) {
                    if (v != d && (cur[v >> 6] & (1ull << (v & 63u)))) {
                        interf[(size_t)d * nt + v] = 1;
                        interf[(size_t)v * nt + d] = 1;
                    }
                }
                /* Prevent dst aliasing MMA inputs a/b (f32*f32->f32) or cast_f16 src. */
                if (st->rv.kind == KR_GPU_OP && st->rv.op == KG_TILE_MMA && st->rv.nops >= 2) {
                    for (unsigned oi = 0; oi < 2; oi++) {
                        unsigned u = (ops[oi].place.base_kind == KB_LOCAL && ops[oi].place.base < nl)
                                   ? tidx[ops[oi].place.base] : UINT32_MAX;
                        if (u != UINT32_MAX && u != d) {
                            interf[(size_t)d * nt + u] = 1;
                            interf[(size_t)u * nt + d] = 1;
                        }
                    }
                }
                cur[d >> 6] &= ~(1ull << (d & 63u));
            }
            for (unsigned oi = 0; oi < st->rv.nops; oi++) {
                if ((ops[oi].kind == KO_COPY || ops[oi].kind == KO_MOVE) &&
                    ops[oi].place.base_kind == KB_LOCAL && ops[oi].place.base < nl) {
                    unsigned u = tidx[ops[oi].place.base];
                    if (u != UINT32_MAX) cur[u >> 6] |= 1ull << (u & 63u);
                }
            }
        }
    }
    unsigned *color = malloc(nt * sizeof *color);
    uint64_t *slot_bytes = malloc(nt * sizeof *slot_bytes);
    unsigned nslots = 0;
    for (unsigned i = 0; i < nt; i++) color[i] = UINT32_MAX;
    for (unsigned i = 0; i < nt; i++) {
        unsigned chosen = UINT32_MAX;
        for (unsigned s = 0; s < nslots; s++) {
            if (slot_bytes[s] != tbytes[i]) continue;
            bool ok = true;
            for (unsigned j = 0; j < i; j++) {
                if (color[j] == s && interf[(size_t)i * nt + j]) { ok = false; break; }
            }
            if (ok) { chosen = s; break; }
        }
        if (chosen == UINT32_MAX) {
            chosen = nslots;
            slot_bytes[nslots++] = tbytes[i];
        }
        color[i] = chosen;
    }
    unsigned *local_slot = malloc((nl ? nl : 1) * sizeof *local_slot);
    for (unsigned i = 0; i < nl; i++)
        local_slot[i] = tidx[i] != UINT32_MAX ? color[tidx[i]] : i;
    free(tidx); free(tloc); free(tbytes);
    free(live_in); free(live_out); free(cur);
    free(interf); free(color);
    *slot_bytes_out = slot_bytes;
    *nslots_out = nslots;
    return local_slot;
}

static unsigned ptx_local_use_count(const KirBody *b, unsigned local)
{
    unsigned uses = 0;
    for (unsigned bi = 0; bi < b->blocks.len; bi++) {
        const KirBlock *bb = &b->blocks.items[bi];
        for (unsigned si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN) {
                const KirOperand *ops = st->rv.nops ? &b->operands.items[st->rv.first_op] : NULL;
                for (unsigned k = 0; k < st->rv.nops; k++)
                    if ((ops[k].kind == KO_COPY || ops[k].kind == KO_MOVE) &&
                        ops[k].place.base_kind == KB_LOCAL && ops[k].place.base == local)
                        uses++;
            } else if (st->kind == KS_CHECK_BOUNDS) {
                const KirOperand *ops = &b->operands.items[st->first_op];
                for (unsigned k = 0; k < 2; k++)
                    if ((ops[k].kind == KO_COPY || ops[k].kind == KO_MOVE) &&
                        ops[k].place.base_kind == KB_LOCAL && ops[k].place.base == local)
                        uses++;
            }
        }
        if (bb->term.kind == KT_BRANCH) {
            KirOperand op = b->operands.items[bb->term.first_op];
            if ((op.kind == KO_COPY || op.kind == KO_MOVE) &&
                op.place.base_kind == KB_LOCAL && op.place.base == local)
                uses++;
        }
    }
    return uses;
}

/* Fuse `mid = tv.mul_{rows,cols}_slice(...)` or `tv.scale(...)` immediately followed by `dst = acc.add(mid)`
 * into explicit `fma.rn.f32` instructions when `mid` has a single use. */
static bool ptx_try_tile_fma_pair(Ptx *p, const KirStmt *s1, const KirStmt *s2)
{
    if (s1->kind != KS_ASSIGN || s2->kind != KS_ASSIGN) return false;
    if (s1->rv.kind != KR_GPU_OP || s2->rv.kind != KR_GPU_OP || s2->rv.op != KG_TILE_ADD) return false;
    KirGpuOp op1 = (KirGpuOp)s1->rv.op;
    if (op1 != KG_TILE_MUL_ROWS_SLICE && op1 != KG_TILE_MUL_COLS_SLICE && op1 != KG_TILE_SCALE)
        return false;
    unsigned mid_l = 0, dst_l = 0, tv_l = 0, a0 = 0, a1 = 0;
    if (!ptx_bare_tile_place(p, s1->place, &mid_l) || !ptx_bare_tile_place(p, s2->place, &dst_l))
        return false;
    const KirOperand *ops1 = &p->b->operands.items[s1->rv.first_op];
    const KirOperand *ops2 = &p->b->operands.items[s2->rv.first_op];
    TypeId tt = ops1[0].type;
    if (!ptx_reg_tile(p, tt) || type_elem(p->c, tt) != TY_F32) return false;
    if (!ptx_bare_tile_op(p, ops1[0], &tv_l)) return false;
    if (!ptx_bare_tile_op(p, ops2[0], &a0) || !ptx_bare_tile_op(p, ops2[1], &a1)) return false;
    unsigned acc_l = 0;
    if (a0 == mid_l) acc_l = a1;
    else if (a1 == mid_l) acc_l = a0;
    else return false;
    if (ptx_local_use_count(p->b, mid_l) != 1) return false;
    unsigned rows = type_tile_rows(p->c, tt), cols = type_tile_cols(p->c, tt);
    unsigned nregs = cols == 8 ? 4u : 8u;
    unsigned tmp0 = p->b->locals.len;
    if (op1 == KG_TILE_SCALE) {
        if (!operand(p, ops1[1], tmp0)) return false;
        for (unsigned k = 0; k < nregs; k++)
            fprintf(p->f, "  fma.rn.f32 tr%u_%u, tr%u_%u, r%u, tr%u_%u;\n",
                    dst_l, k, tv_l, k, tmp0, acc_l, k);
        return true;
    }
    if (!slice_operand(p, ops1[1])) return false;
    unsigned v_l = ops1[1].place.base;
    bool by_row = (op1 == KG_TILE_MUL_ROWS_SLICE);
    unsigned need = by_row ? rows : cols;
    const char *sp = place_space(p, v_l);
    if (!operand(p, ops1[2], tmp0)) return false;
    uint64_t sl = (p->shared_len && v_l < p->b->locals.len) ? p->shared_len[v_l] : 0;
    uint64_t mo = ptx_op_max_u64(p, ops1[2]);
    bool safe_slice = sl > 0 && mo != UINT64_MAX && mo <= sl && need <= sl - mo;
    if (safe_slice) {
        fprintf(p->f, "  { .reg .u64 voff, pa, off; mov.b64 voff, d%u;\n", tmp0);
    } else {
        fprintf(p->f,
                "  { .reg .u64 voff, end_i, pa, off; .reg .pred oob;\n"
                "    mov.b64 voff, d%u; add.u64 end_i, voff, %u;\n"
                "    setp.lt.u64 oob, end_i, voff; @oob bra bounds_error;\n"
                "    setp.gt.u64 oob, end_i, len%u; @oob bra bounds_error;\n",
                tmp0, need, v_l);
    }
    bool is_sh = strcmp(sp, "shared") == 0;
    if (by_row) {
        if (is_sh) {
            fprintf(p->f,
                    "    .reg .u32 lane, gid, vo32, sb32, pa32; .reg .f32 r0v, r1v;\n"
                    "    mov.u32 lane, %%laneid; shr.u32 gid, lane, 2;\n"
                    "    cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                    "    add.u32 pa32, vo32, gid; mad.lo.u32 pa32, pa32, 4, sb32;\n"
                    "    ld.shared.f32 r0v, [pa32+0]; ld.shared.f32 r1v, [pa32+32];\n", v_l);
        } else {
            fprintf(p->f,
                    "    .reg .u32 lane, gid; .reg .f32 r0v, r1v;\n"
                    "    mov.u32 lane, %%laneid; shr.u32 gid, lane, 2;\n"
                    "    cvt.u64.u32 off, gid; add.u64 off, voff, off; mul.lo.u64 off, off, 4; add.u64 pa, d%u, off;\n"
                    "    ld.%s.f32 r0v, [pa+0]; ld.%s.f32 r1v, [pa+32];\n", v_l, sp, sp);
        }
        fprintf(p->f,
                "    fma.rn.f32 tr%u_0, tr%u_0, r0v, tr%u_0; fma.rn.f32 tr%u_1, tr%u_1, r0v, tr%u_1;\n"
                "    fma.rn.f32 tr%u_2, tr%u_2, r1v, tr%u_2; fma.rn.f32 tr%u_3, tr%u_3, r1v, tr%u_3;\n",
                dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l);
        if (nregs == 8) {
            fprintf(p->f,
                    "    fma.rn.f32 tr%u_4, tr%u_4, r0v, tr%u_4; fma.rn.f32 tr%u_5, tr%u_5, r0v, tr%u_5;\n"
                    "    fma.rn.f32 tr%u_6, tr%u_6, r1v, tr%u_6; fma.rn.f32 tr%u_7, tr%u_7, r1v, tr%u_7;\n",
                    dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l);
        }
    } else {
        if (is_sh) {
            bool v2_ok = sl > 0 && ptx_is_mult(p, ops1[2], 2, 16);
            fprintf(p->f,
                    "    .reg .u32 lane, tid4, c0, vo32, sb32, pa32; .reg .f32 c0v, c1v;\n"
                    "    mov.u32 lane, %%laneid; and.b32 tid4, lane, 3; shl.b32 c0, tid4, 1;\n"
                    "    cvt.u32.u64 vo32, voff; cvt.u32.u64 sb32, d%u;\n"
                    "    add.u32 pa32, vo32, c0; mad.lo.u32 pa32, pa32, 4, sb32;\n"
                    "    %s\n"
                    "    fma.rn.f32 tr%u_0, tr%u_0, c0v, tr%u_0; fma.rn.f32 tr%u_2, tr%u_2, c0v, tr%u_2;\n"
                    "    fma.rn.f32 tr%u_1, tr%u_1, c1v, tr%u_1; fma.rn.f32 tr%u_3, tr%u_3, c1v, tr%u_3;\n",
                    v_l,
                    v2_ok ? "ld.shared.v2.f32 {c0v, c1v}, [pa32+0];"
                          : "ld.shared.f32 c0v, [pa32+0]; ld.shared.f32 c1v, [pa32+4];",
                    dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l);
            if (nregs == 8) {
                fprintf(p->f,
                        "    %s\n"
                        "    fma.rn.f32 tr%u_4, tr%u_4, c0v, tr%u_4; fma.rn.f32 tr%u_6, tr%u_6, c0v, tr%u_6;\n"
                        "    fma.rn.f32 tr%u_5, tr%u_5, c1v, tr%u_5; fma.rn.f32 tr%u_7, tr%u_7, c1v, tr%u_7;\n",
                        v2_ok ? "ld.shared.v2.f32 {c0v, c1v}, [pa32+32];"
                              : "ld.shared.f32 c0v, [pa32+32]; ld.shared.f32 c1v, [pa32+36];",
                        dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l);
            }
        } else {
            fprintf(p->f,
                    "    .reg .u32 lane, tid4, c0; .reg .f32 c0v, c1v;\n"
                    "    mov.u32 lane, %%laneid; and.b32 tid4, lane, 3; shl.b32 c0, tid4, 1;\n"
                    "    cvt.u64.u32 off, c0; add.u64 off, voff, off; mul.lo.u64 off, off, 4; add.u64 pa, d%u, off;\n"
                    "    ld.%s.f32 c0v, [pa+0]; ld.%s.f32 c1v, [pa+4];\n"
                    "    fma.rn.f32 tr%u_0, tr%u_0, c0v, tr%u_0; fma.rn.f32 tr%u_2, tr%u_2, c0v, tr%u_2;\n"
                    "    fma.rn.f32 tr%u_1, tr%u_1, c1v, tr%u_1; fma.rn.f32 tr%u_3, tr%u_3, c1v, tr%u_3;\n",
                    v_l, sp, sp, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l);
            if (nregs == 8) {
                fprintf(p->f,
                        "    ld.%s.f32 c0v, [pa+32]; ld.%s.f32 c1v, [pa+36];\n"
                        "    fma.rn.f32 tr%u_4, tr%u_4, c0v, tr%u_4; fma.rn.f32 tr%u_6, tr%u_6, c0v, tr%u_6;\n"
                        "    fma.rn.f32 tr%u_5, tr%u_5, c1v, tr%u_5; fma.rn.f32 tr%u_7, tr%u_7, c1v, tr%u_7;\n",
                        sp, sp, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l, dst_l, tv_l, acc_l);
            }
        }
    }
    fputs("  }\n", p->f);
    return true;
}

/* Check if local `idx_l` equals `base_l + delta` (delta >= 1) via SSA copy/add chains. */
static bool ptx_idx_is_plus(Ptx *p, const KirStmt **def_st, unsigned idx_l, unsigned base_l, uint64_t delta)
{
    unsigned r = p->copy_of ? p->copy_of[idx_l] : idx_l;
    unsigned br = p->copy_of ? p->copy_of[base_l] : base_l;
    if (r >= p->b->locals.len || p->ssa_writes[r] != 1 || !def_st[r]) return false;
    const KirStmt *st = def_st[r];
    if (st->rv.kind != KR_BINARY || st->rv.nops != 2 ||
        (st->rv.op != BOP_ADD && st->rv.op != BOP_ADD_WRAP))
        return false;
    const KirOperand *ops = &p->b->operands.items[st->rv.first_op];
    for (int side = 0; side < 2; side++) {
        uint64_t kc = 0;
        if (ptx_op_const_u64(p, ops[1 - side], &kc) && kc == delta) {
            KirOperand a = ops[side];
            if ((a.kind == KO_COPY || a.kind == KO_MOVE) && a.place.base_kind == KB_LOCAL && !a.place.nproj) {
                unsigned ar = p->copy_of ? p->copy_of[a.place.base] : a.place.base;
                if (ar == br) return true;
            }
        }
    }
    return false;
}

/* Return proven byte alignment (16, 8, or 4) for a 32-bit element KirPlace whose final proj is KP_INDEX. */
static unsigned ptx_place_vec_align(Ptx *p, KirPlace place)
{
    if (place.base_kind != KB_LOCAL || !place.nproj || place.base >= p->b->locals.len)
        return 4;
    bool is_wg = p->b->locals.items[place.base].is_workgroup;
    bool is_loc = local_array(p, place.base);
    if (!slice_local(p, place.base) && !is_wg && !is_loc) return 4;
    TypeId type = p->b->locals.items[place.base].type;
    unsigned aln = 16; /* CUDA allocations and .shared .align 16 arrays are 16-byte aligned. */
    for (unsigned i = 0; i < place.nproj; i++) {
        const Type *container = type_get(p->c, type);
        KirProj proj = p->b->projs.items[place.first_proj + i];
        if (container->kind == TY_STRUCT && proj.kind == KP_FIELD) {
            uint64_t offset = 0;
            if (!type_struct_field_offset(p->c, type, proj.a, &offset, &type)) return 4;
            if ((offset & 15u) != 0) aln = aln < 8 ? aln : ((offset & 7u) == 0 ? 8 : 4);
            continue;
        }
        if (((i || is_wg || is_loc) ? container->kind != TY_ARRAY : container->kind != TY_SLICE) ||
            proj.kind != KP_INDEX || p->b->locals.items[proj.a].type != TY_USIZE)
            return 4;
        type = container->a;
        uint64_t stride = 0;
        if (!element_layout(p->c, type, &stride)) return 4;
        KirOperand idx_op = { KO_COPY, TY_USIZE, { KB_LOCAL, proj.a, 0, 0, TY_USIZE }, 0, 0, 0 };
        bool m16 = (stride & 15u) == 0 || ((stride & 3u) == 0 && ptx_is_mult(p, idx_op, (unsigned)(16u / (stride & 15u ? (stride & 7u ? 4u : 8u) : 16u)), 16));
        bool m8 = (stride & 7u) == 0 || ((stride & 3u) == 0 && ptx_is_mult(p, idx_op, 2, 16));
        if (!m16) aln = aln < 8 ? aln : (m8 ? 8 : 4);
    }
    if (type != place.type || width(type) != 32) return 4;
    return aln;
}

/* Check if `p2` has the exact same base and prefix projections as `p1`, and final index == p1's final index + delta. */
static bool ptx_place_is_next(Ptx *p, const KirStmt **def_st, KirPlace p1, KirPlace p2, uint64_t delta)
{
    if (p1.base_kind != KB_LOCAL || p2.base_kind != KB_LOCAL || !p1.nproj || p1.nproj != p2.nproj)
        return false;
    if (p1.type != p2.type || width(p1.type) != 32) return false;
    unsigned b1 = p->copy_of ? p->copy_of[p1.base] : p1.base;
    unsigned b2 = p->copy_of ? p->copy_of[p2.base] : p2.base;
    if (b1 != b2) return false;
    for (unsigned k = 0; k + 1 < p1.nproj; k++) {
        KirProj a = p->b->projs.items[p1.first_proj + k];
        KirProj b = p->b->projs.items[p2.first_proj + k];
        if (a.kind != b.kind) return false;
        if (a.kind == KP_FIELD && a.a != b.a) return false;
        if (a.kind == KP_INDEX) {
            unsigned r1 = p->copy_of ? p->copy_of[a.a] : a.a;
            unsigned r2 = p->copy_of ? p->copy_of[b.a] : b.a;
            if (r1 != r2) return false;
        }
    }
    KirProj l1 = p->b->projs.items[p1.first_proj + p1.nproj - 1];
    KirProj l2 = p->b->projs.items[p2.first_proj + p2.nproj - 1];
    if (l1.kind != KP_INDEX || l2.kind != KP_INDEX) return false;
    return ptx_idx_is_plus(p, def_st, l2.a, l1.a, delta);
}

static bool ptx_stmt_reads_local(const KirBody *b, const KirStmt *st, unsigned local)
{
    if (st->kind == KS_ASSIGN) {
        const KirOperand *ops = st->rv.nops ? &b->operands.items[st->rv.first_op] : NULL;
        for (unsigned k = 0; k < st->rv.nops; k++) {
            if ((ops[k].kind == KO_COPY || ops[k].kind == KO_MOVE) && ops[k].place.base_kind == KB_LOCAL) {
                if (ops[k].place.base == local) return true;
                for (unsigned pi = 0; pi < ops[k].place.nproj; pi++) {
                    KirProj pr = b->projs.items[ops[k].place.first_proj + pi];
                    if (pr.kind == KP_INDEX && pr.a == local) return true;
                }
            }
        }
        for (unsigned pi = 0; pi < st->place.nproj; pi++) {
            KirProj pr = b->projs.items[st->place.first_proj + pi];
            if (pr.kind == KP_INDEX && pr.a == local) return true;
        }
    } else if (st->kind == KS_CHECK_BOUNDS) {
        const KirOperand *ops = &b->operands.items[st->first_op];
        for (unsigned k = 0; k < 2; k++)
            if ((ops[k].kind == KO_COPY || ops[k].kind == KO_MOVE) && ops[k].place.base_kind == KB_LOCAL &&
                ops[k].place.base == local)
                return true;
    }
    return false;
}

static bool blocks(Ptx *p)
{
    bool need_wgr = false;
    uint64_t *tile_slot_bytes = NULL;
    unsigned tile_nslots = 0;
    unsigned *prev_tile_slot = p->tile_slot;
    unsigned char *prev_tile_reg = p->tile_reg;
    uint64_t *prev_min_u64 = p->min_u64;
    uint64_t *prev_max_u64 = p->max_u64;
    unsigned *prev_copy_of = p->copy_of;
    unsigned *prev_len_of = p->len_of;
    uint64_t *prev_shared_len = p->shared_len;
    uint32_t *prev_ssa_writes = p->ssa_writes;
    uint64_t *prev_cur_min = p->cur_min;
    uint64_t *prev_cur_max = p->cur_max;
    unsigned *prev_wg_tid = p->is_wg_tid;
    unsigned *prev_sg_idx = p->is_sg_idx;
    unsigned *prev_sg_cnt = p->is_sg_cnt;
    bool own_shared_slice = !p->shared_slice;
    if (own_shared_slice)
        p->shared_slice = calloc(p->b->locals.len ? p->b->locals.len : 1, sizeof(bool));
    p->tile_reg = ptx_analyze_tile_regs(p);
    p->tile_slot = ptx_color_tiles(p, &tile_slot_bytes, &tile_nslots);
    ptx_analyze_bounds(p);
    for (unsigned i = 0; i < p->b->locals.len; i++) {
        if (fragment_type(p->c, p->b->locals.items[i].type))
            fprintf(p->f, "  .reg .b32 v%u_0, v%u_1, v%u_2, v%u_3;\n", i,i,i,i);
        if (ptx_tile_reg_kind(p, i) != PTX_TREG_NONE) {
            unsigned nregs = ptx_tile_nregs(p, i);
            fprintf(p->f, "  .reg .b32 tr%u_0", i);
            for (unsigned ri = 1; ri < nregs; ri++)
                fprintf(p->f, ", tr%u_%u", i, ri);
            fputs(";\n", p->f);
        }
        if (p->b->locals.items[i].is_workgroup) {
            uint64_t bytes = 0, align = 1;
            type_layout(p->c, p->b->locals.items[i].type, &bytes, &align);
            fprintf(p->f, "  .shared .align 16 .b8 wg%u_%u[%" PRIu64 "];\n",
                    p->site, i, bytes ? bytes : 16);
        } else if (local_array(p, i)) {
            uint64_t bytes = 0, align = 1;
            type_layout(p->c, p->b->locals.items[i].type, &bytes, &align);
            fprintf(p->f, "  .local .align 16 .b8 loc%u_%u[%" PRIu64 "];\n",
                    p->site, i, bytes ? bytes : 16);
        }
    }
    if (tile_nslots) *p->uses_tile_storage = true;
    for (unsigned s = 0; s < tile_nslots; s++) {
        fprintf(p->f, "  .shared .align 16 .b8 tile%u_%u[%" PRIu64 "];\n",
                p->site, s, tile_slot_bytes[s] * 8u);
    }
    for (unsigned i = 0; i < p->b->blocks.len && !need_wgr; i++) {
        const KirBlock *bb = &p->b->blocks.items[i];
        for (unsigned j = 0; j < bb->stmts.len; j++) {
            const KirStmt *st = &bb->stmts.items[j];
            if (st->kind == KS_ASSIGN && st->rv.kind == KR_GPU_OP &&
                (st->rv.op == KG_WORKGROUP_SUM || st->rv.op == KG_WORKGROUP_MAX || st->rv.op == KG_WORKGROUP_MIN)) {
                need_wgr = true;
                break;
            }
        }
    }
    if (need_wgr)
        fprintf(p->f, "  .shared .align 4 .b32 wgr%u[32];\n", p->site);
    if (tile_nslots || need_wgr)
        fputs("  .reg .u32 linear_tid, lx, ly, lz, nx, ny;\n"
              "  mov.u32 lx, %tid.x; mov.u32 ly, %tid.y; mov.u32 lz, %tid.z;\n"
              "  mov.u32 nx, %ntid.x; mov.u32 ny, %ntid.y;\n"
              "  mad.lo.u32 linear_tid, lz, ny, ly; mad.lo.u32 linear_tid, linear_tid, nx, lx;\n", p->f);
    if (p->site)
        for (unsigned i = 1; i <= p->b->nparams; i++)
            if (fragment_type(p->c, p->b->locals.items[i].type))
                for (unsigned lane = 0; lane < 4; lane++)
                    fprintf(p->f, "  mov.b32 v%u_%u, in%u_%u_%u;\n", i, lane, p->site, i, lane);
    bool parent_sg_uniform = p->site ? p->in_sg_uniform : true;
    unsigned nb = p->b->blocks.len;
    unsigned nl = p->b->locals.len;
    unsigned *idom = malloc((nb ? nb : 1) * sizeof *idom);
    unsigned *rpo = malloc((nb ? nb : 1) * sizeof *rpo);
    unsigned *pred_cnt = malloc((nb ? nb : 1) * sizeof *pred_cnt);
    unsigned *sole_pred = malloc((nb ? nb : 1) * sizeof *sole_pred);
    unsigned rpo_len = 0;
    ptx_compute_dom(p->b, idom, rpo, &rpo_len, pred_cnt, sole_pred);
    unsigned *def_bb = malloc((nl ? nl : 1) * sizeof *def_bb);
    const KirStmt **def_st = calloc(nl ? nl : 1, sizeof *def_st);
    for (unsigned li = 0; li < nl; li++) def_bb[li] = UINT32_MAX;
    for (unsigned li = 1; li <= p->b->nparams && li < nl; li++) def_bb[li] = 0;
    for (unsigned bi = 0; bi < nb; bi++) {
        const KirBlock *bb0 = &p->b->blocks.items[bi];
        for (unsigned si = 0; si < bb0->stmts.len; si++) {
            const KirStmt *st = &bb0->stmts.items[si];
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && !st->place.nproj &&
                st->place.base < nl && p->ssa_writes[st->place.base] == 1) {
                def_bb[st->place.base] = bi;
                def_st[st->place.base] = st;
            }
        }
    }
    PtxForLoop *for_loops = calloc(nb ? nb : 1, sizeof *for_loops);
    for (unsigned ri = 0; ri < rpo_len; ri++) {
        unsigned bi = rpo[ri];
        for_loops[bi] = ptx_match_for_loop(p, idom, rpo, rpo_len, pred_cnt, sole_pred, def_st, bi);
    }
    PtxHoistCheck hoisted[32];
    unsigned nhoist = p->site ? 0 : ptx_find_hoisted_checks(p, idom, rpo, rpo_len, pred_cnt, sole_pred,
                                                            def_bb, def_st, for_loops, hoisted, 32);
    unsigned *unroll_owner = malloc((nb ? nb : 1) * sizeof *unroll_owner);
    unsigned *unroll_trip = malloc((nb ? nb : 1) * sizeof *unroll_trip);
    bool *unroll_full = malloc((nb ? nb : 1) * sizeof *unroll_full);
    ptx_select_unroll_loops(p, idom, rpo, rpo_len, for_loops, hoisted, nhoist, unroll_owner, unroll_trip, unroll_full);
    typedef struct { unsigned bb, unroll_H, unroll_iter; } PtxEmitTask;
    unsigned task_cap = rpo_len;
    for (unsigned ri = 0; ri < rpo_len; ri++) {
        unsigned bi = rpo[ri];
        if (unroll_owner[bi] == bi) task_cap += unroll_trip[bi] * nb + 1;
    }
    PtxEmitTask *tasks = malloc((task_cap ? task_cap : 1) * sizeof *tasks);
    unsigned ntasks = 0;
    for (unsigned ri = 0; ri < rpo_len; ri++) {
        unsigned bi = rpo[ri];
        if (unroll_owner[bi] == UINT32_MAX) {
            tasks[ntasks++] = (PtxEmitTask){ bi, UINT32_MAX, 0 };
        } else if (unroll_owner[bi] == bi) {
            unsigned H = bi, L = for_loops[H].latch_bb;
            for (unsigned iter = 0; iter < unroll_trip[H]; iter++) {
                for (unsigned rj = 0; rj < rpo_len; rj++) {
                    unsigned u = rpo[rj];
                    if (unroll_owner[u] == H && u != L)
                        tasks[ntasks++] = (PtxEmitTask){ u, H, iter };
                }
            }
            if (!unroll_full[H])
                tasks[ntasks++] = (PtxEmitTask){ L, UINT32_MAX, 0 };
        }
    }
    uint64_t *dom_min = malloc((size_t)(nb ? nb : 1) * (nl ? nl : 1) * sizeof *dom_min);
    uint64_t *dom_max = malloc((size_t)(nb ? nb : 1) * (nl ? nl : 1) * sizeof *dom_max);
    uint64_t *dom_sg = malloc((nb ? nb : 1) * sizeof *dom_sg);
    uint64_t *dom_tid = malloc((nb ? nb : 1) * sizeof *dom_tid);
    PtxCheckedBound *dom_checks = malloc((size_t)(nb ? nb : 1) * 64 * sizeof *dom_checks);
    unsigned *dom_nchecks = calloc(nb ? nb : 1, sizeof *dom_nchecks);
    uint64_t *cur_min = malloc((nl ? nl : 1) * sizeof *cur_min);
    uint64_t *cur_max = malloc((nl ? nl : 1) * sizeof *cur_max);
    uint64_t prev_sg_max = p->cur_sg_max, prev_tid_max = p->cur_tid_max;
    uint8_t *reach = calloc(nb ? nb : 1, sizeof *reach);
    uint8_t *const_cond = calloc(nb ? nb : 1, sizeof *const_cond);
    ptx_compute_reachable(p->c, p->b, p->target_sm, reach, const_cond);
    bool ok = true;
    for (unsigned ti = 0; ti < ntasks; ti++) {
        unsigned i = tasks[ti].bb;
        if (!reach[i]) continue;
        unsigned uH = tasks[ti].unroll_H;
        unsigned uIter = tasks[ti].unroll_iter;
        const KirBlock *bb = &p->b->blocks.items[i];
        p->in_sg_uniform = parent_sg_uniform && bb->sg_uniform;
        if (i == 0 || idom[i] == UINT32_MAX || idom[i] == i) {
            if (nl) {
                memcpy(cur_min, p->min_u64, nl * sizeof *cur_min);
                memcpy(cur_max, p->max_u64, nl * sizeof *cur_max);
            }
            p->cur_sg_max = 31;
            p->cur_tid_max = 1023;
            p->blk_nchecks = p->init_nchecks;
            if (p->init_nchecks) memcpy(p->blk_checks, p->init_checks, p->init_nchecks * sizeof *p->blk_checks);
        } else {
            unsigned id = idom[i];
            if (nl) {
                memcpy(cur_min, &dom_min[(size_t)id * nl], nl * sizeof *cur_min);
                memcpy(cur_max, &dom_max[(size_t)id * nl], nl * sizeof *cur_max);
            }
            p->cur_sg_max = dom_sg[id];
            p->cur_tid_max = dom_tid[id];
            p->blk_nchecks = dom_nchecks[id];
            if (p->blk_nchecks) memcpy(p->blk_checks, &dom_checks[(size_t)id * 64], p->blk_nchecks * sizeof *p->blk_checks);
        }
        p->cur_min = cur_min;
        p->cur_max = cur_max;
        /* At merge blocks / loop headers (pred_cnt > 1), non-SSA locals may be modified on another path. */
        if (i > 0 && pred_cnt[i] > 1) {
            for (unsigned li = 0; li < nl; li++) {
                if (p->ssa_writes[li] > 1) { cur_min[li] = 0; cur_max[li] = UINT64_MAX; }
            }
            if (for_loops[i].matched && for_loops[i].iv_local < nl) {
                if (for_loops[i].has_const_lo) cur_min[for_loops[i].iv_local] = for_loops[i].const_lo;
                if (for_loops[i].has_const_last) cur_max[for_loops[i].iv_local] = for_loops[i].const_last;
            }
        }
        for (unsigned hi = 0; hi < nhoist && p->blk_nchecks < 64; hi++) {
            if (hoisted[hi].check_bb != i) continue;
            bool dup = false;
            for (unsigned k = 0; k < p->blk_nchecks; k++) {
                if (p->blk_checks[k].bound_kind == 2 &&
                    p->blk_checks[k].idx == hoisted[hi].idx_root &&
                    p->blk_checks[k].bound == hoisted[hi].slice_root) { dup = true; break; }
            }
            if (!dup)
                p->blk_checks[p->blk_nchecks++] = (PtxCheckedBound){ hoisted[hi].idx_root, hoisted[hi].slice_root, 0, 2 };
        }
        if (i > 0 && pred_cnt[i] == 1 && sole_pred[i] < nb) {
            unsigned pb_i = sole_pred[i];
            const KirTerm *pt = &p->b->blocks.items[pb_i].term;
            if (pt->kind == KT_BRANCH && pt->target != pt->other) {
                unsigned bvar = 0;
                bool has_min = false, has_max = false;
                uint64_t bmin = 0, bmax = UINT64_MAX;
                bool take_true = (pt->target == i);
                if (ptx_extract_branch_bound(p, pb_i, take_true, &bvar, &has_min, &bmin, &has_max, &bmax) && bvar < nl) {
                    if (p->ssa_writes[bvar] == 1 || ptx_var_safe_in_dom(p->b, idom, i, pb_i, bvar)) {
                        unsigned root = p->copy_of[bvar];
                        if (has_min) {
                            if (bmin > cur_min[bvar] && bmin <= cur_max[bvar]) cur_min[bvar] = bmin;
                            if (bmin > cur_min[root] && bmin <= cur_max[root]) cur_min[root] = bmin;
                        }
                        if (has_max) {
                            if (bmax < cur_max[bvar] && bmax >= cur_min[bvar]) cur_max[bvar] = bmax;
                            if (bmax < cur_max[root] && bmax >= cur_min[root]) cur_max[root] = bmax;
                            /* If workgroup.local_index() <= M, then subgroup.index() <= M >> 5. */
                            if (p->is_wg_tid[bvar] || p->is_wg_tid[root]) {
                                uint64_t sg_max = bmax >> 5;
                                if (bmax < p->cur_tid_max) p->cur_tid_max = bmax;
                                if (sg_max < p->cur_sg_max) p->cur_sg_max = sg_max;
                                for (unsigned li = 0; li < nl; li++) {
                                    if (p->is_sg_idx[li] && sg_max < cur_max[li]) cur_max[li] = sg_max;
                                }
                            }
                            /* If workgroup.subgroup_count() <= M (M > 0), then sg <= M-1 and tid <= M*32-1. */
                            if ((p->is_sg_cnt[bvar] || p->is_sg_cnt[root]) && bmax > 0 && bmax <= 32) {
                                uint64_t sg_max = bmax - 1;
                                uint64_t tid_max = bmax * 32 - 1;
                                if (sg_max < p->cur_sg_max) p->cur_sg_max = sg_max;
                                if (tid_max < p->cur_tid_max) p->cur_tid_max = tid_max;
                                for (unsigned li = 0; li < nl; li++) {
                                    if (p->is_sg_idx[li] && sg_max < cur_max[li]) cur_max[li] = sg_max;
                                    if (p->is_wg_tid[li] && tid_max < cur_max[li]) cur_max[li] = tid_max;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (uH != UINT32_MAX && i == uH && for_loops[uH].iv_local < nl && unroll_full[uH]) {
            uint64_t kv = for_loops[uH].const_lo + uIter;
            cur_min[for_loops[uH].iv_local] = kv;
            cur_max[for_loops[uH].iv_local] = kv;
        }
        if (uH != UINT32_MAX && !(i == uH && uIter == 0))
            fprintf(p->f, "B%u_%u_u%u:\n", p->site, i, uIter);
        else
            fprintf(p->f, "B%u_%u:\n", p->site, i);
        if (uH != UINT32_MAX && i == uH && for_loops[uH].iv_local < nl) {
            if (unroll_full[uH]) {
                fprintf(p->f, "  mov.u64 d%u, %" PRIu64 ";\n",
                        for_loops[uH].iv_local, for_loops[uH].const_lo + uIter);
            } else if (uIter > 0) {
                fprintf(p->f, "  add.u64 d%u, d%u, 1;\n",
                        for_loops[uH].iv_local, for_loops[uH].iv_local);
            }
        }
        unsigned nst = bb->stmts.len;
        bool *skip_st = nst ? calloc(nst, sizeof *skip_st) : NULL;
        for (unsigned j = 0; j < nst; j++) {
            if (skip_st && skip_st[j]) continue;
            const KirStmt *st = &bb->stmts.items[j];
            if (j + 1 < nst && (!skip_st || !skip_st[j + 1]) &&
                ptx_try_tile_fma_pair(p, st, &bb->stmts.items[j + 1])) {
                j++;
                continue;
            }
            /* Coalesce 4 (or 2) contiguous 32-bit loads into ld.<sp>.v4.b32 / ld.<sp>.v2.b32. */
            if (!p->site && st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && !st->place.nproj &&
                st->rv.kind == KR_USE && st->rv.nops == 1 &&
                (st->place.type == TY_U32 || st->place.type == TY_I32 || st->place.type == TY_F32)) {
                KirOperand op0 = p->b->operands.items[st->rv.first_op];
                if ((op0.kind == KO_COPY || op0.kind == KO_MOVE) && op0.place.base_kind == KB_LOCAL &&
                    op0.place.nproj && op0.place.base < nl) {
                    unsigned aln = ptx_place_vec_align(p, op0.place);
                    if (aln >= 8) {
                        unsigned want = (aln >= 16) ? 4u : 2u;
                        unsigned match_j[4] = { j, 0, 0, 0 };
                        unsigned match_dst[4] = { st->place.base, 0, 0, 0 };
                        unsigned found = 1;
                        unsigned scan_end = j + 36 < nst ? j + 36 : nst;
                        for (unsigned k = j + 1; k < scan_end && found < want; k++) {
                            if (skip_st[k]) continue;
                            const KirStmt *sk = &bb->stmts.items[k];
                            if (sk->kind == KS_CHECK_BOUNDS) {
                                const KirOperand *cops = &p->b->operands.items[sk->first_op];
                                uint64_t bk = 0;
                                bool elided = false;
                                if (ptx_op_const_u64(p, cops[1], &bk)) {
                                    if (ptx_op_max_u64(p, cops[0]) < bk) {
                                        elided = true;
                                    } else if ((cops[0].kind == KO_COPY || cops[0].kind == KO_MOVE) &&
                                               cops[0].place.base_kind == KB_LOCAL && !cops[0].place.nproj &&
                                               cops[0].place.base < nl && def_st[cops[0].place.base]) {
                                        uint64_t rmin = 0, rmax = UINT64_MAX;
                                        ptx_eval_stmt_range(p, def_st[cops[0].place.base], &rmin, &rmax);
                                        if (rmax < bk) elided = true;
                                    }
                                }
                                if (!elided && (cops[0].kind == KO_COPY || cops[0].kind == KO_MOVE) &&
                                    cops[0].place.base_kind == KB_LOCAL && !cops[0].place.nproj &&
                                    p->ssa_writes[cops[0].place.base] == 1 &&
                                    (cops[1].kind == KO_COPY || cops[1].kind == KO_MOVE) &&
                                    cops[1].place.base_kind == KB_LOCAL && !cops[1].place.nproj &&
                                    p->ssa_writes[cops[1].place.base] == 1 && p->len_of[cops[1].place.base]) {
                                    unsigned ci = p->copy_of[cops[0].place.base];
                                    unsigned cs = p->len_of[cops[1].place.base] - 1u;
                                    for (unsigned ck = 0; ck < p->blk_nchecks; ck++) {
                                        if (p->blk_checks[ck].bound_kind == 2 &&
                                            p->blk_checks[ck].idx == ci && p->blk_checks[ck].bound == cs) {
                                            elided = true; break;
                                        }
                                    }
                                }
                                if (!elided) break;
                                continue;
                            }
                            if (sk->kind == KS_ASSIGN && sk->place.nproj &&
                                strcmp(place_space(p, sk->place.base), place_space(p, op0.place.base)) == 0)
                                break; /* stop at any memory store in the same address space */
                            if (sk->kind == KS_ASSIGN && (sk->rv.kind == KR_CALL || sk->rv.kind == KR_GPU_OP)) break;
                            if (sk->kind == KS_ASSIGN && sk->place.base_kind == KB_LOCAL && !sk->place.nproj &&
                                sk->rv.kind == KR_USE && sk->rv.nops == 1 && sk->place.type == st->place.type) {
                                KirOperand opk = p->b->operands.items[sk->rv.first_op];
                                if ((opk.kind == KO_COPY || opk.kind == KO_MOVE) && opk.place.base_kind == KB_LOCAL &&
                                    opk.place.nproj && ptx_place_is_next(p, def_st, op0.place, opk.place, found)) {
                                    /* Ensure no statement between j and k reads match_dst[found]. */
                                    bool conflict = false;
                                    for (unsigned m = j + 1; m < k; m++) {
                                        if (!skip_st[m] && ptx_stmt_reads_local(p->b, &bb->stmts.items[m], sk->place.base)) {
                                            conflict = true; break;
                                        }
                                    }
                                    if (!conflict) {
                                        match_j[found] = k;
                                        match_dst[found] = sk->place.base;
                                        found++;
                                    }
                                }
                            }
                        }
                        if (found == 4 || (found >= 2 && aln >= 8)) {
                            unsigned vec = (found == 4 && aln >= 16) ? 4u : 2u;
                            if (indexed(p, op0.place)) {
                                const char *sp = place_space(p, op0.place.base);
                                const char *ar = addr_reg(p, op0.place.base);
                                if (vec == 4) {
                                    fprintf(p->f, "  ld.%s.v4.b32 {r%u, r%u, r%u, r%u}, [%s];\n",
                                            sp, match_dst[0], match_dst[1], match_dst[2], match_dst[3], ar);
                                } else {
                                    fprintf(p->f, "  ld.%s.v2.b32 {r%u, r%u}, [%s];\n",
                                            sp, match_dst[0], match_dst[1], ar);
                                }
                                for (unsigned m = 1; m < vec; m++) skip_st[match_j[m]] = true;
                                continue;
                            }
                        }
                    }
                }
            }
            /* Coalesce 4 (or 2) contiguous 32-bit shared stores into st.shared.v4.b32 / st.shared.v2.b32. */
            if (!p->site && st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && st->place.nproj &&
                st->place.base < nl && p->b->locals.items[st->place.base].is_workgroup &&
                st->rv.kind == KR_USE && st->rv.nops == 1 &&
                (st->place.type == TY_U32 || st->place.type == TY_I32 || st->place.type == TY_F32)) {
                KirOperand vop0 = p->b->operands.items[st->rv.first_op];
                if ((vop0.kind == KO_COPY || vop0.kind == KO_MOVE) && vop0.place.base_kind == KB_LOCAL &&
                    !vop0.place.nproj && vop0.place.base < nl) {
                    unsigned aln = ptx_place_vec_align(p, st->place);
                    if (aln >= 8) {
                        unsigned want = (aln >= 16) ? 4u : 2u;
                        unsigned match_j[4] = { j, 0, 0, 0 };
                        unsigned match_src[4] = { vop0.place.base, 0, 0, 0 };
                        unsigned found = 1;
                        unsigned scan_end = j + 36 < nst ? j + 36 : nst;
                        for (unsigned k = j + 1; k < scan_end && found < want; k++) {
                            if (skip_st[k]) continue;
                            const KirStmt *sk = &bb->stmts.items[k];
                            if (sk->kind == KS_CHECK_BOUNDS) {
                                const KirOperand *cops = &p->b->operands.items[sk->first_op];
                                uint64_t bk = 0;
                                bool elided = false;
                                if (ptx_op_const_u64(p, cops[1], &bk)) {
                                    if (ptx_op_max_u64(p, cops[0]) < bk) elided = true;
                                    else if ((cops[0].kind == KO_COPY || cops[0].kind == KO_MOVE) &&
                                             cops[0].place.base_kind == KB_LOCAL && !cops[0].place.nproj &&
                                             cops[0].place.base < nl && def_st[cops[0].place.base]) {
                                        uint64_t rmin = 0, rmax = UINT64_MAX;
                                        ptx_eval_stmt_range(p, def_st[cops[0].place.base], &rmin, &rmax);
                                        if (rmax < bk) elided = true;
                                    }
                                }
                                if (!elided && (cops[0].kind == KO_COPY || cops[0].kind == KO_MOVE) &&
                                    cops[0].place.base_kind == KB_LOCAL && !cops[0].place.nproj &&
                                    p->ssa_writes[cops[0].place.base] == 1 &&
                                    (cops[1].kind == KO_COPY || cops[1].kind == KO_MOVE) &&
                                    cops[1].place.base_kind == KB_LOCAL && !cops[1].place.nproj &&
                                    p->ssa_writes[cops[1].place.base] == 1 && p->len_of[cops[1].place.base]) {
                                    unsigned ci = p->copy_of[cops[0].place.base];
                                    unsigned cs = p->len_of[cops[1].place.base] - 1u;
                                    for (unsigned ck = 0; ck < p->blk_nchecks; ck++) {
                                        if (p->blk_checks[ck].bound_kind == 2 &&
                                            p->blk_checks[ck].idx == ci && p->blk_checks[ck].bound == cs) {
                                            elided = true; break;
                                        }
                                    }
                                }
                                if (!elided) break;
                                continue;
                            }
                            if (sk->kind == KS_ASSIGN && (sk->rv.kind == KR_CALL || sk->rv.kind == KR_GPU_OP)) break;
                            /* Stop if sk reads from shared memory. */
                            if (sk->kind == KS_ASSIGN && sk->rv.kind == KR_USE && sk->rv.nops == 1) {
                                KirOperand rop = p->b->operands.items[sk->rv.first_op];
                                if ((rop.kind == KO_COPY || rop.kind == KO_MOVE) && rop.place.base_kind == KB_LOCAL &&
                                    rop.place.nproj && rop.place.base < nl && p->b->locals.items[rop.place.base].is_workgroup)
                                    break;
                            }
                            if (sk->kind == KS_ASSIGN && sk->place.base_kind == KB_LOCAL && sk->place.nproj &&
                                sk->place.base < nl && p->b->locals.items[sk->place.base].is_workgroup) {
                                if (sk->rv.kind == KR_USE && sk->rv.nops == 1 && sk->place.type == st->place.type &&
                                    ptx_place_is_next(p, def_st, st->place, sk->place, found)) {
                                    KirOperand vopk = p->b->operands.items[sk->rv.first_op];
                                    if ((vopk.kind == KO_COPY || vopk.kind == KO_MOVE) && vopk.place.base_kind == KB_LOCAL &&
                                        !vopk.place.nproj && vopk.place.base < nl) {
                                        bool written_between = false;
                                        for (unsigned m = j + 1; m < k; m++) {
                                            if (skip_st[m]) continue;
                                            const KirStmt *sm = &bb->stmts.items[m];
                                            if (sm->kind == KS_ASSIGN && sm->place.base_kind == KB_LOCAL &&
                                                !sm->place.nproj && sm->place.base == vopk.place.base) {
                                                written_between = true; break;
                                            }
                                        }
                                        if (!written_between) {
                                            match_j[found] = k;
                                            match_src[found] = vopk.place.base;
                                            found++;
                                            continue;
                                        }
                                    }
                                }
                                break; /* stop at any other shared store */
                            }
                        }
                        if (found == 4 || (found >= 2 && aln >= 8)) {
                            unsigned vec = (found == 4 && aln >= 16) ? 4u : 2u;
                            if (indexed(p, st->place)) {
                                const char *ar = addr_reg(p, st->place.base);
                                if (vec == 4) {
                                    fprintf(p->f, "  st.shared.v4.b32 [%s], {r%u, r%u, r%u, r%u};\n",
                                            ar, match_src[0], match_src[1], match_src[2], match_src[3]);
                                } else {
                                    fprintf(p->f, "  st.shared.v2.b32 [%s], {r%u, r%u};\n",
                                            ar, match_src[0], match_src[1]);
                                }
                                for (unsigned m = 1; m < vec; m++) skip_st[match_j[m]] = true;
                                continue;
                            }
                        }
                    }
                }
            }
            if (!statement(p, st)) { ok = false; break; }
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && !st->place.nproj &&
                st->place.base < nl) {
                unsigned d = st->place.base;
                uint64_t nmin = 0, nmax = UINT64_MAX;
                ptx_eval_stmt_range(p, st, &nmin, &nmax);
                if (p->ssa_writes[d] == 1) {
                    if (nmin > cur_min[d] && nmin <= cur_max[d]) cur_min[d] = nmin;
                    if (nmax < cur_max[d] && nmax >= cur_min[d]) cur_max[d] = nmax;
                } else {
                    cur_min[d] = nmin;
                    cur_max[d] = nmax;
                }
            }
        }
        free(skip_st);
        if (!ok) break;
        if (nl) {
            memcpy(&dom_min[(size_t)i * nl], cur_min, nl * sizeof *cur_min);
            memcpy(&dom_max[(size_t)i * nl], cur_max, nl * sizeof *cur_max);
        }
        dom_sg[i] = p->cur_sg_max;
        dom_tid[i] = p->cur_tid_max;
        dom_nchecks[i] = p->blk_nchecks;
        if (p->blk_nchecks) memcpy(&dom_checks[(size_t)i * 64], p->blk_checks, p->blk_nchecks * sizeof *p->blk_checks);
        if (i == 0) {
            p->entry_nchecks = p->blk_nchecks < 16 ? p->blk_nchecks : 16;
            if (p->entry_nchecks) memcpy(p->entry_checks, p->blk_checks, p->entry_nchecks * sizeof *p->entry_checks);
        }
        /* Emit any loop-invariant global bounds checks hoisted to this preheader. */
        for (unsigned hi = 0; hi < nhoist; hi++) {
            const PtxHoistCheck *hc = &hoisted[hi];
            if (hc->preheader_bb != i) continue;
            fputs("  { .reg .u64 h_lim, h_base, h_str, h_n1, h_hi, h_span, h_max;\n"
                  "    .reg .pred h_z, h_ov1, h_ov2, h_ov3, h_oob;\n", p->f);
            if (hc->is_for_last) {
                ptx_emit_inv_expr(p, idom, def_bb, def_st, hc->header_bb, hc->limit_op, "h_n1", 6);
            } else {
                ptx_emit_inv_expr(p, idom, def_bb, def_st, hc->header_bb, hc->limit_op, "h_lim", 6);
                fprintf(p->f,
                        "    setp.ge.u64 h_z, d%u, h_lim; @h_z bra $hok;\n"
                        "    sub.u64 h_n1, h_lim, 1;\n", hc->iv_local);
            }
            if (hc->mult > 1) {
                fprintf(p->f,
                        "    mul.hi.u64 h_hi, h_n1, %" PRIu64 "; setp.ne.u64 h_ov3, h_hi, 0;\n"
                        "    mul.lo.u64 h_n1, h_n1, %" PRIu64 ";\n", hc->mult, hc->mult);
            } else {
                fputs("    setp.ne.u64 h_ov3, 0, 0;\n", p->f);
            }
            if (hc->slack > 0) {
                fprintf(p->f,
                        "    add.u64 h_span, h_n1, %" PRIu64 "; setp.lt.u64 h_ov1, h_span, h_n1;\n"
                        "    or.pred h_ov3, h_ov3, h_ov1; mov.b64 h_n1, h_span;\n", hc->slack);
            }
            if (hc->has_stride) {
                ptx_emit_inv_expr(p, idom, def_bb, def_st, hc->header_bb, hc->stride_op, "h_str", 6);
                fputs("    mul.hi.u64 h_hi, h_n1, h_str; setp.ne.u64 h_ov1, h_hi, 0;\n"
                      "    mul.lo.u64 h_span, h_n1, h_str;\n", p->f);
            } else {
                fputs("    setp.ne.u64 h_ov1, 0, 0; mov.b64 h_span, h_n1;\n", p->f);
            }
            if (hc->has_base) {
                ptx_emit_inv_expr(p, idom, def_bb, def_st, hc->header_bb, hc->base_op, "h_base", 6);
                if (hc->has_base2) {
                    fputs("    { .reg .u64 h_b2;\n", p->f);
                    ptx_emit_inv_expr(p, idom, def_bb, def_st, hc->header_bb, hc->base2_op, "h_b2", 6);
                    fputs("      add.u64 h_base, h_base, h_b2; }\n", p->f);
                }
                fputs("    add.u64 h_max, h_base, h_span; setp.lt.u64 h_ov2, h_max, h_base;\n", p->f);
            } else {
                fputs("    setp.ne.u64 h_ov2, 0, 0; mov.b64 h_max, h_span;\n", p->f);
            }
            fprintf(p->f,
                    "    setp.ge.u64 h_oob, h_max, len%u;\n"
                    "    or.pred h_oob, h_oob, h_ov1; or.pred h_oob, h_oob, h_ov2; or.pred h_oob, h_oob, h_ov3;\n"
                    "    @h_oob bra bounds_error;\n"
                    "  $hok: }\n", hc->slice_root);
        }
        const KirTerm *t = &bb->term;
        if (uH != UINT32_MAX && i == for_loops[uH].tail_bb) {
            if (uIter + 1 < unroll_trip[uH]) {
                fprintf(p->f, "  bra B%u_%u_u%u;\n", p->site, uH, uIter + 1);
                continue;
            }
            /* Reset post-loop dominator info for H and T to conservative bounds. */
            unsigned hid = idom[uH];
            unsigned h_nchk = (hid < nb) ? dom_nchecks[hid] : 0;
            dom_nchecks[uH] = h_nchk;
            if (h_nchk) memcpy(&dom_checks[(size_t)uH * 64], &dom_checks[(size_t)hid * 64], h_nchk * sizeof *dom_checks);
            dom_nchecks[i] = h_nchk;
            if (h_nchk) memcpy(&dom_checks[(size_t)i * 64], &dom_checks[(size_t)hid * 64], h_nchk * sizeof *dom_checks);
            for (unsigned li = 0; li < nl; li++) {
                if (p->ssa_writes[li] > 1) {
                    dom_min[(size_t)uH * nl + li] = 0; dom_max[(size_t)uH * nl + li] = UINT64_MAX;
                    dom_min[(size_t)i * nl + li] = 0; dom_max[(size_t)i * nl + li] = UINT64_MAX;
                }
            }
            if (unroll_full[uH]) {
                fprintf(p->f, "  bra B%u_%u;\n", p->site, for_loops[uH].exit_bb);
                continue;
            }
            /* Partial unroll: fall through to emit the normal exit-vs-latch branch. */
        }
        switch (t->kind) {
        case KT_RETURN:
            if (p->site) {
                TypeId t = p->b->locals.items[0].type;
                if (fragment_type(p->c, t)) {
                    for (unsigned lane = 0; lane < 4; lane++)
                        fprintf(p->f, "  mov.b32 result%u_%u, v0_%u;\n", p->site, lane, lane);
                } else if (t != TY_VOID)
                    fprintf(p->f, "  mov.b%u result%u, %c0;\n", width(t), p->site, bank(t));
                fprintf(p->f, "  bra inline_end%u;\n", p->site);
                break;
            }
            if (p->helper) {
                TypeId t = p->b->locals.items[0].type;
                if (width(t) < 64)
                    fputs("  st.param.b64 [retval+0], 0;\n", p->f);
                fprintf(p->f, "  st.param.b%u [retval+0], %c0;\n  st.param.b32 [retval+8], 0;\n", width(t), bank(t));
            }
            fputs("  ret;\n", p->f);
            break;
        case KT_UNREACHABLE:
            fputs("  trap;\n  ret;\n", p->f);
            break;
        case KT_GOTO:
            if (uH != UINT32_MAX && t->target < nb && unroll_owner[t->target] == uH &&
                t->target != for_loops[uH].latch_bb && !(t->target == uH && uIter == 0))
                fprintf(p->f, "  bra B%u_%u_u%u;\n", p->site, t->target, uIter);
            else
                fprintf(p->f, "  bra B%u_%u;\n", p->site, t->target);
            break;
        case KT_BRANCH:
            if (const_cond[i] != 0) {
                unsigned next = (const_cond[i] == 1u) ? t->target : t->other;
                if (uH != UINT32_MAX && next < nb && unroll_owner[next] == uH &&
                    next != for_loops[uH].latch_bb && !(next == uH && uIter == 0))
                    fprintf(p->f, "  bra B%u_%u_u%u;\n", p->site, next, uIter);
                else
                    fprintf(p->f, "  bra B%u_%u;\n", p->site, next);
                break;
            }
            if (!operand(p, p->b->operands.items[t->first_op], p->b->locals.len)) {
                ok = false;
                break;
            }
            fprintf(p->f, "  setp.ne.u32 pred, r%u, 0;\n", p->b->locals.len);
            if (uH != UINT32_MAX && t->target < nb && unroll_owner[t->target] == uH &&
                t->target != for_loops[uH].latch_bb && !(t->target == uH && uIter == 0))
                fprintf(p->f, "  @pred bra B%u_%u_u%u;\n", p->site, t->target, uIter);
            else
                fprintf(p->f, "  @pred bra B%u_%u;\n", p->site, t->target);
            if (uH != UINT32_MAX && t->other < nb && unroll_owner[t->other] == uH &&
                t->other != for_loops[uH].latch_bb && !(t->other == uH && uIter == 0))
                fprintf(p->f, "  bra B%u_%u_u%u;\n", p->site, t->other, uIter);
            else
                fprintf(p->f, "  bra B%u_%u;\n", p->site, t->other);
            break;
        default:
            ok = false;
            break;
        }
        if (!ok) break;
    }
    free(reach); free(const_cond);
    free(unroll_owner); free(unroll_trip); free(unroll_full); free(tasks);
    free(idom); free(rpo); free(pred_cnt); free(sole_pred);
    free(def_bb); free(def_st); free(for_loops);
    free(dom_min); free(dom_max); free(dom_sg); free(dom_tid); free(dom_checks); free(dom_nchecks);
    free(cur_min); free(cur_max);
    p->cur_sg_max = prev_sg_max; p->cur_tid_max = prev_tid_max;
    free(p->tile_slot); free(tile_slot_bytes); p->tile_slot = prev_tile_slot;
    free(p->tile_reg); p->tile_reg = prev_tile_reg;
    free(p->min_u64); p->min_u64 = prev_min_u64;
    free(p->max_u64); p->max_u64 = prev_max_u64;
    free(p->copy_of); p->copy_of = prev_copy_of;
    free(p->len_of); p->len_of = prev_len_of;
    free(p->shared_len); p->shared_len = prev_shared_len;
    free(p->ssa_writes); p->ssa_writes = prev_ssa_writes;
    p->cur_min = prev_cur_min;
    p->cur_max = prev_cur_max;
    free(p->is_wg_tid); p->is_wg_tid = prev_wg_tid;
    free(p->is_sg_idx); p->is_sg_idx = prev_sg_idx;
    free(p->is_sg_cnt); p->is_sg_cnt = prev_sg_cnt;
    if (own_shared_slice) { free(p->shared_slice); p->shared_slice = NULL; }
    return ok;
}

static bool emit_helpers(Compiler *c, const KirProgram *kp, const KirBody *b, U32Map *visited, FILE *f,
                         unsigned target_sm, unsigned *req_sm, const char **req_feat, bool *uses_tiles)
{
    uint8_t *reach = calloc(b->blocks.len ? b->blocks.len : 1, sizeof *reach);
    ptx_compute_reachable(c, b, target_sm, reach, NULL);
    bool ok = true;
    for (unsigned i = 0; i < b->blocks.len && ok; i++) {
        if (!reach[i]) continue;
        const KirBlock *block = &b->blocks.items[i];
        for (unsigned j = 0; j < block->stmts.len; j++) {
            const KirStmt *s = &block->stmts.items[j];
            if (s->kind == KS_ASSIGN && s->rv.kind == KR_GPU_OP && s->rv.op == KG_TILE_MMA && s->rv.nops >= 2) {
                TypeId ta = b->operands.items[s->rv.first_op].type;
                TypeId ea = type_elem(c, ta);
                unsigned m = type_tile_rows(c, s->rv.type), k = type_tile_cols(c, ta);
                if (m == 16 && ((ea == TY_I8 && (k == 16 || k == 32)) || (ea == TY_F16 && k == 16))) {
                    if (*req_sm < 80) { *req_sm = 80; *req_feat = "16x8 tensor core mma"; }
                }
            }
            if (s->kind != KS_ASSIGN || s->rv.kind != KR_CALL)
                continue;
            KirOperand callee = b->operands.items[s->rv.first_op];
            if (std_target_fn(c, callee, "ptx_sm") || std_target_fn(c, callee, "metal_version"))
                continue;
            if (std_math_fn(c, callee, "decode_e4m3x2")) {
                if (*req_sm < 89) { *req_sm = 89; *req_feat = "fp8 decode_e4m3x2"; }
                continue;
            }
            if (std_math_fn(c, callee, "dot_i8x4") || std_math_fn(c, callee, "pack_s8x4"))
                continue;
            if (math_instruction(c, &s->rv, &b->operands.items[s->rv.first_op]))
                continue;
            if (callee.kind != KO_FN || !callee.decl || !decl_is_kernel(c, callee.decl)) {
                ok = false; break;
            }
            uint32_t state;
            if (u32map_get(visited, callee.inst, &state)) {
                if (state == 1) { ok = false; break; }
                continue;
            }
            const KirBody *h = instance_body(kp, callee.inst);
            if (!h || h->closure) { ok = false; break; }
            u32map_put(&c->arena, visited, callee.inst, 1);
            if (!emit_helpers(c, kp, h, visited, f, target_sm, req_sm, req_feat, uses_tiles)) {
                ok = false; break;
            }
            if (decl_get(c, callee.decl)->attrs & DA_INLINE) {
                u32map_put(&c->arena, visited, callee.inst, 2);
                continue;
            }
            if (!scalar(h->locals.items[0].type)) { ok = false; break; }
            fprintf(f, ".func (.param .align 8 .b8 retval[16]) helper%u(", h->inst);
            for (unsigned k = 1; k <= h->nparams; k++) {
                const KirLocal *l = &h->locals.items[k];
                if (!scalar(l->type) || l->by_pointer || l->by_ref) { ok = false; break; }
                fprintf(f, "%s.param .b%u arg%u", k == 1 ? "" : ", ", width(l->type), k);
            }
            if (!ok) break;
            fprintf(f, "%s.param .b32 _live_n, .param .u64 status", h->nparams ? ", " : "");
            unsigned n = h->locals.len + 2;
            fprintf(f, ") {\n  .reg .b64 d<%u>, len<%u>, addr;\n  .reg .u32 saddr;\n  .reg .b32 r<%u>, live_n, limit;\n  .reg .pred pred;\n  ld.param.b32 live_n, [_live_n];\n", n, n, n);
            for (unsigned k = 1; k <= h->nparams; k++) {
                TypeId t = h->locals.items[k].type;
                fprintf(f, "  ld.param.b%u %c%u, [arg%u];\n", width(t), bank(t), k, k);
            }
            unsigned site = 0;
            Ptx ctx = {c, h, f, true, kp, &site, 0, uses_tiles, NULL, NULL, NULL, false, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 31, 1023, {{0}}, 0, {{0}}, 0, {{0}}, 0, target_sm};
            if (!blocks(&ctx)) { ok = false; break; }
            fputs("bounds_error:\n  st.param.b64 [retval+0], 0;\n  st.param.b32 [retval+8], 1;\n  ld.param.u64 addr, [status];\n"
                  "  atom.global.or.b32 limit, [addr], 1;\n  ret;\n}\n", f);
            u32map_put(&c->arena, visited, callee.inst, 2);
        }
    }
    free(reach);
    return ok;
}

static const char *ptx_isa_version_for_sm(unsigned sm)
{
    if (sm >= 120) return "8.7";
    if (sm >= 100) return "8.6";
    if (sm >= 89)  return "8.1";
    if (sm >= 80)  return "7.1";
    return "7.0";
}

bool ptx_emit_kernel(Compiler *c, const KirProgram *kp, const KirBody *b, KernelTargetVersion tv,
                     EmittedKernel *out, char *reason, size_t cap)
{
    if (b->closure || !decl_is_kernel(c, b->fn) || b->nparams < 1 || b->locals.items[0].type != TY_VOID)
        return false;
    TypeId grid = b->locals.items[b->nparams].type;
    unsigned trailing_dims = grid_dims(c, grid);
    bool uses_geom = b->explicit_geometry && trailing_dims <= 1;
    unsigned dims = uses_geom ? 3u : trailing_dims;
    if (!uses_geom && (b->nparams < 2 || !dims))
        return false;
    unsigned param_end = uses_geom ? b->nparams + 1 : b->nparams;
    unsigned buffers = 0, size = 0, alignment = 1;
    for (unsigned i = 1; i < param_end; i++) {
        const KirLocal *l = &b->locals.items[i];
        const Type *ty = type_get(c, l->type);
        if (l->by_pointer || l->by_ref)
            return false;
        uint64_t stride;
        if (ty->kind == TY_SLICE && element_layout(c, ty->a, &stride)) {
            buffers++;
        } else if (scalar(l->type) && !narrow_storage(l->type) && l->type != TY_BOOL && l->type != TY_U8) {
            unsigned bytes = width(l->type) / 8;
            size = ((size + bytes - 1) & ~(bytes - 1)) + bytes;
            if (bytes > alignment)
                alignment = bytes;
        } else
            return false;
    }
    if (!buffers)
        return false;
    size = (size + alignment - 1) & ~(alignment - 1);
    unsigned target_sm = tv.version ? tv.version : KTARGET_PTX_DEFAULT_SM;
    unsigned req_sm = 75;
    const char *req_feat = "baseline";
    U32Map visited = {0};
    char *helpers = NULL;
    size_t helpers_len = 0;
    FILE *hf = platform_capture_open(&helpers, &helpers_len);
    if (!hf) fatal("cannot allocate PTX helpers");
    bool uses_tiles = false;
    bool helpers_ok = emit_helpers(c, kp, b, &visited, hf, target_sm, &req_sm, &req_feat, &uses_tiles);
    if (!platform_capture_finish(hf, &helpers, &helpers_len) || !helpers_ok) {
        free(helpers);
        snprintf(reason, cap, "unsupported PTX device helper");
        return false;
    }
    if (req_sm > target_sm) {
        free(helpers);
        snprintf(reason, cap, "version:requires ptx:sm_%u (%s), but target is ptx:sm_%u",
                 req_sm, req_feat, target_sm);
        return false;
    }
    char *source = NULL;
    size_t len = 0;
    FILE *f = platform_capture_open(&source, &len);
    if (!f) fatal("cannot allocate PTX source");
    unsigned site = 0;
    const Decl *fn_decl = decl_get(c, b->fn);
    unsigned init_max_tid = fn_decl->wg_max_threads ? fn_decl->wg_max_threads - 1u : 1023u;
    unsigned init_max_sg = fn_decl->wg_max_threads ? (fn_decl->wg_max_threads + 31u) / 32u - 1u : 31u;
    Ptx p = {c, b, f, false, kp, &site, 0, &uses_tiles, NULL, NULL, NULL, true, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, init_max_sg, init_max_tid, {{0}}, 0, {{0}}, 0, {{0}}, 0, target_sm};
    const char *arch_suffix = (tv.flags & BHOP_KTARGET_FLAG_ARCH_EXACT) ? "a" : "";
    fprintf(f, ".version %s\n.target sm_%u%s\n.address_size 64\n",
            ptx_isa_version_for_sm(target_sm), target_sm, arch_suffix);
    fwrite(helpers, 1, helpers_len, f);
    free(helpers);
    fprintf(f, ".visible .entry bhop_%s(\n", sym_text(&c->names, fn_decl->name));
    for (unsigned i = 1; i < param_end; i++)
        if (slice_local(&p, i))
            fprintf(f, ".param .u64 ptr%u, .param .u64 bytes%u,\n", i, i);
    if (size)
        fprintf(f, ".param .align %u .b8 args[%u],\n", alignment, size);
    unsigned n = b->locals.len + 2;
    fputs(".param .u32 count, .param .u64 status)", f);
    if (fn_decl->wg_max_threads)
        fprintf(f, "\n.maxntid %u, 1, 1", fn_decl->wg_max_threads);
    if (fn_decl->wg_min_blocks)
        fprintf(f, "\n.minnctapersm %u", fn_decl->wg_min_blocks);
    fprintf(f,
            " {\n  .reg .b64 d<%u>, len<%u>, addr;\n  .reg .u32 saddr;\n"
            "  .reg .b32 r<%u>, tid, nt, blockid, coord<3>, limit, live_n, wmask;\n  .reg .pred pred;\n",
            n, n, n);
    if (uses_geom) {
        /* Explicit-geometry kernels keep the entire physical workgroup active so
         * cooperative loads, barriers, and reductions never lose edge lanes. */
        fputs("  mov.u32 tid, %tid.x;\n  mov.u32 nt, %ntid.x;\n  mov.u32 blockid, %ctaid.x;\n"
              "  { .reg .u32 y, z, ly, lz, ltid, wb, wl; .reg .pred wf;\n"
              "    mov.u32 y, %ntid.y; mov.u32 z, %ntid.z; mov.u32 ly, %tid.y; mov.u32 lz, %tid.z;\n"
              "    mul.lo.u32 live_n, nt, y; mul.lo.u32 live_n, live_n, z;\n"
              "    mad.lo.u32 ltid, lz, y, ly; mad.lo.u32 ltid, ltid, nt, tid;\n"
              "    and.b32 wb, ltid, -32; sub.u32 wl, live_n, wb; setp.ge.u32 wf, wl, 32;\n"
              "    shl.b32 wmask, 1, wl; sub.u32 wmask, wmask, 1; selp.b32 wmask, 0xffffffff, wmask, wf; }\n",
              f);
    } else {
        fputs("  mov.u32 tid, %tid.x;\n  mov.u32 nt, %ntid.x;\n  mov.u32 blockid, %ctaid.x;\n"
              "  mad.lo.u32 coord0, blockid, nt, tid;\n  ld.param.u32 limit, [count];\n"
              "  setp.ge.u32 pred, coord0, limit;\n  @pred ret;\n"
              "  { .reg .b32 bbase, wb, wl; .reg .pred wf; mul.lo.u32 bbase, blockid, nt; sub.u32 live_n, limit, bbase; min.u32 live_n, live_n, nt;\n"
              "    and.b32 wb, tid, -32; sub.u32 wl, live_n, wb; setp.ge.u32 wf, wl, 32;\n"
              "    shl.b32 wmask, 1, wl; sub.u32 wmask, wmask, 1; selp.b32 wmask, 0xffffffff, wmask, wf; }\n",
              f);
    }
    unsigned offset = 0;
    for (unsigned i = 1; i < param_end; i++) {
        TypeId t = b->locals.items[i].type;
        if (slice_local(&p, i)) {
            uint64_t stride;
            element_layout(c, type_get(c, t)->a, &stride);
            fprintf(f, "  ld.param.u64 d%u, [ptr%u];\n  ld.param.u64 len%u, [bytes%u];\n", i, i, i, i);
            if ((stride & (stride - 1)) == 0) {
                unsigned shift = 0;
                while ((UINT64_C(1) << shift) < stride) shift++;
                fprintf(f, "  shr.u64 len%u, len%u, %u;\n", i, i, shift);
            } else {
                fprintf(f, "  div.u64 len%u, len%u, %" PRIu64 ";\n", i, i, stride);
            }
        } else {
            unsigned bytes = width(t) / 8;
            offset = (offset + bytes - 1) & ~(bytes - 1);
            fprintf(f, "  ld.param.b%u %c%u, [args+%u];\n", width(t), bank(t), i, offset);
            offset += bytes;
        }
    }
    if (!uses_geom) {
        if (dims == 1)
            fprintf(f, grid == TY_USIZE ? "  cvt.u64.u32 d%u, coord0;\n" : "  mov.u32 r%u, coord0;\n",
                    b->nparams);
        if (dims >= 2)
            fputs("  mov.u32 coord1, %ctaid.y;\n", f);
        if (dims == 3)
            fputs("  mov.u32 coord2, %ctaid.z;\n", f);
    }
    bool ok = blocks(&p);
    fputs("bounds_error:\n  ld.param.u64 addr, [status];\n"
          "  atom.global.or.b32 limit, [addr], 1;\n  ret;\n}\n",
          f);
    if (!platform_capture_finish(f, &source, &len))
        ok = false;
    if (!ok) {
        free(source);
        snprintf(reason, cap, "unsupported PTX kernel operation or control flow");
        return false;
    }
    *out = (EmittedKernel){
        sym_text(&c->names, decl_get(c, b->fn)->name), "ptx", source, len, uses_geom ? 0u : dims, buffers, size, uses_tiles ? 256u : 0u, BHOP_MAP_NONE, target_sm, tv.flags};
    return true;
}
