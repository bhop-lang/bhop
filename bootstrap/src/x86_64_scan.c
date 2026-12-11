/* Strip-mine a single-block, unit-stride integer scan of the form
 *   carry = predicate ? reset : max(carry, floor)
 * The predicate is independent of carry. The floor and reset may use
 * inputs from this iteration or a one-element delay of a contiguous load.
 * Every vector group first proves that its inputs fit in nonnegative i16
 * lanes. On failure it resumes at the same iteration in the original loop.
 * Leave at least one scalar iteration to define all live-out temporaries. */
#include "native.h"
#include <limits.h>
#include <string.h>

/* Symbolic execution of one lap. Intern nodes so equivalent loads and
 * address calculations compare equal after forwarding private slot stores. */
enum { SCAN_ENTRY = UINT8_MAX + 1, SCAN_EXPR_LIMIT = 192 };
typedef struct ScanExpr ScanExpr;
struct ScanExpr {
    unsigned op, ty, cond;
    uint64_t imm;
    ScanExpr *a, *b, *c;
};
typedef struct {
    Arena *arena;
    LirFunc *f;
    const LirInst **defs;
    bool *private_slot;
    ScanExpr **regs, **slots;
    ScanExpr pool[SCAN_EXPR_LIMIT];
    unsigned count;
    unsigned block, pre, induction, carry;
    ScanExpr *limit, *mask, *reset, *floor, *output, *written;
    bool invert;
} Scan;

static ScanExpr *node(Scan *s, unsigned op, unsigned ty, unsigned cond, uint64_t imm, ScanExpr *a,
                      ScanExpr *b, ScanExpr *c)
{
    for (unsigned i = 0; i < s->count; i++) {
        ScanExpr *p = &s->pool[i];
        if (p->op == op && p->ty == ty && p->cond == cond && p->imm == imm && p->a == a && p->b == b &&
            p->c == c)
            return p;
    }
    if (s->count == SCAN_EXPR_LIMIT)
        return NULL;
    ScanExpr *p = &s->pool[s->count++];
    *p = (ScanExpr){op, ty, cond, imm, a, b, c};
    return p;
}

static bool entry_slot(const ScanExpr *p, unsigned slot)
{
    return p && p->op == SCAN_ENTRY && p->imm == slot;
}

static bool is_constant(const ScanExpr *p, uint64_t n)
{
    return p && p->op == LI_CONST && p->imm == n;
}

static bool analyze_iteration(Scan *s)
{
    const LirBlock *block = &s->f->blocks.items[s->block];
    for (unsigned i = 0; i < block->insts.len; i++) {
        const LirInst *in = &block->insts.items[i];
        ScanExpr *a = s->regs[in->a], *b = s->regs[in->b], *p = NULL;
        if ((in->a && !a) || (in->b && !b))
            return false;
        switch (in->op) {
        case LI_SLOT_ADDR:
            if (in->imm)
                return false;
            p = node(s, in->op, in->ty, 0, in->slot, NULL, NULL, NULL);
            break;
        case LI_CONST:
            p = node(s, in->op, in->ty, 0, in->imm, NULL, NULL, NULL);
            break;
        case LI_LOAD:
            if (a->op == LI_SLOT_ADDR) {
                if (!s->private_slot[a->imm])
                    return false;
                p = s->slots[a->imm];
                if (!p)
                    p = node(s, SCAN_ENTRY, in->ty, 0, a->imm, NULL, NULL, NULL);
            } else {
                if (in->ty != LT_I32 || s->output)
                    return false;
                p = node(s, LI_LOAD, LT_I32, 0, 0, a, NULL, NULL);
            }
            break;
        case LI_STORE:
            if (a->op == LI_SLOT_ADDR) {
                if (!s->private_slot[a->imm] || b->ty != in->ty)
                    return false;
                s->slots[a->imm] = b;
            } else {
                if (s->output || in->ty != LT_I32)
                    return false;
                s->output = a;
                s->written = b;
            }
            continue;
        case LI_SELECT: {
            if (in->nargs != 1 || !s->regs[s->f->call_args.items[in->first_arg]])
                return false;
            p = node(s, in->op, in->ty, 0, 0, a, b, s->regs[s->f->call_args.items[in->first_arg]]);
            break;
        }
        case LI_ADD:
        case LI_MUL:
        case LI_AND:
        case LI_OR:
        case LI_XOR:
        case LI_ICMP:
            p = node(s, in->op, in->ty, in->cond, in->src_ty, a, b, NULL);
            break;
        default:
            return false;
        }
        if (!p || !in->dst || s->defs[in->dst] != in || p->ty != in->ty)
            return false;
        s->regs[in->dst] = p;
    }
    return true;
}

/* Can a pointer from this stack slot reach anything except address
 * arithmetic and memory access through the resulting address? Reject a
 * multiply-defined pointer even if only one definition is derived here. */
