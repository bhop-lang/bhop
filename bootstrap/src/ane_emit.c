/* KIR -> Apple Neural Engine (ANE_IR) compiler for pure elementwise `kernel fn`s.
 *
 * Compiles standard BunnyHopper `kernel fn`s taking 1..8 scalar `f32`/`f16` inputs
 * and returning `f32`/`f16` (using arithmetic, comparisons, `std/math`, and
 * branchless `if/else` selection) directly into `ANE_IR` with zero package-specific
 * compiler magic. The same `kernel fn` runs identically on CPU, Metal, PTX,
 * D3D12, and ANE. */
#include "ane_emit.h"
#include "check_internal.h"
#include "types.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct AneBuf {
    char *data;
    size_t len, cap;
} AneBuf;

static void ab_printf(AneBuf *sb, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        if (sb->len + (size_t)n + 1 > sb->cap) {
            size_t nc = sb->cap ? sb->cap * 2 : 512;
            while (nc < sb->len + (size_t)n + 1) nc *= 2;
            sb->data = realloc(sb->data, nc);
            sb->cap = nc;
        }
        vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap2);
        sb->len += (size_t)n;
    }
    va_end(ap2);
}

static bool is_ane_scalar(Compiler *c, TypeId t)
{
    if (!t) return false;
    TypeId u = type_underlying(c, t);
    return u == TY_F32 || u == TY_F16;
}

typedef struct AneState {
    Compiler *c;
    const KirBody *b;
    AneBuf *ir;
    int next_vid;
    int ops_emitted;
    char *reason;
    size_t reason_cap;
} AneState;

static int emit_operand(AneState *st, const int *vid, KirOperand op)
{
    if (op.kind == KO_CONST) {
        ConstValue v = st->b->consts.items[op.konst];
        double fval = 0.0;
        if (v.kind == CV_FLOAT) {
            fval = v.f;
        } else if (v.kind == CV_INT) {
            fval = v.neg ? -(double)v.mag : (double)v.mag;
        } else {
            snprintf(st->reason, st->reason_cap, "ANE target supports only numeric float constants");
            return -1;
        }
        int d = st->next_vid++;
        ab_printf(st->ir, "CONST v%d %.9g\n", d, fval);
        return d;
    }
    if ((op.kind == KO_COPY || op.kind == KO_MOVE) &&
        op.place.base_kind == KB_LOCAL && op.place.nproj == 0 &&
        vid[op.place.base] >= 0) {
        return vid[op.place.base];
    }
    snprintf(st->reason, st->reason_cap, "ANE target requires local scalar operands (no memory indexing)");
    return -1;
}

static const char *map_binary_op(unsigned op)
{
    switch (op) {
    case BOP_ADD: case BOP_ADD_WRAP: return "add";
    case BOP_SUB: case BOP_SUB_WRAP: return "sub";
    case BOP_MUL: case BOP_MUL_WRAP: return "mul";
    case BOP_DIV:                    return "real_div";
    case BOP_GT:                     return "greater";
    case BOP_GE:                     return "greater_equal";
    case BOP_LT:                     return "less";
    case BOP_LE:                     return "less_equal";
    case BOP_EQ:                     return "equal";
    case BOP_NE:                     return "not_equal";
    default:                         return NULL;
    }
}

static const char *map_std_math_op(Compiler *c, DeclId fn, int *out_arity)
{
    const Decl *dp = decl_get(c, fn);
    const Module *mod = c->prog->modules.items[dp->module];
    if (!mod || !mod->path) return NULL;
    if (strcmp(sym_text(&c->names, mod->path), "std/math") != 0) return NULL;
    const char *nm = sym_text(&c->names, dp->name);
    if (strcmp(nm, "exp") == 0)   { *out_arity = 1; return "exp"; }
    if (strcmp(nm, "exp2") == 0)  { *out_arity = 1; return "exp2"; }
    if (strcmp(nm, "log") == 0)   { *out_arity = 1; return "log"; }
    if (strcmp(nm, "sqrt") == 0)  { *out_arity = 1; return "sqrt"; }
    if (strcmp(nm, "rsqrt") == 0) { *out_arity = 1; return "rsqrt"; }
    if (strcmp(nm, "tanh") == 0)  { *out_arity = 1; return "tanh"; }
    if (strcmp(nm, "sin") == 0)   { *out_arity = 1; return "sin"; }
    if (strcmp(nm, "cos") == 0)   { *out_arity = 1; return "cos"; }
    if (strcmp(nm, "abs") == 0)   { *out_arity = 1; return "abs"; }
    if (strcmp(nm, "floor") == 0) { *out_arity = 1; return "floor"; }
    if (strcmp(nm, "ceil") == 0)  { *out_arity = 1; return "ceil"; }
    if (strcmp(nm, "min") == 0)   { *out_arity = 2; return "minimum"; }
    if (strcmp(nm, "max") == 0)   { *out_arity = 2; return "maximum"; }
    if (strcmp(nm, "pow") == 0)   { *out_arity = 2; return "pow"; }
    return NULL;
}