static bool array_is_private(Scan *s, unsigned slot)
{
    const LirFunc *f = s->f;
    bool *derived = arena_alloc(s->arena, (f->nvregs + 1) * sizeof *derived);
    memset(derived, 0, (f->nvregs + 1) * sizeof *derived);
    bool changed;
    do {
        changed = false;
        for (unsigned j = 0; j < f->blocks.len; j++) {
            const LirBlock *block = &f->blocks.items[j];
            for (unsigned k = 0; k < block->insts.len; k++) {
                const LirInst *v = &block->insts.items[k];
                if ((v->op == LI_SLOT_ADDR && v->slot == slot) ||
                    (v->op == LI_ADD && v->ty == LT_PTR && (derived[v->a] || derived[v->b]))) {
                    if (s->defs[v->dst] != v)
                        return false;
                    if (!derived[v->dst]) {
                        derived[v->dst] = true;
                        changed = true;
                    }
                    continue;
                }
                if (derived[v->b] ||
                    (derived[v->a] && v->op != LI_LOAD && v->op != LI_STORE && v->op != LI_MEMZERO))
                    return false;
                for (unsigned q = 0; q < v->nargs; q++)
                    if (derived[f->call_args.items[v->first_arg + q]])
                        return false;
            }
            if (derived[block->term.val] || derived[block->term.val2])
                return false;
        }
    } while (changed);
    return true;
}

typedef struct {
    ScanExpr *base;
    unsigned offset;
} ScanStream;
static bool contiguous_stream(Scan *s, ScanExpr *p, ScanStream *out)
{
    if (!p || p->op != LI_ADD || p->ty != LT_PTR)
        return false;
    ScanExpr *base = p->a, *scale = p->b;
    if (base->ty != LT_PTR) {
        base = p->b;
        scale = p->a;
    }
    if ((base->op != LI_SLOT_ADDR && base->op != SCAN_ENTRY) || base->ty != LT_PTR ||
        (base->op == SCAN_ENTRY && s->slots[base->imm]) || scale->op != LI_MUL || scale->ty != LT_I64)
        return false;
    ScanExpr *index = is_constant(scale->a, 4) ? scale->b : is_constant(scale->b, 4) ? scale->a : NULL;
    unsigned off = 0;
    if (index && index->op == LI_ADD && index->ty == LT_I64) {
        ScanExpr *c = index->a->op == LI_CONST ? index->a : index->b;
        if (c->op != LI_CONST || c->imm > UINT32_MAX / 4)
            return false;
        off = (unsigned)c->imm;
        index = index->a == c ? index->b : index->a;
    }
    if (!entry_slot(index, s->induction))
        return false;
    if (base->op == LI_SLOT_ADDR &&
        (s->limit->op != LI_CONST || s->limit->imm > s->f->slots.items[base->imm].size / 4 ||
         off > s->f->slots.items[base->imm].size / 4 - s->limit->imm))
        return false;
    *out = (ScanStream){base, off};
    return true;
}

static bool maximum(ScanExpr *p, unsigned slot, ScanExpr **floor)
{
    if (p->op != LI_SELECT || p->ty != LT_I32 || p->c->op != LI_ICMP || p->c->imm != LT_I32)
        return false;
    ScanExpr *cmp = p->c;
    bool greater = cmp->cond == LC_SGT || cmp->cond == LC_SGE;
    if (!greater && cmp->cond != LC_SLT && cmp->cond != LC_SLE)
        return false;
    if (p->a != (greater ? cmp->a : cmp->b) || p->b != (greater ? cmp->b : cmp->a))
        return false;
    if (entry_slot(p->a, slot)) {
        *floor = p->b;
        return true;
    }
    if (entry_slot(p->b, slot)) {
        *floor = p->a;
        return true;
    }
    return false;
}

static bool recognize_scan(Scan *s)
{
    LirFunc *f = s->f;
    const LirBlock *block = &f->blocks.items[s->block];
    if (block->term.kind != LTERM_BR || block->term.target != s->block || block->term.other == s->block ||
        !s->block || block->insts.len > SCAN_EXPR_LIMIT)
        return false;
    unsigned preds = 0;
    for (unsigned b = 0; b < f->blocks.len; b++) {
        if (b == s->block)
            continue;
        const LirTerm *t = &f->blocks.items[b].term;
        if (t->kind == LTERM_BR && (t->target == s->block || t->other == s->block))
            return false;
        if (t->kind == LTERM_JMP && t->target == s->block) {
            s->pre = b;
            preds++;
        }
    }
    if (preds != 1 || !analyze_iteration(s))
        return false;
    ScanExpr *test = s->regs[block->term.val];
    if (!test || test->op != LI_ICMP || test->cond != LC_ULT || test->imm != LT_I64 ||
        test->a->op != LI_ADD || test->a->ty != LT_I64)
        return false;
    ScanExpr *iv = is_constant(test->a->a, 1) ? test->a->b : is_constant(test->a->b, 1) ? test->a->a : NULL;
    if (!iv || iv->op != SCAN_ENTRY || s->slots[iv->imm] != test->a)
        return false;
    s->induction = iv->imm;
    s->limit = test->b;
    if (s->limit->op != LI_CONST || s->limit->imm < 16 || s->limit->imm > UINT32_MAX)
        return false;
    for (unsigned i = 0; i < f->slots.len; i++) {
        ScanExpr *val = s->slots[i];
        if (!val || val->op != LI_SELECT || val->ty != LT_I32)
            continue;
        if (s->output && s->written != val)
            continue;
        ScanExpr *floor;
        bool invert = maximum(val->a, i, &floor);
        if (!invert && !maximum(val->b, i, &floor))
            continue;
        if (s->floor)
            return false;
        s->carry = i;
        s->floor = floor;
        s->mask = val->c;
        s->reset = invert ? val->b : val->a;
        s->invert = invert;
    }
    if (!s->floor || s->mask->op != LI_ICMP)
        return false;
    ScanStream dest = {0};
    if (s->output && (!contiguous_stream(s, s->output, &dest) || dest.base->op != LI_SLOT_ADDR ||
                      !array_is_private(s, dest.base->imm)))
        return false;
    for (unsigned i = 0; i < s->count; i++) {
        ScanExpr *p = &s->pool[i];
        if (p->op == LI_LOAD) {
            ScanStream src;
            if (!contiguous_stream(s, p->a, &src) || (dest.base == src.base && dest.offset != src.offset))
                return false;
        }
        /* Every carried value other than the index and accumulator must be
         * a one-element delay of an otherwise independent contiguous input stream. */
        if (p->op == SCAN_ENTRY && s->slots[p->imm] && s->slots[p->imm]->ty != p->ty)
            return false;
        if (p->op == SCAN_ENTRY && s->slots[p->imm] && p->imm != s->induction && p->imm != s->carry &&
            s->slots[p->imm]->op != LI_LOAD)
            return false;
    }
    return true;
}

typedef struct {
    bool packed, full_width_value, input;
    unsigned max_value;
    LirVReg packed_value, lanes[2];
    unsigned home;
} VectorValue;
typedef struct {
    Scan *s;
    Arena *arena;
    VectorValue values[SCAN_EXPR_LIMIT];
    unsigned block, bits, carry_home;
    LirVReg index, scale;
} ScanBuilder;
static VectorValue *value_info(ScanBuilder *b, ScanExpr *p)
{
    return &b->values[p - b->s->pool];
}

/* Mark the expressions that can be evaluated on eight nonnegative words.
 * Check the independent predicate at full width. */
static bool supported(ScanBuilder *b, ScanExpr *p, bool packed)
{
    Scan *s = b->s;
    VectorValue *v = value_info(b, p);
    if (packed ? v->packed : v->full_width_value)
        return true;
    if (packed)
        v->packed = true;
    else
        v->full_width_value = true;
    switch (p->op) {
    case LI_CONST:
        return p->ty == LT_I32 && (!packed || p->imm <= 32767);
    case LI_LOAD:
        if (packed)
            v->input = true;
        return true;
    case SCAN_ENTRY:
        if (p->ty != LT_I32 || p->imm == s->carry || p->imm == s->induction)
            return false;
        if (!s->slots[p->imm])
            return true;
        if (!packed || s->slots[p->imm]->op != LI_LOAD)
            return false;
        return supported(b, s->slots[p->imm], true);
    case LI_ADD:
        if (p->ty != LT_I32)
            return false;
        break;
    case LI_AND:
    case LI_OR:
    case LI_XOR:
        if (packed || p->ty != LT_I32)
            return false;
        break;
    case LI_ICMP:
        if (packed || p->imm != LT_I32 || (p->cond != LC_EQ && p->cond != LC_NE))
            return false;
        break;
    default:
        return false;
    }
    return supported(b, p->a, packed) && supported(b, p->b, packed);
}

static bool choose_lane_range(ScanBuilder *b)
{
    Scan *s = b->s;
    if (!supported(b, s->mask, false) || !supported(b, s->reset, true) || !supported(b, s->floor, true))
        return false;
    /* Require every carried delay (also one used only by the retained scalar
     * tail) to be restored from the last successful group. */
    bool memory_input = false;
    for (unsigned i = 0; i < s->count; i++) {
        ScanExpr *p = &s->pool[i];
        if (p->op == SCAN_ENTRY && p->imm != s->carry && p->imm != s->induction && s->slots[p->imm] &&
            !supported(b, p, true))
            return false;
        if (p->op == LI_LOAD)
            memory_input = true;
    }
    if (!memory_input)
        return false;
    for (unsigned bits = 15; bits; bits--) {
        bool ok = true;
        for (unsigned i = 0; i < s->count; i++) {
            ScanExpr *p = &s->pool[i];
            VectorValue *v = value_info(b, p);
            if (!v->packed)
                continue;
            if (p->op == LI_CONST)
                v->max_value = p->imm;
            else if (p->op == LI_ADD)
                v->max_value = value_info(b, p->a)->max_value + value_info(b, p->b)->max_value;
            else
                v->max_value = (1U << bits) - 1;
            if (v->max_value > 32767) {
                ok = false;
                break;
            }
        }
        if (ok) {
            b->bits = bits;
            return true;
        }
    }
    return false;
}