static bool emit_block_stmts(AneState *st, int *vid, const KirBlock *blk)
{
    for (uint32_t si = 0; si < blk->stmts.len; si++) {
        const KirStmt *ks = &blk->stmts.items[si];
        if (ks->kind == KS_STORAGE_DEAD || ks->kind == KS_DROP)
            continue;
        if (ks->kind != KS_ASSIGN || ks->place.base_kind != KB_LOCAL || ks->place.nproj != 0) {
            snprintf(st->reason, st->reason_cap,
                     "ANE target does not support memory writes or side-effect statements");
            return false;
        }
        LocalId dst_l = ks->place.base;
        const KirOperand *ops = st->b->operands.items + ks->rv.first_op;

        if (ks->rv.kind == KR_USE || ks->rv.kind == KR_CAST) {
            if (ks->rv.nops < 1) {
                snprintf(st->reason, st->reason_cap, "malformed unary rvalue in ANE kernel");
                return false;
            }
            if (ks->rv.kind == KR_CAST &&
                !(is_ane_scalar(st->c, ks->place.type) && is_ane_scalar(st->c, ops[0].type))) {
                snprintf(st->reason, st->reason_cap,
                         "ANE target supports only f16/f32 scalar casts");
                return false;
            }
            int a = emit_operand(st, vid, ops[0]);
            if (a < 0) return false;
            vid[dst_l] = a;
        } else if (ks->rv.kind == KR_UNARY) {
            if (ks->rv.nops < 1) return false;
            int a = emit_operand(st, vid, ops[0]);
            if (a < 0) return false;
            if (ks->rv.op == UOP_NEG) {
                int d = st->next_vid++;
                vid[dst_l] = d;
                ab_printf(st->ir, "OP neg v%d v%d\n", d, a);
                st->ops_emitted++;
            } else {
                snprintf(st->reason, st->reason_cap, "unsupported unary op for ANE target");
                return false;
            }
        } else if (ks->rv.kind == KR_BINARY) {
            if (ks->rv.nops < 2) return false;
            const char *op_nm = map_binary_op(ks->rv.op);
            if (!op_nm) {
                snprintf(st->reason, st->reason_cap, "unsupported binary op for ANE target");
                return false;
            }
            int a = emit_operand(st, vid, ops[0]);
            int bv = emit_operand(st, vid, ops[1]);
            if (a < 0 || bv < 0) return false;
            int d = st->next_vid++;
            vid[dst_l] = d;
            ab_printf(st->ir, "OP %s v%d v%d v%d\n", op_nm, d, a, bv);
            st->ops_emitted++;
        } else if (ks->rv.kind == KR_CALL) {
            if (ks->rv.nops < 1 || ops[0].kind != KO_FN) {
                snprintf(st->reason, st->reason_cap, "ANE target does not support indirect calls");
                return false;
            }
            int arity = 0;
            const char *op_nm = map_std_math_op(st->c, ops[0].decl, &arity);
            if (!op_nm) {
                snprintf(st->reason, st->reason_cap,
                         "unsupported call `%s` for ANE target (supported: std/math elementwise ops)",
                         sym_text(&st->c->names, decl_get(st->c, ops[0].decl)->name));
                return false;
            }
            if (arity == 1 && ks->rv.nops >= 2) {
                int a = emit_operand(st, vid, ops[1]);
                if (a < 0) return false;
                int d = st->next_vid++;
                vid[dst_l] = d;
                ab_printf(st->ir, "OP %s v%d v%d\n", op_nm, d, a);
                st->ops_emitted++;
            } else if (arity == 2 && ks->rv.nops >= 3) {
                int a = emit_operand(st, vid, ops[1]);
                int bv = emit_operand(st, vid, ops[2]);
                if (a < 0 || bv < 0) return false;
                int d = st->next_vid++;
                vid[dst_l] = d;
                ab_printf(st->ir, "OP %s v%d v%d v%d\n", op_nm, d, a, bv);
                st->ops_emitted++;
            } else {
                snprintf(st->reason, st->reason_cap, "invalid arity for ANE math op `%s`", op_nm);
                return false;
            }
        } else {
            snprintf(st->reason, st->reason_cap,
                     "unsupported expression kind for ANE target (pure elementwise scalar math only)");
            return false;
        }
    }
    return true;
}

/* Follows a straight-line chain of KT_GOTO blocks until a single-step branch
 * arm reaches `stop_bb` (or returns its terminal block). */
static bool emit_arm_to_join(AneState *st, int *vid, BlockId start, BlockId *out_join)
{
    BlockId cur = start;
    for (uint32_t steps = 0; steps < st->b->blocks.len; steps++) {
        if (cur >= st->b->blocks.len) return false;
        const KirBlock *blk = &st->b->blocks.items[cur];
        if (!emit_block_stmts(st, vid, blk)) return false;
        if (blk->term.kind == KT_GOTO) {
            *out_join = blk->term.target;
            return true;
        }
        snprintf(st->reason, st->reason_cap,
                 "ANE target supports only simple branchless if/else expressions (no nested branches or loops)");
        return false;
    }
    return false;
}