static LirVReg instruction(ScanBuilder *b, unsigned op, unsigned ty, LirVReg a, LirVReg z, unsigned src_ty,
                           unsigned cond, uint64_t imm)
{
    LirFunc *f = b->s->f;
    LirInst in = {.op = op, .ty = ty, .a = a, .b = z, .src_ty = src_ty, .cond = cond, .imm = imm};
    if (op != LI_STORE)
        in.dst = ++f->nvregs;
    if (op == LI_SLOT_ADDR) {
        in.slot = imm;
        in.imm = 0;
    }
    vec_push(b->arena, &f->blocks.items[b->block].insts, in);
    return in.dst;
}

static LirVReg op(ScanBuilder *b, unsigned opcode, unsigned ty, LirVReg x, LirVReg y)
{
    return instruction(b, opcode, ty, x, y, 0, 0, 0);
}

static LirVReg constant(ScanBuilder *b, unsigned ty, uint64_t n)
{
    return instruction(b, LI_CONST, ty, 0, 0, 0, 0, n);
}

static LirVReg slot_address(ScanBuilder *b, unsigned s)
{
    return instruction(b, LI_SLOT_ADDR, LT_PTR, 0, 0, 0, 0, s);
}

static LirVReg read_slot(ScanBuilder *b, unsigned s, unsigned ty)
{
    return op(b, LI_LOAD, ty, slot_address(b, s), 0);
}

static void write_slot(ScanBuilder *b, unsigned s, unsigned ty, LirVReg x)
{
    op(b, LI_STORE, ty, slot_address(b, s), x);
}

static LirVReg vector_op(ScanBuilder *b, unsigned o, LirVReg x, LirVReg y)
{
    return op(b, o, LT_V128, x, y);
}

static LirVReg broadcast(ScanBuilder *b, unsigned ty, LirVReg x)
{
    return instruction(b, LI_VDUP, LT_V128, x, 0, ty, 0, 0);
}

static LirVReg shift(ScanBuilder *b, unsigned o, LirVReg x, unsigned n)
{
    return instruction(b, o, LT_V128, x, 0, 0, 0, n);
}

static LirVReg cmp(ScanBuilder *b, unsigned ty, unsigned cond, LirVReg x, LirVReg y)
{
    return instruction(b, LI_ICMP, LT_I8, x, y, ty, cond, 0);
}

static void branch(ScanBuilder *b, LirVReg v, unsigned yes, unsigned no)
{
    b->s->f->blocks.items[b->block].term = (LirTerm){.kind = LTERM_BR, .val = v, .target = yes, .other = no};
}

static unsigned vector_home(ScanBuilder *b)
{
    LirFunc *f = b->s->f;
    vec_push(b->arena, &f->slots, ((LirSlot){.size = 16, .align = 16}));
    return f->slots.len - 1;
}

static LirVReg lane_address(ScanBuilder *b, ScanExpr *p, unsigned half)
{
    ScanStream src = {0};
    contiguous_stream(b->s, p, &src);
    LirVReg base =
        src.base->op == SCAN_ENTRY ? read_slot(b, src.base->imm, LT_PTR) : slot_address(b, src.base->imm);
    LirVReg offset = b->scale;
    uint64_t disp = ((uint64_t)src.offset + half * 4) * 4;
    if (disp)
        offset = op(b, LI_ADD, LT_I64, offset, constant(b, LT_I64, disp));
    return op(b, LI_ADD, LT_PTR, base, offset);
}

static LirVReg full_width_value(ScanBuilder *b, ScanExpr *p, unsigned half)
{
    VectorValue *v = value_info(b, p);
    if (v->lanes[half])
        return v->lanes[half];
    LirVReg out;
    if (p->op == LI_CONST)
        out = broadcast(b, LT_I32, constant(b, LT_I32, p->imm));
    else if (p->op == SCAN_ENTRY)
        out = broadcast(b, LT_I32, read_slot(b, p->imm, LT_I32));
    else if (p->op == LI_LOAD)
        out = op(b, LI_LOAD, LT_V128, lane_address(b, p->a, half), 0);
    else {
        unsigned o = p->op == LI_ICMP  ? LI_VEQ_I32
                     : p->op == LI_AND ? LI_VAND
                     : p->op == LI_OR  ? LI_VOR
                     : p->op == LI_XOR ? LI_VXOR
                                       : LI_VADD;
        out = instruction(b, o, LT_V128, full_width_value(b, p->a, half), full_width_value(b, p->b, half),
                          LT_I32, 0, 0);
        if (p->op == LI_ICMP && p->cond == LC_NE)
            out = vector_op(b, LI_VXOR, out, vector_op(b, LI_VEQ_I32, out, out));
    }
    return v->lanes[half] = out;
}

static LirVReg packed_value(ScanBuilder *b, ScanExpr *p)
{
    VectorValue *v = value_info(b, p);
    if (v->packed_value)
        return v->packed_value;
    if (p->op == LI_CONST)
        return v->packed_value = broadcast(b, LT_I16, constant(b, LT_I32, p->imm));
    if (p->op == SCAN_ENTRY) {
        ScanExpr *next = b->s->slots[p->imm];
        if (!next)
            return v->packed_value = broadcast(b, LT_I16, read_slot(b, p->imm, LT_I32));
        LirVReg left = shift(b, LI_VSHL_BYTES, packed_value(b, next), 2),
                right = shift(b, LI_VSHR_BYTES, read_slot(b, v->home, LT_V128), 14);
        return v->packed_value = vector_op(b, LI_VOR, left, right);
    }
    return v->packed_value =
               instruction(b, LI_VADD, LT_V128, packed_value(b, p->a), packed_value(b, p->b), LT_I16, 0, 0);
}

static void lower_scan(ScanBuilder *b)
{
    Scan *s = b->s;
    LirFunc *f = s->f;
    unsigned gate = f->blocks.len, check = gate + 1, apply = gate + 2, resume = gate + 3;
    for (unsigned i = 0; i < 4; i++)
        vec_push(b->arena, &f->blocks, ((LirBlock){0}));
    f->blocks.items[s->pre].term.target = gate;
    b->block = gate;
    b->carry_home = vector_home(b);
    LirVReg carry = read_slot(b, s->carry, LT_I32);
    write_slot(b, b->carry_home, LT_V128, broadcast(b, LT_I16, carry));
    LirVReg valid = cmp(b, LT_I32, LC_ULT, carry, constant(b, LT_I32, 32768));
    for (unsigned i = 0; i < s->count; i++) {
        ScanExpr *p = &s->pool[i];
        VectorValue *v = value_info(b, p);
        if (!v->packed || p->op != SCAN_ENTRY)
            continue;
        LirVReg start = read_slot(b, p->imm, LT_I32);
        valid =
            op(b, LI_AND, LT_I8, valid, cmp(b, LT_I32, LC_ULT, start, constant(b, LT_I32, 1u << b->bits)));
        if (s->slots[p->imm]) {
            v->home = vector_home(b);
            write_slot(b, v->home, LT_V128, broadcast(b, LT_I16, start));
        }
    }
    LirVReg last = constant(b, LT_I64, s->limit->imm - 8);
    branch(b, op(b, LI_AND, LT_I8, valid, cmp(b, LT_I64, LC_ULT, read_slot(b, s->induction, LT_I64), last)),
           check, s->block);
    b->block = check;
    b->index = read_slot(b, s->induction, LT_I64);
    b->scale = op(b, LI_MUL, LT_I64, b->index, constant(b, LT_I64, 4));
    LirVReg bits = 0;
    for (unsigned i = 0; i < s->count; i++) {
        ScanExpr *p = &s->pool[i];
        VectorValue *v = value_info(b, p);
        if (!v->input)
            continue;
        LirVReg lo = full_width_value(b, p, 0), hi = full_width_value(b, p, 1);
        LirVReg both = vector_op(b, LI_VOR, lo, hi);
        bits = bits ? vector_op(b, LI_VOR, bits, both) : both;
        v->packed_value = vector_op(b, LI_VPACK_I32_I16, lo, hi);
    }
    LirVReg good = 0;
    if (bits)
        good = vector_op(b, LI_VEQ_I32, shift(b, LI_VLSHR_I32, bits, b->bits), vector_op(b, LI_VZERO, 0, 0));
    LirVReg mask =
        vector_op(b, LI_VPACK_I32_I16, full_width_value(b, s->mask, 0), full_width_value(b, s->mask, 1));
    if (s->invert)
        mask = vector_op(b, LI_VXOR, mask, vector_op(b, LI_VEQ_I32, mask, mask));
    LirVReg yes = packed_value(b, s->reset), no = packed_value(b, s->floor);
    LirVReg val = vector_op(b, LI_VOR, vector_op(b, LI_VAND, mask, yes), vector_op(b, LI_VANDNOT, mask, no));
    /* Compose two adjacent segments. A reset in the right segment
     * discards the incoming maximum. Zero is neutral under the guard. */
    for (unsigned bytes = 2; bytes <= 8; bytes *= 2) {
        val = vector_op(b, LI_VMAX_I16, val,
                        vector_op(b, LI_VANDNOT, mask, shift(b, LI_VSHL_BYTES, val, bytes)));
        mask = vector_op(b, LI_VOR, mask, shift(b, LI_VSHL_BYTES, mask, bytes));
    }
    val =
        vector_op(b, LI_VMAX_I16, val, vector_op(b, LI_VANDNOT, mask, read_slot(b, b->carry_home, LT_V128)));
    if (good)
        branch(b, cmp(b, LT_I32, LC_EQ, op(b, LI_VSIGN_MASK_I32, LT_I32, good, 0), constant(b, LT_I32, 15)),
               apply, resume);
    else
        f->blocks.items[check].term = (LirTerm){.kind = LTERM_JMP, .target = apply};
    b->block = apply;
    if (s->output) {
        for (unsigned h = 0; h < 2; h++)
            op(b, LI_STORE, LT_V128, lane_address(b, s->output, h),
               vector_op(b, h ? LI_VZIP_HI_I16 : LI_VZIP_LO_I16, val, vector_op(b, LI_VZERO, 0, 0)));
    }
    write_slot(b, b->carry_home, LT_V128, vector_op(b, LI_VDUP_LAST_I16, val, 0));
    for (unsigned i = 0; i < s->count; i++) {
        ScanExpr *p = &s->pool[i];
        VectorValue *v = value_info(b, p);
        if (v->home)
            write_slot(b, v->home, LT_V128, packed_value(b, s->slots[p->imm]));
    }
    LirVReg end = op(b, LI_ADD, LT_I64, b->index, constant(b, LT_I64, 8));
    write_slot(b, s->induction, LT_I64, end);
    branch(b, cmp(b, LT_I64, LC_ULT, end, last), check, resume);
    b->block = resume;
    write_slot(b, s->carry, LT_I32, op(b, LI_VLAST_U16, LT_I32, read_slot(b, b->carry_home, LT_V128), 0));
    for (unsigned i = 0; i < s->count; i++) {
        ScanExpr *p = &s->pool[i];
        VectorValue *v = value_info(b, p);
        if (v->home)
            write_slot(b, p->imm, LT_I32, op(b, LI_VLAST_U16, LT_I32, read_slot(b, v->home, LT_V128), 0));
    }
    f->blocks.items[resume].term = (LirTerm){.kind = LTERM_JMP, .target = s->block};
}