bool ane_emit_kernel(Compiler *c, const KirProgram *kp, const KirBody *b,
                     char **out_ir, size_t *out_len,
                     char *reason, size_t reason_cap)
{
    (void)kp;
    if (b->closure || !decl_is_kernel(c, b->fn)) {
        snprintf(reason, reason_cap, "not a `kernel fn`");
        return false;
    }
    if (b->nparams == 0 || b->nparams > 8) {
        snprintf(reason, reason_cap, "ANE kernels must take 1..8 scalar f32/f16 inputs");
        return false;
    }
    if (!is_ane_scalar(c, b->locals.items[0].type)) {
        snprintf(reason, reason_cap, "ANE kernels must return `f32` or `f16` (found `%s`)",
                 type_name(c, b->locals.items[0].type));
        return false;
    }
    for (uint32_t i = 1; i <= b->nparams; i++) {
        if (!is_ane_scalar(c, b->locals.items[i].type)) {
            snprintf(reason, reason_cap, "ANE kernel parameter %u must be `f32` or `f16` (found `%s`)",
                     i, type_name(c, b->locals.items[i].type));
            return false;
        }
    }

    size_t nloc = b->locals.len;
    int *vid = malloc(nloc * sizeof *vid);
    for (size_t i = 0; i < nloc; i++) vid[i] = -1;
    for (uint32_t i = 1; i <= b->nparams; i++) vid[i] = (int)(i - 1);

    AneBuf ir = { 0 };
    ab_printf(&ir, "ANE_IR 2\nIN %u\n", b->nparams);

    AneState st = {
        .c = c, .b = b, .ir = &ir,
        .next_vid = (int)b->nparams,
        .ops_emitted = 0,
        .reason = reason, .reason_cap = reason_cap,
    };

    bool *visited = calloc(b->blocks.len, sizeof *visited);
    BlockId cur = 0;

    while (true) {
        if (cur >= b->blocks.len || visited[cur]) {
            snprintf(reason, reason_cap, "ANE target does not support loops or cyclic control flow");
            free(vid); free(visited); free(ir.data);
            return false;
        }
        visited[cur] = true;
        const KirBlock *blk = &b->blocks.items[cur];
        if (!emit_block_stmts(&st, vid, blk)) {
            free(vid); free(visited); free(ir.data);
            return false;
        }

        const KirTerm *t = &blk->term;
        if (t->kind == KT_GOTO) {
            cur = t->target;
            continue;
        }
        if (t->kind == KT_BRANCH) {
            if (t->nops < 1) {
                snprintf(reason, reason_cap, "malformed branch condition in ANE kernel");
                free(vid); free(visited); free(ir.data);
                return false;
            }
            int cond_v = emit_operand(&st, vid, b->operands.items[t->first_op]);
            if (cond_v < 0) {
                free(vid); free(visited); free(ir.data);
                return false;
            }
            int *vid_t = malloc(nloc * sizeof *vid_t);
            int *vid_f = malloc(nloc * sizeof *vid_f);
            memcpy(vid_t, vid, nloc * sizeof *vid);
            memcpy(vid_f, vid, nloc * sizeof *vid);
            BlockId join_t = 0, join_f = 0;
            bool ok = emit_arm_to_join(&st, vid_t, t->target, &join_t) &&
                      emit_arm_to_join(&st, vid_f, t->other, &join_f) &&
                      join_t == join_f;
            if (!ok) {
                if (!reason[0]) {
                    snprintf(reason, reason_cap,
                             "ANE target supports only branchless if/else diamonds with a common join");
                }
                free(vid_t); free(vid_f); free(vid); free(visited); free(ir.data);
                return false;
            }
            for (size_t li = 0; li < nloc; li++) {
                if (vid_t[li] != vid_f[li] && vid_t[li] >= 0 && vid_f[li] >= 0) {
                    int d = st.next_vid++;
                    ab_printf(&ir, "OP select v%d v%d v%d v%d\n", d, cond_v, vid_t[li], vid_f[li]);
                    vid[li] = d;
                    st.ops_emitted++;
                } else if (vid_t[li] >= 0 && vid[li] < 0) {
                    vid[li] = vid_t[li];
                } else if (vid_f[li] >= 0 && vid[li] < 0) {
                    vid[li] = vid_f[li];
                }
            }
            free(vid_t);
            free(vid_f);
            cur = join_t;
            continue;
        }
        if (t->kind == KT_RETURN) {
            break;
        }
        snprintf(reason, reason_cap, "unsupported control flow terminator for ANE target");
        free(vid); free(visited); free(ir.data);
        return false;
    }

    if (vid[0] < 0) {
        snprintf(reason, reason_cap, "ANE kernel did not produce a return value");
        free(vid); free(visited); free(ir.data);
        return false;
    }

    ab_printf(&ir, "OUT v%d\n", vid[0]);
    free(vid);
    free(visited);
    *out_ir = ir.data;
    *out_len = ir.len;
    return true;
}