/* A checked forward byte copy in the rotated range-loop form:
 *   dst[i] = src[offset + i]; if (i == last) break; i++;
 * Prove the bounds and the absence of a loop-carried dependence within
 * each vector. Keep the final iteration scalar, including its live-outs. */
typedef struct {
    unsigned body, latch, pre, index;
    const LirInst *limit, *offset, *source, *source_len, *dest, *dest_len;
} ByteCopy;

static bool private_load(const Scan *s, const LirInst *in, unsigned ty)
{
    if (!in || in->op != LI_LOAD || in->ty != ty) return false;
    const LirInst *addr = s->defs[in->a];
    return addr && addr->op == LI_SLOT_ADDR && !addr->imm && s->private_slot[addr->slot];
}

static bool copy_bound(const Scan *s, const LirInst *in)
{
    return in && ((in->op == LI_CONST && in->ty == LT_I64) || private_load(s, in, LT_I64));
}

static bool copy_operands_local(const Scan *s, const ByteCopy *copy, const unsigned *owners)
{
    /* A hoisted load can represent a snapshot of a subsequently changed
     * slot. Only rematerialize constants and slot addresses across blocks.
     * The scalar tail executes the body, but may skip the original latch. */
    for (unsigned j = 0; j < s->f->blocks.len; j++) {
        const LirBlock *block = &s->f->blocks.items[j];
        if (j != copy->latch && (owners[block->term.val] == copy->latch + 1 ||
                                 owners[block->term.val2] == copy->latch + 1)) return false;
        for (unsigned k = 0; k < block->insts.len; k++) {
            const LirInst *in = &block->insts.items[k];
            if (j == copy->latch && in->dst && s->defs[in->dst] != in) return false;
            for (unsigned i = 0; i < 2 + in->nargs; i++) {
                LirVReg r = i == 0 ? in->a : i == 1 ? in->b : s->f->call_args.items[in->first_arg + i - 2];
                if (!r) continue;
                if (j != copy->latch && owners[r] == copy->latch + 1) return false;
                if (j != copy->body && j != copy->latch) continue;
                const LirInst *def = s->defs[r];
                if (!def || (owners[r] != j + 1 && def->op != LI_CONST && def->op != LI_SLOT_ADDR))
                    return false;
            }
        }
    }
    return true;
}

static bool recognize_copy(Scan *s, ByteCopy *copy, const unsigned *owners)
{
    LirFunc *f = s->f;
    const LirInst **defs = s->defs;
    const LirBlock *body = &f->blocks.items[copy->body], *latch = &f->blocks.items[copy->latch];
    const LirInst *test = defs[body->term.val];
    if (!test || test->op != LI_ICMP || test->src_ty != LT_I64 || test->cond != LC_EQ ||
        !private_load(s, defs[test->a], LT_I64) || !private_load(s, defs[test->b], LT_I64)) return false;
    copy->index = defs[defs[test->a]->a]->slot;
    copy->limit = defs[test->b];
    const LirInst *inc = NULL, *step = NULL;
    for (unsigned i = 0; i < latch->insts.len; i++) {
        const LirInst *in = &latch->insts.items[i];
        if (in->op == LI_STORE && !step) step = in;
        else if (in->op == LI_ADD && !inc) inc = in;
        else if (in->op != LI_SLOT_ADDR && in->op != LI_CONST && !private_load(s, in, in->ty)) return false;
    }
    if (!step || !inc || step->b != inc->dst || step->ty != LT_I64 || inc->ty != LT_I64 ||
        !defs[step->a] || defs[step->a]->op != LI_SLOT_ADDR || defs[step->a]->imm ||
        defs[step->a]->slot != copy->index || !private_load(s, defs[inc->a], LT_I64) ||
        defs[defs[inc->a]->a]->slot != copy->index || !defs[inc->b] ||
        defs[inc->b]->op != LI_CONST || defs[inc->b]->imm != 1) return false;

    const LirInst *read_check = NULL, *write_check = NULL, *store = NULL, *index = NULL, *byte_load = NULL;
    for (unsigned i = 0; i < body->insts.len; i++) {
        const LirInst *in = &body->insts.items[i];
        if (in->op == LI_CHECK_BOUNDS && !read_check) read_check = in;
        else if (in->op == LI_CHECK_BOUNDS && !write_check) write_check = in;
        else if (in->op == LI_STORE && !store && in->ty == LT_I8) store = in;
        else if (in->op == LI_ADD_OVF && !index && in->ty == LT_I64 && !in->cond) index = in;
        else if (in->op == LI_LOAD && !private_load(s, in, in->ty)) {
            if (byte_load || in->ty != LT_I8) return false;
            byte_load = in;
        } else if (in->op != LI_CONST && in->op != LI_SLOT_ADDR && in->op != LI_ADD &&
                   in->op != LI_ICMP && in->op != LI_LOAD) return false;
    }
    if (!store || !byte_load || !read_check || !write_check || !index || store->b != byte_load->dst ||
        read_check->a != index->dst || write_check->a != test->a || index->b != test->a) return false;
    const LirInst *src_addr = defs[byte_load->a], *dst_addr = defs[store->a];
    if (!src_addr || !dst_addr || src_addr->op != LI_ADD || dst_addr->op != LI_ADD ||
        src_addr->ty != LT_PTR || dst_addr->ty != LT_PTR || src_addr->b != index->dst ||
        dst_addr->b != test->a) return false;
    copy->source = defs[src_addr->a];
    copy->dest = defs[dst_addr->a];
    copy->offset = defs[index->a];
    copy->source_len = defs[read_check->b];
    copy->dest_len = defs[write_check->b];
    if (!private_load(s, copy->source, LT_PTR) || !private_load(s, copy->offset, LT_I64) ||
        !copy_bound(s, copy->source_len) || !copy_bound(s, copy->dest_len) || !copy->dest) return false;
    if (copy->dest->op == LI_SLOT_ADDR) {
        if (copy->dest->imm || copy->dest_len->op != LI_CONST ||
            copy->dest_len->imm > f->slots.items[copy->dest->slot].size) return false;
    } else if (!private_load(s, copy->dest, LT_PTR)) return false;
    const LirInst *inputs[] = {copy->limit, copy->offset, copy->source, copy->dest, copy->source_len, copy->dest_len};
    for (unsigned i = 0; i < sizeof inputs / sizeof *inputs; i++) {
        const LirInst *in = inputs[i];
        if (in->op == LI_LOAD && defs[in->a]->slot == copy->index) return false;
    }
    copy->pre = UINT_MAX;
    for (unsigned j = 0; j < f->blocks.len; j++) {
        const LirTerm *t = &f->blocks.items[j].term;
        if (t->kind != LTERM_BR && t->kind != LTERM_JMP) continue;
        if (j != copy->body && (t->target == copy->latch || (t->kind == LTERM_BR && t->other == copy->latch)))
            return false;
        if (j != copy->latch && (t->target == copy->body || (t->kind == LTERM_BR && t->other == copy->body))) {
            if (t->kind != LTERM_JMP || copy->pre != UINT_MAX) return false;
            copy->pre = j;
        }
    }
    return copy->pre != UINT_MAX && copy_operands_local(s, copy, owners);
}

static LirVReg copy_input(ScanBuilder *b, const LirInst *in)
{
    if (in->op == LI_CONST) return constant(b, in->ty, in->imm);
    if (in->op == LI_SLOT_ADDR) return slot_address(b, in->slot);
    return read_slot(b, b->s->defs[in->a]->slot, in->ty);
}

static void lower_copy(ScanBuilder *b, const ByteCopy *copy)
{
    LirFunc *f = b->s->f;
    unsigned gate = f->blocks.len, fast = gate + 1, check = gate + 2;
    for (unsigned i = 0; i < 3; i++) vec_push(b->arena, &f->blocks, ((LirBlock){0}));
    f->blocks.items[copy->pre].term.target = gate;
    b->block = gate;
    LirVReg i = read_slot(b, copy->index, LT_I64), last = copy_input(b, copy->limit);
    LirVReg off = copy_input(b, copy->offset), width = constant(b, LT_I64, 16);
    branch(b, cmp(b, LT_I64, LC_UGE, op(b, LI_SUB, LT_I64, last, i), width), check, copy->body);
    b->block = check;
    LirVReg top = op(b, LI_ADD, LT_I64, off, last);
    LirVReg ok = cmp(b, LT_I64, LC_ULE, last, copy_input(b, copy->dest_len));
    ok = op(b, LI_AND, LT_I8, ok, cmp(b, LT_I64, LC_ULT, i, last));
    ok = op(b, LI_AND, LT_I8, ok, cmp(b, LT_I64, LC_UGE, top, off));
    ok = op(b, LI_AND, LT_I8, ok, cmp(b, LT_I64, LC_ULE, top, copy_input(b, copy->source_len)));
    LirVReg src = op(b, LI_ADD, LT_PTR, copy_input(b, copy->source), op(b, LI_ADD, LT_I64, off, i));
    LirVReg dst = op(b, LI_ADD, LT_PTR, copy_input(b, copy->dest), i);
    /* Forward copies with dst 1..15 bytes ahead must observe earlier stores. */
    ok = op(b, LI_AND, LT_I8, ok, cmp(b, LT_I64, LC_UGE, op(b, LI_SUB, LT_I64, dst, src), width));
    branch(b, ok, fast, copy->body);
    b->block = fast;
    i = read_slot(b, copy->index, LT_I64);
    src = op(b, LI_ADD, LT_PTR, copy_input(b, copy->source), op(b, LI_ADD, LT_I64, off, i));
    dst = op(b, LI_ADD, LT_PTR, copy_input(b, copy->dest), i);
    op(b, LI_STORE, LT_V128, dst, op(b, LI_LOAD, LT_V128, src, 0));
    LirVReg end = op(b, LI_ADD, LT_I64, i, width);
    write_slot(b, copy->index, LT_I64, end);
    branch(b, cmp(b, LT_I64, LC_UGE, op(b, LI_SUB, LT_I64, last, end), width), fast, copy->body);
}

static void scan_loops(Arena *arena, LirFunc *f)
{
    unsigned nb = f->blocks.len;
    for (unsigned j = 1; j < nb; j++) {
        LirBlock *loop = &f->blocks.items[j];
        if (loop->term.kind != LTERM_BR || loop->insts.len > SCAN_EXPR_LIMIT) continue;
        bool copy = loop->term.target != j && loop->term.other != j && loop->term.target != loop->term.other;
        if (copy) {
            const LirTerm *latch = &f->blocks.items[loop->term.other].term;
            if (latch->kind != LTERM_JMP || latch->target != j) continue;
            bool stores_byte = false;
            for (unsigned k = 0; k < loop->insts.len; k++) {
                const LirInst *in = &loop->insts.items[k];
                if (in->op == LI_STORE && in->ty == LT_I8) stores_byte = true;
            }
            if (!stores_byte) continue;
        } else {
            if (loop->term.target != j) continue;
            unsigned selects = 0;
            for (unsigned k = 0; k < loop->insts.len; k++)
                if (loop->insts.items[k].op == LI_SELECT) selects++;
            if (selects < 2) continue;
        }
        Arena scratch = {0};
        Scan s = {.arena = &scratch, .f = f, .block = j};
        size_t nv = (size_t)f->nvregs + 1;
        s.defs = arena_alloc(&scratch, nv * sizeof *s.defs);
        unsigned *owners = copy ? arena_alloc(&scratch, nv * sizeof *owners) : NULL;
        bool *seen = arena_alloc(&scratch, nv * sizeof *seen);
        for (unsigned b = 0; b < f->blocks.len; b++)
            for (unsigned k = 0; k < f->blocks.items[b].insts.len; k++) {
                const LirInst *in = &f->blocks.items[b].insts.items[k];
                if (in->dst) {
                    s.defs[in->dst] = seen[in->dst] ? NULL : in;
                    seen[in->dst] = true;
                    if (owners) owners[in->dst] = b + 1;
                }
            }
        s.private_slot = lir_private_scalar_slots(&scratch, f, s.defs);
        ScanBuilder builder = {.s = &s, .arena = arena};
        if (copy) {
            ByteCopy transfer = {.body = j, .latch = loop->term.other};
            if (recognize_copy(&s, &transfer, owners)) lower_copy(&builder, &transfer);
        } else {
            s.regs = arena_alloc(&scratch, nv * sizeof *s.regs);
            s.slots = arena_alloc(&scratch, ((size_t)f->slots.len + 1) * sizeof *s.slots);
            if (recognize_scan(&s) && choose_lane_range(&builder)) lower_scan(&builder);
        }
        arena_release(&scratch);
    }
}

void x86_64_vectorize_scans(Arena *arena, LirProgram *program)
{
    for (unsigned i = 0; i < program->funcs.len; i++)
        scan_loops(arena, program->funcs.items[i]);
}
