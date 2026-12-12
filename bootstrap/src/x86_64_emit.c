/* Linux SysV AMD64 emitter. Register allocation covers nonescaping scalar
 * slots across the CFG and single-definition temporaries within a block. */
#include "native.h"

#include <limits.h>
#include <string.h>

typedef struct Jump {
    uint32_t disp;
    LirBlockId target;
} Jump;

typedef struct PanicBranch {
    uint32_t disp;
    const LirInst *site;
    const char *kind;
} PanicBranch;

typedef struct Address {
    LirVReg base, index;
    int32_t disp;
    unsigned scale;  /* log2 of the index multiplier */
} Address;

typedef struct FlagTest {
    LirVReg value, mask;
    bool indexed;
} FlagTest;

typedef struct X86 {
    Compiler *c;
    NativeObj *obj;
    const LirProgram *program;
    const LirFunc *fn;
    const LirInst **remat;
    unsigned *uses;
    bool *word_access;
    Address *addresses;
    Address *load_operand;
    const LirInst **conditions;
    FlagTest *tests;
    bool *folded;
    LirVReg *vror16_src;
    uint8_t *clean_width; /* width to which a GPR result was zero-extended */
    unsigned *mask_slots;
    unsigned *mask_group;
    uint8_t *mask_regs;
    uint8_t *broadcast_slot, *broadcast_use;
    unsigned first_broadcast_reg;
    uint8_t *phys;
    uint8_t *xmm_phys;
    uint8_t *slot_phys, *vector_slot_phys;
    const uint8_t *loop_depth;
    const bool *is_cold;
    const uint32_t *v_spill_cost;
    const uint8_t *v_max_depth;
    unsigned *block_slot_regs, *block_vector_regs;
    int32_t *spill_disp;
    int32_t *vec_disp;
    unsigned byte_splat_offset[256]; /* rodata offset + 1 */
    Vec(Jump) jumps;
    Vec(PanicBranch) panics;
} X86;

static void byte(X86 *x, uint8_t b)
{
    vec_push(&x->c->arena, &x->obj->text, b);
}

static void word32(X86 *x, uint32_t n)
{
    for (unsigned i = 0; i < 4; i++)
        byte(x, n >> (8 * i));
}

/* RBP requires a displacement even at offset zero. */
static void frame_operand(X86 *x, unsigned reg, int32_t offset)
{
    bool small = offset == (int8_t)offset;
    byte(x, (small ? 0x45 : 0x85) | ((reg & 7) << 3));
    if (small) byte(x, offset);
    else word32(x, offset);
}

static const unsigned arg_regs[] = {7, 6, 2, 1, 8, 9}; /* rdi,rsi,rdx,rcx,r8,r9 */

static void move_reg(X86 *x, unsigned dst, unsigned src, bool wide)
{
    if (dst == src && wide) return;
    unsigned rex = 0x40 | (wide ? 8 : 0) | ((src >> 3) << 2) | (dst >> 3);
    if (rex != 0x40) byte(x, rex);
    byte(x, 0x89); byte(x, 0xc0 | ((src & 7) << 3) | (dst & 7));
}

static void immediate(X86 *x, unsigned reg, uint64_t value)
{
    if (value > UINT32_MAX && (int64_t)value == (int32_t)value) {
        byte(x, 0x48 | (reg >> 3)); byte(x, 0xc7); byte(x, 0xc0 | (reg & 7));
        word32(x, value);
        return;
    }
    if (value > UINT32_MAX) byte(x, 0x48 | (reg >> 3));
    else if (reg >= 8) byte(x, 0x41);
    byte(x, 0xb8 + (reg & 7));
    word32(x, value);
    if (value > UINT32_MAX) word32(x, value >> 32);
}

/* mov r64,[rbp+disp32] or mov [rbp+disp32],r64. */
static void spill(X86 *x, unsigned reg, LirVReg v, bool load)
{
    if (x->phys[v]) {
        unsigned src = load ? x->phys[v] : reg;
        unsigned dst = load ? reg : x->phys[v];
        move_reg(x, dst, src, true);
        return;
    }
    const LirInst *def = x->remat[v];
    if (def) {
        if (!load) return;
        if (def->op == LI_CONST) {
            immediate(x, reg, def->imm);
        } else {
            byte(x, reg >= 8 ? 0x4c : 0x48); byte(x, 0x8d);
            frame_operand(x, reg, x->fn->slots.items[def->slot].offset + def->imm);
        }
        return;
    }
    byte(x, reg >= 8 ? 0x4c : 0x48);
    byte(x, load ? 0x8b : 0x89);
    frame_operand(x, reg, x->spill_disp[v]);
}

static void relocation(X86 *x, NativeReloc r)
{
    r.offset = x->obj->text.len;
    vec_push(&x->c->arena, &x->obj->relocs, r);
    word32(x, 0);
}

static bool scalar(uint8_t ty)
{
    return (ty >= LT_I8 && ty <= LT_I64) || ty == LT_PTR;
}

static bool fp(uint8_t ty)
{
    return ty == LT_F32 || ty == LT_F64;
}

/* movss/movsd xmm,[rbp+disp32], or the corresponding store. */
static void fp_frame(X86 *x, unsigned xmm, int32_t disp, uint8_t ty, bool load)
{
    byte(x, ty == LT_F32 ? 0xf3 : 0xf2);
    byte(x, 0x0f); byte(x, load ? 0x10 : 0x11);
    frame_operand(x, xmm, disp);
}

static void fp_load(X86 *x, unsigned xmm, LirVReg v, uint8_t ty)
{
    if (x->remat[v] || x->phys[v]) {
        spill(x, 11, v, true);
        byte(x, 0x66); byte(x, ty == LT_F64 ? 0x49 : 0x41);
        byte(x, 0x0f); byte(x, 0x6e); byte(x, 0xc3 | (xmm << 3));
    } else {
        fp_frame(x, xmm, x->spill_disp[v], ty, true);
    }
}

static void direct_call(X86 *x, const char *name)
{
    byte(x, 0xe8);
    relocation(x, (NativeReloc){.kind = NREL_X86_PLT32, .symbol = name, .addend = -4});
}

enum ArgClass { ARG_GP, ARG_FP, ARG_STACK };
typedef struct ArgLoc {
    enum ArgClass kind;
    unsigned index;
} ArgLoc;

typedef struct CallLayout {
    unsigned gp, xmm, stack;
    bool stack_pair_high;
} CallLayout;

static bool next_arg(CallLayout *layout, uint8_t ty, ArgLoc *loc)
{
    unsigned bytes = 8;
    if (layout->stack_pair_high) {
        layout->stack_pair_high = false;
    } else if (ty & LARG_SYSV_STACK_STR) {
        bytes = 24;
    } else if ((ty & LARG_ALIGN16) && layout->gp + 2 > 6) {
        layout->stack = (layout->stack + 15) & ~15u;
        layout->stack_pair_high = true;
    } else if (fp(ty)) {
        if (layout->xmm < 8) {
            *loc = (ArgLoc){ARG_FP, layout->xmm++};
            return true;
        }
    } else if (scalar(ty & ~LARG_ALIGN16)) {
        if (layout->gp < 6) {
            *loc = (ArgLoc){ARG_GP, arg_regs[layout->gp++]};
            return true;
        }
    } else {
        return false;
    }
    *loc = (ArgLoc){ARG_STACK, layout->stack};
    layout->stack += bytes;
    return true;
}

static void adjust_stack(X86 *x, unsigned size, bool reserve)
{
    if (!size) return;
    byte(x, 0x48); byte(x, size <= INT8_MAX ? 0x83 : 0x81);
    byte(x, reserve ? 0xec : 0xc4);
    if (size <= INT8_MAX) byte(x, size);
    else word32(x, size);
}

/* SysV classifies aggregates in eightbyte units. A register shortage
 * sends the entire argument to the stack, including mixed INTEGER/SSE
 * pairs. Padding alone consumes no register. */
typedef struct CValue {
    uint32_t size, align, stage;
    int32_t frame;
    uint8_t classes[2];
    ArgLoc parts[2];
    bool memory;
} CValue;

enum { C_PADDING, C_SSE, C_INTEGER };

static bool classify_fields(Compiler *c, TypeId type, unsigned off, CValue *v)
{
    type = type_underlying(c, type);
    const Type *t = type_get(c, type);
    uint64_t size, align;
    if (!type_layout(c, type, &size, &align) || off + size > 16 || off % align) return false;
    if (t->kind == TY_STRUCT || t->kind == TY_UNION) {
        const Decl *d = decl_get(c, t->a);
        for (unsigned i = 0; i < d->count; i++) {
            uint64_t field = 0;
            if (t->kind == TY_STRUCT && !type_struct_field_offset(c, type, i, &field, NULL))
                return false;
            if (!classify_fields(c, decl_field(c, t->a, i)->type, off + field, v))
                return false;
        }
    } else if (t->kind == TY_ARRAY) {
        uint64_t stride, elem_align;
        if (!type_layout(c, t->a, &stride, &elem_align)) return false;
        if (stride) {
            for (unsigned i = 0; i < t->n; i++)
                if (!classify_fields(c, t->a, off + i * stride, v)) return false;
        }
    } else {
        unsigned cls = t->kind == TY_F32 || t->kind == TY_F64 ? C_SSE : C_INTEGER;
        for (unsigned i = off / 8; i * 8 < off + size; i++)
            if (v->classes[i] < cls) v->classes[i] = cls;
    }
    return true;
}

static bool classify_c(Compiler *c, TypeId type, CValue *v)
{
    uint64_t size, align;
    if (!type_layout(c, type, &size, &align) || !size ||
        size > INT32_MAX || align > INT32_MAX) return false;
    v->size = size;
    v->align = align;
    v->memory = size > 16 || !classify_fields(c, type, 0, v);
    return true;
}

static bool place_c(CallLayout *layout, CValue *v)
{
    unsigned gp = 0, xmm = 0;
    for (unsigned k = 0; k < 2; k++) {
        gp += v->classes[k] == C_INTEGER;
        xmm += v->classes[k] == C_SSE;
    }
    if (v->memory || layout->gp + gp > 6 || layout->xmm + xmm > 8) {
        unsigned align = v->align > 8 ? v->align : 8;
        uint64_t off = ((uint64_t)layout->stack + align - 1) & -(uint64_t)align;
        uint64_t end = (off + v->size + 7) & ~UINT64_C(7);
        if (end > INT32_MAX) return false;
        v->memory = true;
        v->stage = off;
        layout->stack = end;
    } else {
        for (unsigned k = 0; k < 2; k++) {
            if (v->classes[k] == C_INTEGER) v->parts[k] = (ArgLoc){ARG_GP, arg_regs[layout->gp++]};
            if (v->classes[k] == C_SSE) v->parts[k] = (ArgLoc){ARG_FP, layout->xmm++};
        }
    }
    return true;
}

static void result_regs(CValue *v)
{
    unsigned gp = 0, xmm = 0;
    for (unsigned k = 0; k < 2; k++) {
        if (v->classes[k] == C_INTEGER) v->parts[k] = (ArgLoc){ARG_GP, gp++ ? 2 : 0};
        if (v->classes[k] == C_SSE) v->parts[k] = (ArgLoc){ARG_FP, xmm++};
    }
}

/* Move complete eightbytes between ABI registers and padded storage.
 * Stack staging lets the actual object copy use its exact byte length. */
static void c_parts(X86 *x, const CValue *v, bool frame, bool load)
{
    for (unsigned k = 0; k < 2; k++) {
        if (!v->classes[k]) continue;
        unsigned r = v->parts[k].index;
        if (v->parts[k].kind == ARG_FP) {
            byte(x, 0xf2); byte(x, 0x0f); byte(x, load ? 0x10 : 0x11);
        } else {
            byte(x, r >= 8 ? 0x4c : 0x48); byte(x, load ? 0x8b : 0x89);
        }
        byte(x, 0x80 | ((r & 7) << 3) | (frame ? 5 : 4));
        if (!frame) byte(x, 0x24);
        word32(x, (frame ? (uint32_t)v->frame : v->stage) + 8 * k);
    }
}

static void copy_c_value(X86 *x, const CValue *v, LirVReg addr, bool to_stack)
{
    spill(x, to_stack ? 6 : 7, addr, true);
    byte(x, 0x48); byte(x, 0x8d); byte(x, to_stack ? 0xbc : 0xb4);
    byte(x, 0x24); word32(x, v->stage);
    byte(x, 0xb9); word32(x, v->size);
    byte(x, 0xf3); byte(x, 0xa4); /* rep movsb */
}

/* Keep each load the same width as the stores that filled the source.
 * Large byte slices still use libc. SysV places (dst, at, src, count)
 * in rdi, rsi, rdx and rcx. All temporary registers are caller-saved. */
static void emit_recent_byte_copy(X86 *x)
{
    byte(x, 0x48); byte(x, 0x85); byte(x, 0xc9); /* test rcx,rcx */
    byte(x, 0x74); unsigned empty = x->obj->text.len; byte(x, 0);
    byte(x, 0x48); byte(x, 0x01); byte(x, 0xf7); /* add rdi,rsi */
    byte(x, 0x48); byte(x, 0x83); byte(x, 0xf9); byte(x, 8);
    byte(x, 0x77); unsigned large = x->obj->text.len; byte(x, 0);
    unsigned loop = x->obj->text.len;
    byte(x, 0x48); byte(x, 0x83); byte(x, 0xe9); byte(x, 1); /* sub rcx,1 */
    byte(x, 0x8a); byte(x, 0x04); byte(x, 0x0a); /* mov al,[rdx+rcx] */
    byte(x, 0x88); byte(x, 0x04); byte(x, 0x0f); /* mov [rdi+rcx],al */
    byte(x, 0x75); byte(x, loop - x->obj->text.len - 1);
    byte(x, 0xeb); unsigned copied = x->obj->text.len; byte(x, 0);
    x->obj->text.items[large] = x->obj->text.len - large - 1;
    move_reg(x, 6, 2, true);
    move_reg(x, 2, 1, true);
    direct_call(x, "memcpy");
    x->obj->text.items[copied] = x->obj->text.len - copied - 1;
    x->obj->text.items[empty] = x->obj->text.len - empty - 1;
}

static void patch_here(X86 *x, uint32_t disp_off)
{
    uint32_t rel = x->obj->text.len - (disp_off + 4);
    for (unsigned i = 0; i < 4; i++)
        x->obj->text.items[disp_off + i] = rel >> (8 * i);
}

/* Load/store 1, 2, 4, 8 or 16 bytes at [base_reg + disp] where base_reg is rsi(6) or rdi(7)
 * and reg is 0..3 (gp or xmm). */
static void emit_mem_disp(X86 *x, unsigned base_reg, int32_t disp, unsigned reg,
                          unsigned width, bool load)
{
    unsigned mod = disp == 0 ? 0 : disp == (int8_t)disp ? 1 : 2;
    if (width == 16) {
        byte(x, 0xf3); byte(x, 0x0f); byte(x, load ? 0x6f : 0x7f);
    } else if (width == 8) {
        byte(x, 0x48); byte(x, load ? 0x8b : 0x89);
    } else if (width == 4) {
        byte(x, load ? 0x8b : 0x89);
    } else if (width == 2) {
        byte(x, 0x66); byte(x, load ? 0x8b : 0x89);
    } else {
        byte(x, load ? 0x8a : 0x88);
    }
    byte(x, (mod << 6) | ((reg & 7) << 3) | (base_reg & 7));
    if (mod == 1) byte(x, (uint8_t)disp);
    else if (mod == 2) word32(x, (uint32_t)disp);
}

static bool only_compared_to_zero(X86 *x, const LirBlock *bb, unsigned ii, LirVReg result)
{
    if (!result || x->uses[result] != 1)
        return false;
    while (++ii < bb->insts.len) {
        const LirInst *next = &bb->insts.items[ii];
        if (next->op == LI_CONST)
            continue;
        if (next->op != LI_ICMP || (next->cond != LC_EQ && next->cond != LC_NE))
            return false;
        LirVReg other = next->a == result ? next->b : next->b == result ? next->a : 0;
        const LirInst *c = other ? x->remat[other] : NULL;
        return c && c->op == LI_CONST && c->imm == 0;
    }
    return false;
}

static bool emit_fixed_memory_call(X86 *x, const LirInst *in)
{
    if (in->op != LI_CALL || in->c_signature || !in->callee || in->nargs != 3 || in->ty != LT_PTR)
        return false;
    const LirVReg *args = x->fn->call_args.items + in->first_arg;
    const uint8_t *types = x->fn->call_arg_tys.items + in->first_arg;
    if (types[0] != LT_PTR || types[2] != LT_I64)
        return false;
    const LirInst *sz = x->remat[args[2]];
    if (!sz || sz->op != LI_CONST || sz->imm > 64)
        return false;
    bool copy = types[1] == LT_PTR && !strcmp(in->callee, "memcpy");
    if (!copy && !(types[1] == LT_I32 && !strcmp(in->callee, "memset")))
        return false;

    unsigned size = (unsigned)sz->imm;
    spill(x, 7, args[0], true); /* rdi = dst */
    if (size) {
        unsigned width = size >= 16 ? 16 : size >= 8 ? 8 : size >= 4 ? 4 : size >= 2 ? 2 : 1;
        unsigned chunks = (size + width - 1) / width;
        if (copy) {
            spill(x, 6, args[1], true); /* rsi = src */
            for (unsigned i = 0; i < chunks; i++) {
                int32_t off = (int32_t)(i + 1 == chunks ? size - width : i * width);
                emit_mem_disp(x, 6, off, width == 16 ? i : 2 * i, width, true);
            }
            for (unsigned i = 0; i < chunks; i++) {
                int32_t off = (int32_t)(i + 1 == chunks ? size - width : i * width);
                emit_mem_disp(x, 7, off, width == 16 ? i : 2 * i, width, false);
            }
        } else {
            const LirInst *val = x->remat[args[1]];
            bool is_const_val = val && val->op == LI_CONST;
            if (width == 16) {
                if (is_const_val && (val->imm & 0xff) == 0) {
                    byte(x, 0x66); byte(x, 0x0f); byte(x, 0xef); byte(x, 0xc0); /* pxor xmm0, xmm0 */
                } else {
                    if (is_const_val) {
                        uint32_t b = (uint32_t)(val->imm & 0xff) * 0x01010101u;
                        byte(x, 0xb8); word32(x, b); /* mov eax, imm32 */
                    } else {
                        spill(x, 0, args[1], true);
                        byte(x, 0x0f); byte(x, 0xb6); byte(x, 0xc0); /* movzx eax, al */
                        byte(x, 0x69); byte(x, 0xc0); word32(x, 0x01010101u); /* imul eax, eax, 0x01010101 */
                    }
                    byte(x, 0x66); byte(x, 0x0f); byte(x, 0x6e); byte(x, 0xc0); /* movd xmm0, eax */
                    byte(x, 0x66); byte(x, 0x0f); byte(x, 0x70); byte(x, 0xc0); byte(x, 0x00); /* pshufd xmm0, xmm0, 0 */
                }
            } else if (is_const_val) {
                uint64_t b = val->imm & 0xff;
                immediate(x, 0, width == 8 ? b * 0x0101010101010101ULL : width == 1 ? b : b * 0x01010101u);
            } else {
                spill(x, 0, args[1], true);
                if (width >= 2) { byte(x, 0x0f); byte(x, 0xb6); byte(x, 0xc0); } /* movzx eax, al */
                if (width == 8) {
                    byte(x, 0x48); byte(x, 0xb9);
                    word32(x, 0x01010101u); word32(x, 0x01010101u); /* movabs rcx, 0x0101... */
                    byte(x, 0x48); byte(x, 0x0f); byte(x, 0xaf); byte(x, 0xc1); /* imul rax, rcx */
                } else if (width >= 2) {
                    byte(x, 0x69); byte(x, 0xc0); word32(x, 0x01010101u); /* imul eax, eax, 0x01010101 */
                }
            }
            for (unsigned i = 0; i < chunks; i++) {
                int32_t off = (int32_t)(i + 1 == chunks ? size - width : i * width);
                emit_mem_disp(x, 7, off, 0, width, false);
            }
        }
    }
    if (in->dst)
        move_reg(x, 0, 7, true); /* memcpy/memset return dst in rax */
    return true;
}

/* Inline equality-only memcmp(rdi, rsi, size) -> eax (0 if equal, nonzero if not). */
static void emit_fixed_memcmp_for_equality(X86 *x, unsigned size)
{
    if (!size) {
        byte(x, 0x31); byte(x, 0xc0); /* xor eax, eax */
        return;
    }
    if (size >= 16) {
        unsigned chunks = (size + 15) / 16;
        emit_mem_disp(x, 7, 0, 0, 16, true); /* movdqu xmm0, [rdi] */
        emit_mem_disp(x, 6, 0, 1, 16, true); /* movdqu xmm1, [rsi] */
        byte(x, 0x66); byte(x, 0x0f); byte(x, 0x74); byte(x, 0xc1); /* pcmpeqb xmm0, xmm1 */
        for (unsigned i = 1; i < chunks; i++) {
            int32_t off = (int32_t)(i + 1 == chunks ? size - 16 : i * 16);
            emit_mem_disp(x, 7, off, 1, 16, true);
            emit_mem_disp(x, 6, off, 2, 16, true);
            byte(x, 0x66); byte(x, 0x0f); byte(x, 0x74); byte(x, 0xca); /* pcmpeqb xmm1, xmm2 */
            byte(x, 0x66); byte(x, 0x0f); byte(x, 0xdb); byte(x, 0xc1); /* pand xmm0, xmm1 */
        }
        byte(x, 0x66); byte(x, 0x0f); byte(x, 0xd7); byte(x, 0xc0); /* pmovmskb eax, xmm0 */
        byte(x, 0x35); word32(x, 0xffffu); /* xor eax, 0xffff */
    } else if (size >= 8) {
        emit_mem_disp(x, 7, 0, 0, 8, true); /* mov rax, [rdi] */
        byte(x, 0x48); byte(x, 0x33); byte(x, 0x06); /* xor rax, [rsi] */
        if (size > 8) {
            int8_t tail = (int8_t)(size - 8);
            emit_mem_disp(x, 7, tail, 1, 8, true); /* mov rcx, [rdi+tail] */
            byte(x, 0x48); byte(x, 0x33); byte(x, 0x4e); byte(x, (uint8_t)tail); /* xor rcx, [rsi+tail] */
            byte(x, 0x48); byte(x, 0x09); byte(x, 0xc8); /* or rax, rcx */
        }
        byte(x, 0x48); byte(x, 0x85); byte(x, 0xc0); /* test rax, rax */
        byte(x, 0x0f); byte(x, 0x95); byte(x, 0xc0); /* setne al */
        byte(x, 0x0f); byte(x, 0xb6); byte(x, 0xc0); /* movzx eax, al */
    } else if (size >= 4) {
        emit_mem_disp(x, 7, 0, 0, 4, true); /* mov eax, [rdi] */
        byte(x, 0x33); byte(x, 0x06); /* xor eax, [rsi] */
        if (size > 4) {
            int8_t tail = (int8_t)(size - 4);
            emit_mem_disp(x, 7, tail, 1, 4, true); /* mov ecx, [rdi+tail] */
            byte(x, 0x33); byte(x, 0x4e); byte(x, (uint8_t)tail); /* xor ecx, [rsi+tail] */
            byte(x, 0x09); byte(x, 0xc8); /* or eax, ecx */
        }
    } else if (size >= 2) {
        byte(x, 0x0f); byte(x, 0xb7); byte(x, 0x07); /* movzx eax, word [rdi] */
        byte(x, 0x0f); byte(x, 0xb7); byte(x, 0x0e); /* movzx ecx, word [rsi] */
        byte(x, 0x31); byte(x, 0xc8); /* xor eax, ecx */
        if (size == 3) {
            byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x57); byte(x, 0x02); /* movzx edx, byte [rdi+2] */
            byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x4e); byte(x, 0x02); /* movzx ecx, byte [rsi+2] */
            byte(x, 0x31); byte(x, 0xca); /* xor edx, ecx */
            byte(x, 0x09); byte(x, 0xd0); /* or eax, edx */
        }
    } else {
        byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x07); /* movzx eax, byte [rdi] */
        byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x0e); /* movzx ecx, byte [rsi] */
        byte(x, 0x31); byte(x, 0xc8); /* xor eax, ecx */
    }
}

/* Inline __bhop_str_eq(a=rdi, b=rsi) -> eax (0/1):
 * length check -> empty -> same-ptr -> unaligned 1..16B fast path -> memcmp. */
/* Inline `__bhop_volatile_load(p=rdi) -> rax or xmm0` and
 * `__bhop_volatile_store(p=rdi, v=rsi or xmm0)` (13.1): one access of the
 * width of ty, made at the call; an i8 or i16 is zero-extended. */
static void emit_volatile_access(X86 *x, uint8_t ty, bool store)
{
    switch (ty) {
    case LT_I8:
        if (store) { byte(x, 0x40); byte(x, 0x88); byte(x, 0x37); }  /* mov [rdi], sil */
        else { byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x07); }        /* movzx eax, byte [rdi] */
        break;
    case LT_I16:
        if (store) { byte(x, 0x66); byte(x, 0x89); byte(x, 0x37); }  /* mov [rdi], si */
        else { byte(x, 0x0f); byte(x, 0xb7); byte(x, 0x07); }        /* movzx eax, word [rdi] */
        break;
    case LT_I32:
        byte(x, store ? 0x89 : 0x8b); byte(x, store ? 0x37 : 0x07);  /* mov [rdi], esi / mov eax, [rdi] */
        break;
    case LT_F32: case LT_F64:
        byte(x, ty == LT_F32 ? 0xf3 : 0xf2); byte(x, 0x0f);          /* movss / movsd */
        byte(x, store ? 0x11 : 0x10); byte(x, 0x07);                  /* [rdi], xmm0 / xmm0, [rdi] */
        break;
    default:
        byte(x, 0x48); byte(x, store ? 0x89 : 0x8b);                  /* mov [rdi], rsi / mov rax, [rdi] */
        byte(x, store ? 0x37 : 0x07);
        break;
    }
}

static void emit_str_eq(X86 *x)
{
    byte(x, 0x48); byte(x, 0x8b); byte(x, 0x57); byte(x, 0x08); /* mov rdx, [rdi+8] */
    byte(x, 0x48); byte(x, 0x3b); byte(x, 0x56); byte(x, 0x08); /* cmp rdx, [rsi+8] */
    byte(x, 0x0f); byte(x, 0x85); uint32_t j_ne_len = x->obj->text.len; word32(x, 0); /* jne .false */
    byte(x, 0x48); byte(x, 0x85); byte(x, 0xd2); /* test rdx, rdx */
    byte(x, 0x0f); byte(x, 0x84); uint32_t j_empty = x->obj->text.len; word32(x, 0); /* jz .true */
    byte(x, 0x48); byte(x, 0x8b); byte(x, 0x3f); /* mov rdi, [rdi] */
    byte(x, 0x48); byte(x, 0x8b); byte(x, 0x36); /* mov rsi, [rsi] */
    byte(x, 0x48); byte(x, 0x39); byte(x, 0xf7); /* cmp rdi, rsi */
    byte(x, 0x0f); byte(x, 0x84); uint32_t j_same = x->obj->text.len; word32(x, 0); /* je .true */
    byte(x, 0x48); byte(x, 0x83); byte(x, 0xfa); byte(x, 16); /* cmp rdx, 16 */
    byte(x, 0x0f); byte(x, 0x87); uint32_t j_memcmp = x->obj->text.len; word32(x, 0); /* ja .call_memcmp */
    byte(x, 0x48); byte(x, 0x83); byte(x, 0xfa); byte(x, 8); /* cmp rdx, 8 */
    byte(x, 0x0f); byte(x, 0x82); uint32_t j_lt8 = x->obj->text.len; word32(x, 0); /* jb .lt8 */
    /* 8 <= len <= 16: two overlapping 8-byte loads. */
    byte(x, 0x48); byte(x, 0x8b); byte(x, 0x07); /* mov rax, [rdi] */
    byte(x, 0x48); byte(x, 0x33); byte(x, 0x06); /* xor rax, [rsi] */
    byte(x, 0x48); byte(x, 0x8b); byte(x, 0x4c); byte(x, 0x17); byte(x, 0xf8); /* mov rcx, [rdi+rdx-8] */
    byte(x, 0x48); byte(x, 0x33); byte(x, 0x4c); byte(x, 0x16); byte(x, 0xf8); /* xor rcx, [rsi+rdx-8] */
    byte(x, 0x48); byte(x, 0x09); byte(x, 0xc8); /* or rax, rcx */
    byte(x, 0x0f); byte(x, 0x94); byte(x, 0xc0); /* sete al */
    byte(x, 0x0f); byte(x, 0xb6); byte(x, 0xc0); /* movzx eax, al */
    byte(x, 0xe9); uint32_t j_done0 = x->obj->text.len; word32(x, 0); /* jmp .done */
    /* .lt8: */
    patch_here(x, j_lt8);
    byte(x, 0x48); byte(x, 0x83); byte(x, 0xfa); byte(x, 4); /* cmp rdx, 4 */
    byte(x, 0x0f); byte(x, 0x82); uint32_t j_lt4 = x->obj->text.len; word32(x, 0); /* jb .lt4 */
    /* 4 <= len <= 7: two overlapping 4-byte loads. */
    byte(x, 0x8b); byte(x, 0x07); /* mov eax, [rdi] */
    byte(x, 0x33); byte(x, 0x06); /* xor eax, [rsi] */
    byte(x, 0x8b); byte(x, 0x4c); byte(x, 0x17); byte(x, 0xfc); /* mov ecx, [rdi+rdx-4] */
    byte(x, 0x33); byte(x, 0x4c); byte(x, 0x16); byte(x, 0xfc); /* xor ecx, [rsi+rdx-4] */
    byte(x, 0x09); byte(x, 0xc8); /* or eax, ecx */
    byte(x, 0x0f); byte(x, 0x94); byte(x, 0xc0); /* sete al */
    byte(x, 0x0f); byte(x, 0xb6); byte(x, 0xc0); /* movzx eax, al */
    byte(x, 0xe9); uint32_t j_done1 = x->obj->text.len; word32(x, 0); /* jmp .done */
    /* .lt4: 1 <= len <= 3, branchless 3-byte compare. */
    patch_here(x, j_lt4);
    byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x07); /* movzx eax, byte [rdi] */
    byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x0e); /* movzx ecx, byte [rsi] */
    byte(x, 0x31); byte(x, 0xc8); /* xor eax, ecx */
    byte(x, 0x49); byte(x, 0x89); byte(x, 0xd0); /* mov r8, rdx */
    byte(x, 0x49); byte(x, 0xd1); byte(x, 0xe8); /* shr r8, 1 */
    byte(x, 0x46); byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x0c); byte(x, 0x07); /* movzx r9d, byte [rdi+r8] */
    byte(x, 0x46); byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x14); byte(x, 0x06); /* movzx r10d, byte [rsi+r8] */
    byte(x, 0x45); byte(x, 0x31); byte(x, 0xd1); /* xor r9d, r10d */
    byte(x, 0x44); byte(x, 0x09); byte(x, 0xc8); /* or eax, r9d */
    byte(x, 0x44); byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x4c); byte(x, 0x17); byte(x, 0xff); /* movzx r9d, byte [rdi+rdx-1] */
    byte(x, 0x44); byte(x, 0x0f); byte(x, 0xb6); byte(x, 0x54); byte(x, 0x16); byte(x, 0xff); /* movzx r10d, byte [rsi+rdx-1] */
    byte(x, 0x45); byte(x, 0x31); byte(x, 0xd1); /* xor r9d, r10d */
    byte(x, 0x44); byte(x, 0x09); byte(x, 0xc8); /* or eax, r9d */
    byte(x, 0x0f); byte(x, 0x94); byte(x, 0xc0); /* sete al */
    byte(x, 0x0f); byte(x, 0xb6); byte(x, 0xc0); /* movzx eax, al */
    byte(x, 0xe9); uint32_t j_done2 = x->obj->text.len; word32(x, 0); /* jmp .done */
    /* .call_memcmp: rdi, rsi, rdx are already set. */
    patch_here(x, j_memcmp);
    direct_call(x, "memcmp");
    byte(x, 0x85); byte(x, 0xc0); /* test eax, eax */
    byte(x, 0x0f); byte(x, 0x94); byte(x, 0xc0); /* sete al */
    byte(x, 0x0f); byte(x, 0xb6); byte(x, 0xc0); /* movzx eax, al */
    byte(x, 0xe9); uint32_t j_done3 = x->obj->text.len; word32(x, 0); /* jmp .done */
    /* .false: */
    patch_here(x, j_ne_len);
    byte(x, 0x31); byte(x, 0xc0); /* xor eax, eax */
    byte(x, 0xeb); byte(x, 0x05); /* jmp .done */
    /* .true: */
    patch_here(x, j_empty);
    patch_here(x, j_same);
    byte(x, 0xb8); word32(x, 1); /* mov eax, 1 */
    /* .done: */
    patch_here(x, j_done0);
    patch_here(x, j_done1);
    patch_here(x, j_done2);
    patch_here(x, j_done3);
}

/* Inline unit-size bhop_buf_copy(p=rdi, at=rsi, src=rdx, n=rcx, size=1):
 * overlapping unaligned fast paths for 1..32 bytes, direct memcpy for > 32. */
static void emit_byte_buf_copy(X86 *x, const LirInst *const_n)
{
    if (const_n && const_n->op == LI_CONST && const_n->imm <= 64) {
        unsigned size = (unsigned)const_n->imm;
        if (!size) return;
        byte(x, 0x48); byte(x, 0x01); byte(x, 0xf7); /* add rdi, rsi */
        move_reg(x, 6, 2, true); /* mov rsi, rdx */
        unsigned width = size >= 16 ? 16 : size >= 8 ? 8 : size >= 4 ? 4 : size >= 2 ? 2 : 1;
        unsigned chunks = (size + width - 1) / width;
        for (unsigned i = 0; i < chunks; i++) {
            int32_t off = (int32_t)(i + 1 == chunks ? size - width : i * width);
            emit_mem_disp(x, 6, off, width == 16 ? i : 2 * i, width, true);
        }
        for (unsigned i = 0; i < chunks; i++) {
            int32_t off = (int32_t)(i + 1 == chunks ? size - width : i * width);
            emit_mem_disp(x, 7, off, width == 16 ? i : 2 * i, width, false);
        }
        return;
    }
    byte(x, 0x48); byte(x, 0x85); byte(x, 0xc9); /* test rcx, rcx */
    byte(x, 0x0f); byte(x, 0x84); uint32_t j_empty = x->obj->text.len; word32(x, 0); /* jz .done */
    byte(x, 0x48); byte(x, 0x01); byte(x, 0xf7); /* add rdi, rsi */
    byte(x, 0x48); byte(x, 0x83); byte(x, 0xf9); byte(x, 32); /* cmp rcx, 32 */
    byte(x, 0x0f); byte(x, 0x87); uint32_t j_memcpy = x->obj->text.len; word32(x, 0); /* ja .call_memcpy */
    byte(x, 0x48); byte(x, 0x83); byte(x, 0xf9); byte(x, 16); /* cmp rcx, 16 */
    byte(x, 0x0f); byte(x, 0x82); uint32_t j_lt16 = x->obj->text.len; word32(x, 0); /* jb .lt16 */
    /* 16 <= n <= 32: two overlapping 16-byte unaligned loads/stores. */
    byte(x, 0xf3); byte(x, 0x0f); byte(x, 0x6f); byte(x, 0x02); /* movdqu xmm0, [rdx] */
    byte(x, 0xf3); byte(x, 0x0f); byte(x, 0x6f); byte(x, 0x4c); byte(x, 0x0a); byte(x, 0xf0); /* movdqu xmm1, [rdx+rcx-16] */
    byte(x, 0xf3); byte(x, 0x0f); byte(x, 0x7f); byte(x, 0x07); /* movdqu [rdi], xmm0 */
    byte(x, 0xf3); byte(x, 0x0f); byte(x, 0x7f); byte(x, 0x4c); byte(x, 0x0f); byte(x, 0xf0); /* movdqu [rdi+rcx-16], xmm1 */
    byte(x, 0xe9); uint32_t j_done0 = x->obj->text.len; word32(x, 0);
    /* .lt16: */
    patch_here(x, j_lt16);
    byte(x, 0x48); byte(x, 0x83); byte(x, 0xf9); byte(x, 8); /* cmp rcx, 8 */
    byte(x, 0x0f); byte(x, 0x82); uint32_t j_lt8 = x->obj->text.len; word32(x, 0); /* jb .lt8 */
    /* 8 <= n <= 15: two overlapping 8-byte unaligned loads/stores. */
    byte(x, 0x48); byte(x, 0x8b); byte(x, 0x02); /* mov rax, [rdx] */
    byte(x, 0x4c); byte(x, 0x8b); byte(x, 0x44); byte(x, 0x0a); byte(x, 0xf8); /* mov r8, [rdx+rcx-8] */
    byte(x, 0x48); byte(x, 0x89); byte(x, 0x07); /* mov [rdi], rax */
    byte(x, 0x4c); byte(x, 0x89); byte(x, 0x44); byte(x, 0x0f); byte(x, 0xf8); /* mov [rdi+rcx-8], r8 */
    byte(x, 0xe9); uint32_t j_done1 = x->obj->text.len; word32(x, 0);
    /* .lt8: */
    patch_here(x, j_lt8);
    byte(x, 0x48); byte(x, 0x83); byte(x, 0xf9); byte(x, 4); /* cmp rcx, 4 */
    byte(x, 0x0f); byte(x, 0x82); uint32_t j_lt4 = x->obj->text.len; word32(x, 0); /* jb .lt4 */
    /* 4 <= n <= 7: two overlapping 4-byte unaligned loads/stores. */
    byte(x, 0x8b); byte(x, 0x02); /* mov eax, [rdx] */
    byte(x, 0x44); byte(x, 0x8b); byte(x, 0x44); byte(x, 0x0a); byte(x, 0xfc); /* mov r8d, [rdx+rcx-4] */
    byte(x, 0x89); byte(x, 0x07); /* mov [rdi], eax */
    byte(x, 0x44); byte(x, 0x89); byte(x, 0x44); byte(x, 0x0f); byte(x, 0xfc); /* mov [rdi+rcx-4], r8d */
    byte(x, 0xe9); uint32_t j_done2 = x->obj->text.len; word32(x, 0);
    /* .lt4: 1 <= n <= 3, branchless 3-byte copy. */
    patch_here(x, j_lt4);
    byte(x, 0x8a); byte(x, 0x02); /* mov al, [rdx] */
    byte(x, 0x49); byte(x, 0x89); byte(x, 0xc8); /* mov r8, rcx */
    byte(x, 0x49); byte(x, 0xd1); byte(x, 0xe8); /* shr r8, 1 */
    byte(x, 0x46); byte(x, 0x8a); byte(x, 0x0c); byte(x, 0x02); /* mov r9b, [rdx+r8] */
    byte(x, 0x44); byte(x, 0x8a); byte(x, 0x54); byte(x, 0x0a); byte(x, 0xff); /* mov r10b, [rdx+rcx-1] */
    byte(x, 0x88); byte(x, 0x07); /* mov [rdi], al */
    byte(x, 0x46); byte(x, 0x88); byte(x, 0x0c); byte(x, 0x07); /* mov [rdi+r8], r9b */
    byte(x, 0x44); byte(x, 0x88); byte(x, 0x54); byte(x, 0x0f); byte(x, 0xff); /* mov [rdi+rcx-1], r10b */
    byte(x, 0xe9); uint32_t j_done3 = x->obj->text.len; word32(x, 0);
    /* .call_memcpy: */
    patch_here(x, j_memcpy);
    move_reg(x, 6, 2, true);
    move_reg(x, 2, 1, true);
    direct_call(x, "memcpy");
    /* .done: */
    patch_here(x, j_empty);
    patch_here(x, j_done0);
    patch_here(x, j_done1);
    patch_here(x, j_done2);
    patch_here(x, j_done3);
}

static bool emit_call(X86 *x, const LirBlock *bb, unsigned ii, const LirInst *in)
{
    if (emit_fixed_memory_call(x, in))
        return true;
    const LirCSignature *sig = in->c_signature;
    CValue result = {0};
    unsigned first = sig && sig->result ? 1 : 0;
    if (first && !classify_c(x->c, sig->result, &result)) return false;
    CallLayout layout = {.gp = in->b != 0 || result.memory};
    ArgLoc *args = arena_alloc(&x->c->arena, in->nargs * sizeof *args);
    CValue *values = sig ? arena_alloc(&x->c->arena, in->nargs * sizeof *values) : NULL;
    if (values) memset(values, 0, in->nargs * sizeof *values);
    unsigned align = 16;
    for (unsigned i = first; i < in->nargs; i++) {
        if (sig && sig->args[i]) {
            if (!classify_c(x->c, sig->args[i], &values[i]) || !place_c(&layout, &values[i])) return false;
            if (values[i].memory && values[i].align > align) align = values[i].align;
        } else if (!next_arg(&layout, x->fn->call_arg_tys.items[in->first_arg + i], &args[i])) {
            return false;
        }
    }
    uint64_t size = layout.stack;
    for (unsigned i = first; values && i < in->nargs; i++) {
        if (values[i].size && !values[i].memory) {
            values[i].stage = size;
            size += 16;
        }
    }
    if (first && !result.memory) {
        result.stage = size;
        size += 16;
        result_regs(&result);
    }
    if (align > 16) size += 8;
    size = (size + align - 1) & -(uint64_t)align;
    if (size > INT32_MAX) return false;
    unsigned stack = size;
    if (align > 16) {
        byte(x, 0x49); byte(x, 0x89); byte(x, 0xe3); /* save rsp in r11 */
        byte(x, 0x48); byte(x, 0x81); byte(x, 0xe4); word32(x, 0u - align);
    }
    adjust_stack(x, stack, true);
    if (align > 16) {
        byte(x, 0x4c); byte(x, 0x89); byte(x, 0x9c); byte(x, 0x24); word32(x, stack - 8);
    }
    for (unsigned i = first; values && i < in->nargs; i++)
        if (values[i].size)
            copy_c_value(x, &values[i], x->fn->call_args.items[in->first_arg + i], true);
    if (result.memory) spill(x, 7, x->fn->call_args.items[in->first_arg], true);
    if (in->b) spill(x, 7, in->b, true); /* SysV hidden result pointer in rdi */
    for (unsigned i = first; i < in->nargs; i++) {
        if (values && values[i].size) {
            if (!values[i].memory) c_parts(x, &values[i], false, true);
            continue;
        }
        unsigned idx = in->first_arg + i;
        uint8_t ty = x->fn->call_arg_tys.items[idx];
        LirVReg v = x->fn->call_args.items[idx];
        ArgLoc a = args[i];
        if (a.kind == ARG_GP) {
            spill(x, a.index, v, true);
        } else if (a.kind == ARG_FP) {
            fp_load(x, a.index, v, ty);
        } else {
            spill(x, 0, v, true);
            if (ty & LARG_SYSV_STACK_STR) {
                for (unsigned j = 0; j < 24; j += 8) {
                    /* mov r11,[rax+j]; mov [rsp+off],r11 */
                    byte(x, 0x4c); byte(x, 0x8b); byte(x, 0x58); byte(x, j);
                    byte(x, 0x4c); byte(x, 0x89); byte(x, 0x9c); byte(x, 0x24);
                    word32(x, a.index + j);
                }
            } else {
                byte(x, 0x48); byte(x, 0x89); byte(x, 0x84); byte(x, 0x24);
                word32(x, a.index);
            }
        }
    }
    if (in->op == LI_CALL_INDIRECT) {
        /* al carries the count of vector registers at variadic C calls. */
        byte(x, 0xb8); word32(x, layout.xmm);
        spill(x, 11, in->a, true);
        byte(x, 0x41); byte(x, 0xff); byte(x, 0xd3);
    } else if (in->cond & LCF_RECENT_BYTE_COPY) {
        emit_recent_byte_copy(x);
    } else if (in->nargs == 5 && !strcmp(in->callee, "bhop_buf_copy") &&
               x->remat[x->fn->call_args.items[in->first_arg + 4]] &&
               x->remat[x->fn->call_args.items[in->first_arg + 4]]->op == LI_CONST &&
               x->remat[x->fn->call_args.items[in->first_arg + 4]]->imm == 1) {
        emit_byte_buf_copy(x, x->remat[x->fn->call_args.items[in->first_arg + 3]]);
    } else if (!strcmp(in->callee, "__bhop_volatile_load")) {
        emit_volatile_access(x, in->ty, false);
    } else if (!strcmp(in->callee, "__bhop_volatile_store")) {
        emit_volatile_access(x, x->fn->call_arg_tys.items[in->first_arg + 1], true);
    } else if (!strcmp(in->callee, "__bhop_str_eq")) {
        emit_str_eq(x);
    } else if (in->nargs == 3 && in->ty == LT_I32 && !strcmp(in->callee, "memcmp") &&
               x->fn->call_arg_tys.items[in->first_arg] == LT_PTR &&
               x->fn->call_arg_tys.items[in->first_arg + 1] == LT_PTR &&
               x->fn->call_arg_tys.items[in->first_arg + 2] == LT_I64 &&
               x->remat[x->fn->call_args.items[in->first_arg + 2]] &&
               x->remat[x->fn->call_args.items[in->first_arg + 2]]->op == LI_CONST &&
               x->remat[x->fn->call_args.items[in->first_arg + 2]]->imm <= 64 &&
               only_compared_to_zero(x, bb, ii, in->dst)) {
        emit_fixed_memcmp_for_equality(x, (unsigned)x->remat[x->fn->call_args.items[in->first_arg + 2]]->imm);
    } else {
        byte(x, 0xb8); word32(x, layout.xmm); /* SysV variadic vector argument count */
        direct_call(x, in->callee);
    }
    if (first && !result.memory) {
        c_parts(x, &result, false, false);
        copy_c_value(x, &result, x->fn->call_args.items[in->first_arg], false);
    }
    if (align > 16) {
        byte(x, 0x48); byte(x, 0x8b); byte(x, 0xa4); byte(x, 0x24); word32(x, stack - 8);
    } else {
        adjust_stack(x, stack, false);
    }
    return true;
}

static void extend(X86 *x, unsigned reg, uint8_t ty, bool sign)
{
    if (ty == LT_I8 || ty == LT_I16) {
        byte(x, 0x48); byte(x, 0x0f);
        byte(x, (sign ? 0xbe : 0xb6) + (ty == LT_I16));
    } else if (ty == LT_I32) {
        if (sign) byte(x, 0x48);
        byte(x, sign ? 0x63 : 0x8b);
    } else {
        return;
    }
    byte(x, 0xc0 | (reg << 3) | reg);
}

static void string_address(X86 *x, unsigned reg, const char *s)
{
    unsigned off = x->obj->rodata.len;
    for (size_t i = 0; i <= strlen(s); i++)
        vec_push(&x->c->arena, &x->obj->rodata, (uint8_t)s[i]);
    byte(x, 0x48); byte(x, 0x8d); byte(x, 0x05 | (reg << 3));
    relocation(x, (NativeReloc){.kind = NREL_X86_PC32, .is_rodata = true, .addend = (int64_t)off - 4});
}

static void patch_rel32(X86 *x, uint32_t disp, uint32_t target)
{
    uint32_t rel = target - disp - 4;
    for (unsigned k = 0; k < 4; k++)
        x->obj->text.items[disp + k] = rel >> (8 * k);
}

/* Keep the success path contiguous. Each cold edge retains its panic kind
 * and source location, even when several checks are in the same block. */
static void check(X86 *x, const LirInst *in, unsigned ok, const char *kind)
{
    byte(x, 0x0f); byte(x, 0x80 | (ok ^ 1));
    vec_push(&x->c->arena, &x->panics, ((PanicBranch){x->obj->text.len, in, kind}));
    word32(x, 0);
}

static void emit_panic(X86 *x, PanicBranch p)
{
    const LirInst *in = p.site;
    patch_rel32(x, p.disp, x->obj->text.len);
    if (in->file_id && in->line)
        vec_push(&x->c->arena, &x->obj->debug_lines,
                 ((NativeLineEntry){x->obj->text.len, in->file_id, in->line, in->col}));
    string_address(x, 7, p.kind);
    byte(x, 0x48); byte(x, 0x89); byte(x, 0xfe); /* mov rsi,rdi */
    const char *file = in->file_id ? x->program->debug_files.items[in->file_id - 1] : "<native>";
    string_address(x, 2, file);
    byte(x, 0xb9); word32(x, in->line);
    byte(x, 0x41); byte(x, 0xb8); word32(x, 1);
    direct_call(x, "bhop_panic");
}

static unsigned width_bits(uint8_t ty)
{
    switch (ty) {
    case LT_I8: return 8;
    case LT_I16: return 16;
    case LT_I32: return 32;
    default: return 64;
    }
}

static unsigned read_reg(X86 *x, LirVReg v, unsigned scratch)
{
    if (x->phys[v]) return x->phys[v];
    spill(x, scratch, v, true);
    return scratch;
}

/* Prefix a register instruction. reg is the ModRM reg field (or opcode
 * extension), rm is the register in the r/m field. Byte registers 4..7
 * need a REX prefix to select their low byte. */
static void reg_prefix(X86 *x, uint8_t ty, unsigned reg, unsigned rm)
{
    if (ty == LT_I16) byte(x, 0x66);
    unsigned rex = 0x40 | (width_bits(ty) == 64 ? 8 : 0) | ((reg >> 3) << 2) | (rm >> 3);
    if (rex != 0x40 || (ty == LT_I8 && (reg >= 4 || rm >= 4))) byte(x, rex);
}

/* The integer ALU group, including CMP, supports an immediate, register,
 * or memory right-hand operand. Consume spills directly in the last form. */
static void alu_operand(X86 *x, unsigned group, uint8_t ty, unsigned dst, LirVReg v)
{
    const LirInst *rhs = x->remat[v];
    bool narrow = ty == LT_I8;
    if (rhs && rhs->op == LI_CONST &&
        (width_bits(ty) <= 32 || (int64_t)rhs->imm == (int32_t)rhs->imm)) {
        bool imm8 = narrow || (int64_t)rhs->imm == (int8_t)rhs->imm;
        reg_prefix(x, ty, 0, dst);
        byte(x, narrow ? 0x80 : imm8 ? 0x83 : 0x81);
        byte(x, 0xc0 | (group << 3) | (dst & 7));
        if (imm8) byte(x, rhs->imm);
        else if (ty == LT_I16) {
            byte(x, rhs->imm); byte(x, rhs->imm >> 8);
        } else word32(x, rhs->imm);
    } else if (!rhs && !x->phys[v]) {
        reg_prefix(x, ty, dst, 5);
        byte(x, (group << 3) | 2 | !narrow);
        frame_operand(x, dst, x->spill_disp[v]);
    } else {
        unsigned reg = read_reg(x, v, 1);
        reg_prefix(x, ty, reg, dst);
        byte(x, (group << 3) | !narrow);
        byte(x, 0xc0 | ((reg & 7) << 3) | (dst & 7));
    }
}

static bool commutative_alu(uint8_t op)
{
    return op == LI_ADD || op == LI_ADD_OVF || op == LI_AND || op == LI_OR || op == LI_XOR;
}

static void memory_op(X86 *x, Address addr, unsigned reg, uint8_t ty, bool load, bool lea);

static void encode_memory(X86 *x, Address addr, unsigned reg, bool wide, bool byte_reg,
                          unsigned prefix, unsigned opcode);

static void copy_zero_extended(X86 *x, unsigned dst, LirVReg value, uint8_t ty);

static void integer_binary(X86 *x, const LirInst *in)
{
    unsigned dst = x->phys[in->dst];
    LirVReg lhs = in->a, rhs = in->b;
    /* Idempotent operations are copies. A 32-bit ALU result also clears
     * the upper half, including when source and destination share a home. */
    if (lhs == rhs && (in->op == LI_OR || in->op == LI_AND)) {
        if (in->ty == LT_I32) copy_zero_extended(x, dst, lhs, LT_I32);
        else spill(x, dst, lhs, true);
        if (!dst) spill(x, 0, in->dst, false);
        return;
    }
    /* Keep an immediate in the source field, or overwrite a dying source
     * directly when allocation tied the result to the second operand. */
    if (commutative_alu(in->op) && !x->load_operand[rhs].base &&
        (x->load_operand[lhs].base || x->remat[lhs] || (dst && dst == x->phys[rhs]))) {
        lhs = in->b;
        rhs = in->a;
    }
    if (in->op == LI_ADD && in->ty == LT_I32 && dst != x->phys[lhs] && x->phys[lhs]) {
        const LirInst *constant = x->remat[rhs];
        if ((constant && constant->op == LI_CONST) || x->phys[rhs]) {
            Address addr = {.base = lhs};
            if (constant) addr.disp = (int32_t)constant->imm;
            else addr.index = rhs;
            memory_op(x, addr, dst, LT_I32, true, true);
            if (!dst) spill(x, 0, in->dst, false);
            return;
        }
    }
    Address mem = x->load_operand[rhs];
    unsigned result = dst;
    if (mem.base && dst && dst != x->phys[lhs] &&
        (dst == x->phys[mem.base] || dst == x->phys[mem.index])) dst = 0;
    spill(x, dst, lhs, true);
    unsigned group;
    switch (in->op) {
    case LI_ADD: case LI_ADD_OVF: group = 0; break;
    case LI_SUB: case LI_SUB_OVF: group = 5; break;
    case LI_AND: group = 4; break;
    case LI_OR: group = 1; break;
    default: group = 6; break;
    }
    if (mem.base) {
        encode_memory(x, mem, dst, width_bits(in->ty) == 64, in->ty == LT_I8,
                      in->ty == LT_I16 ? 0x66 : 0, (group << 3) | 2 | (in->ty != LT_I8));
    } else alu_operand(x, group, in->ty, dst, rhs);
    if (in->op == LI_ADD_OVF || in->op == LI_SUB_OVF)
        check(x, in, in->cond ? 1 : 3, "integer-overflow");
    if (!result || result != dst) spill(x, dst, in->dst, false);
}

static void multiply(X86 *x, const LirInst *in)
{
    unsigned dst = x->phys[in->dst];
    const LirInst *constant = x->remat[in->b];
    LirVReg operand = in->a;
    if (!constant || constant->op != LI_CONST) {
        constant = x->remat[in->a];
        operand = in->b;
    }
    /* A one-bit SHL sets carry for unsigned doubling and overflow for
     * signed doubling at the operand width. OF is undefined for larger shifts. */
    bool checked_double = in->op == LI_MUL_OVF && constant && constant->imm == 2;
    if ((in->op == LI_MUL || checked_double) && constant && constant->op == LI_CONST &&
        constant->imm && !(constant->imm & (constant->imm - 1))) {
        unsigned shift = 0;
        for (uint64_t scale = constant->imm; scale > 1; scale >>= 1) shift++;
        if (shift < width_bits(in->ty)) {
            spill(x, dst, operand, true);
            if (shift) {
                reg_prefix(x, in->ty, 0, dst);
                byte(x, (shift == 1 ? 0xd0 : 0xc0) | (in->ty != LT_I8));
                byte(x, 0xe0 | (dst & 7));
                if (shift != 1) byte(x, shift);
                if (checked_double) check(x, in, in->cond ? 1 : 3, "integer-overflow");
            }
            if (in->dst && !dst) spill(x, 0, in->dst, false);
            return;
        }
    }
    /* The low half of a product is independent of signedness. The two-
     * operand IMUL also reports precisely signed overflow. High halves and
     * unsigned overflow still require the accumulator form below. */
    if (in->ty != LT_I8 && (in->op == LI_MUL || (in->op == LI_MUL_OVF && in->cond))) {
        if (constant && constant->op == LI_CONST &&
            (width_bits(in->ty) <= 32 || (int64_t)constant->imm == (int32_t)constant->imm)) {
            unsigned src = read_reg(x, operand, 0);
            bool short_imm = (int64_t)constant->imm == (int8_t)constant->imm;
            reg_prefix(x, in->ty, dst, src);
            byte(x, short_imm ? 0x6b : 0x69); byte(x, 0xc0 | ((dst & 7) << 3) | (src & 7));
            if (short_imm) byte(x, constant->imm);
            else if (in->ty == LT_I16) {
                byte(x, constant->imm);
                byte(x, constant->imm >> 8);
            } else word32(x, constant->imm);
        } else {
            spill(x, dst, in->a, true);
            bool from_frame = !x->phys[in->b] && !x->remat[in->b];
            unsigned src = from_frame ? 5 : read_reg(x, in->b, 1);
            reg_prefix(x, in->ty, dst, src);
            byte(x, 0x0f); byte(x, 0xaf);
            if (from_frame) frame_operand(x, dst, x->spill_disp[in->b]);
            else byte(x, 0xc0 | ((dst & 7) << 3) | (src & 7));
        }
        if (in->op == LI_MUL_OVF) check(x, in, 1, "integer-overflow");
        if (in->dst && !dst) spill(x, 0, in->dst, false);
        return;
    }
    /* The accumulator form accepts a register or a spill as its explicit
     * operand. Put a rematerialized operand in RAX when the other already
     * has a home, and read the selected product half where MUL leaves it. */
    LirVReg acc = in->a, rhs = in->b;
    if (!x->phys[rhs] && x->remat[rhs]) {
        acc = in->b;
        rhs = in->a;
    }
    spill(x, 0, acc, true);
    bool from_frame = !x->phys[rhs] && !x->remat[rhs];
    unsigned reg = from_frame ? 5 : read_reg(x, rhs, 1);
    unsigned group = in->op == LI_SMULH || (in->op == LI_MUL_OVF && in->cond) ? 5 : 4;
    reg_prefix(x, in->ty, group, reg);
    byte(x, in->ty == LT_I8 ? 0xf6 : 0xf7);
    if (from_frame) frame_operand(x, group, x->spill_disp[rhs]);
    else byte(x, 0xc0 | (group << 3) | (reg & 7));
    if (in->op == LI_MUL_OVF)
        check(x, in, 1, "integer-overflow");
    if (in->dst) spill(x, in->op == LI_SMULH || in->op == LI_UMULH ? 2 : 0, in->dst, false);
}

static void divide(X86 *x, const LirInst *in)
{
    bool sign = in->op == LI_SDIV || in->op == LI_SREM;
    spill(x, 0, in->a, true);
    spill(x, 1, in->b, true);
    extend(x, 0, in->ty, sign);
    extend(x, 1, in->ty, sign);
    byte(x, 0x48); byte(x, 0x85); byte(x, 0xc9);
    check(x, in, 5, "division-by-zero");
    if (sign) {
        /* lhs == MIN && rhs == -1, including subword operands. */
        uint64_t min = UINT64_MAX << (width_bits(in->ty) - 1);
        immediate(x, 2, min);
        byte(x, 0x48); byte(x, 0x39); byte(x, 0xd0);
        byte(x, 0x75);
        unsigned skip = x->obj->text.len;
        byte(x, 0);
        byte(x, 0x48); byte(x, 0x83); byte(x, 0xf9); byte(x, 0xff);
        check(x, in, 5, "integer-overflow");
        x->obj->text.items[skip] = x->obj->text.len - skip - 1;
        byte(x, 0x48); byte(x, 0x99); /* cqo */
    } else {
        byte(x, 0x31); byte(x, 0xd2);
    }
    byte(x, 0x48); byte(x, 0xf7); byte(x, sign ? 0xf9 : 0xf1);
    if (in->op == LI_SREM || in->op == LI_UREM) {
        byte(x, 0x48); byte(x, 0x89); byte(x, 0xd0);
    }
}

static void fp_bits(X86 *x, uint8_t ty, bool to_xmm)
{
    byte(x, 0x66);
    if (ty == LT_F64) byte(x, 0x48);
    byte(x, 0x0f); byte(x, to_xmm ? 0x6e : 0x7e); byte(x, 0xc0);
}

static void fp_op(X86 *x, uint8_t ty, unsigned op, unsigned modrm)
{
    byte(x, ty == LT_F32 ? 0xf3 : 0xf2);
    byte(x, 0x0f); byte(x, op); byte(x, modrm);
}

static void float_compare(X86 *x, const LirInst *in)
{
    /* Use above/above-equal, reversing operands for less-than comparisons.
     * Both conditions are false on unordered inputs. */
    bool reverse = in->cond == LC_SLT || in->cond == LC_SLE;
    fp_load(x, 0, reverse ? in->b : in->a, in->src_ty);
    fp_load(x, 1, reverse ? in->a : in->b, in->src_ty);
    if (in->src_ty == LT_F64) byte(x, 0x66);
    byte(x, 0x0f); byte(x, 0x2e); byte(x, 0xc1);
    unsigned cc = in->cond == LC_EQ ? 4 : in->cond == LC_NE ? 5 :
                  in->cond == LC_SLE || in->cond == LC_SGE ? 3 : 7;
    byte(x, 0x0f); byte(x, 0x90 | cc); byte(x, 0xc0);
    if (in->cond == LC_EQ || in->cond == LC_NE) {
        byte(x, 0x0f); byte(x, in->cond == LC_EQ ? 0x9b : 0x9a); byte(x, 0xc1);
        byte(x, in->cond == LC_EQ ? 0x20 : 0x08); byte(x, 0xc8);
    }
    extend(x, 0, LT_I8, false);
}

static void float_to_int(X86 *x, const LirInst *in)
{
    /* The LIR has an explicit bounds check. Split the upper half of the
     * unsigned 64-bit range at exactly 2^63 before CVTTSD2SI. */
    fp_load(x, 0, in->a, in->src_ty);
    bool wide_unsigned = !in->cond && in->ty == LT_I64;
    unsigned low = 0;
    if (wide_unsigned) {
        immediate(x, 0, in->src_ty == LT_F64 ? UINT64_C(0x43e0000000000000) : 0x5f000000);
        byte(x, 0x66); byte(x, 0x48); byte(x, 0x0f); byte(x, 0x6e); byte(x, 0xc8);
        if (in->src_ty == LT_F64) byte(x, 0x66);
        byte(x, 0x0f); byte(x, 0x2e); byte(x, 0xc1);
        byte(x, 0x72); low = x->obj->text.len; byte(x, 0);
        fp_op(x, in->src_ty, 0x5c, 0xc1);
        byte(x, in->src_ty == LT_F32 ? 0xf3 : 0xf2);
        byte(x, 0x48); byte(x, 0x0f); byte(x, 0x2c); byte(x, 0xc0);
        byte(x, 0x48); byte(x, 0x0f); byte(x, 0xba); byte(x, 0xe8); byte(x, 63);
        byte(x, 0xeb); byte(x, 5);
        x->obj->text.items[low] = x->obj->text.len - low - 1;
    }
    byte(x, in->src_ty == LT_F32 ? 0xf3 : 0xf2);
    byte(x, 0x48); byte(x, 0x0f); byte(x, 0x2c); byte(x, 0xc0);
}

/* SSE2 is part of the Linux AMD64 baseline. Use unaligned moves at user
 * addresses; BunnyHopper arrays can have weaker alignment than vector registers. */
static void xmm_op(X86 *x, unsigned prefix, unsigned opcode, unsigned dst, unsigned src)
{
    if (prefix) byte(x, prefix);
    if (dst >= 8 || src >= 8) byte(x, 0x40 | ((dst >> 3) << 2) | (src >> 3));
    byte(x, 0x0f); byte(x, opcode); byte(x, 0xc0 | ((dst & 7) << 3) | (src & 7));
}

static void xmm_op3(X86 *x, unsigned prefix, unsigned esc, unsigned opcode, unsigned dst, unsigned src)
{
    if (prefix) byte(x, prefix);
    if (dst >= 8 || src >= 8) byte(x, 0x40 | ((dst >> 3) << 2) | (src >> 3));
    byte(x, 0x0f); byte(x, esc); byte(x, opcode); byte(x, 0xc0 | ((dst & 7) << 3) | (src & 7));
}

static void xmm_slot(X86 *x, unsigned xmm, LirVReg v, bool load)
{
    unsigned reg = x->xmm_phys[v];
    if (reg) {
        if (reg != xmm) xmm_op(x, 0x66, 0x6f, load ? xmm : reg, load ? reg : xmm);
        return;
    }
    byte(x, 0xf3);
    if (xmm >= 8) byte(x, 0x44);
    byte(x, 0x0f); byte(x, load ? 0x6f : 0x7f);
    frame_operand(x, xmm, x->vec_disp[v]);
}

static unsigned vector_input(X86 *x, LirVReg v, unsigned scratch)
{
    if (x->xmm_phys[v]) return x->xmm_phys[v];
    xmm_slot(x, scratch, v, true);
    return scratch;
}

/* Use one aligned constant per repeated byte across the object. Legacy
 * SSE2 logical instructions require the memory operand to be aligned. */
static void xmm_byte_splat_op(X86 *x, unsigned prefix, unsigned opcode, unsigned dst, uint8_t lane)
{
    if (!x->byte_splat_offset[lane]) {
        while (x->obj->rodata.len % 16) vec_push(&x->c->arena, &x->obj->rodata, 0);
        x->byte_splat_offset[lane] = x->obj->rodata.len + 1;
        for (unsigned i = 0; i < 16; i++) vec_push(&x->c->arena, &x->obj->rodata, lane);
    }
    byte(x, prefix);
    if (dst >= 8) byte(x, 0x44);
    byte(x, 0x0f); byte(x, opcode); byte(x, 0x05 | ((dst & 7) << 3));
    relocation(x, (NativeReloc){.kind = NREL_X86_PC32, .is_rodata = true,
                               .addend = (int64_t)x->byte_splat_offset[lane] - 5});
}

static void broadcast(X86 *x, unsigned xmm, LirVReg v, uint8_t ty)
{
    bool qword = ty == LT_I64 || ty == LT_F64;
    const LirInst *def = x->remat[v];
    if (def && def->op == LI_CONST && (ty == LT_I8 || ty == LT_I16)) {
        uint32_t lanes = ty == LT_I8 ? (uint8_t)def->imm * UINT32_C(0x01010101)
                                     : (uint16_t)def->imm * UINT32_C(0x00010001);
        if (!lanes || lanes == UINT32_MAX) {
            xmm_op(x, 0x66, lanes ? 0x76 : 0xef, xmm, xmm);
            return;
        }
        if (ty == LT_I8) {
            xmm_byte_splat_op(x, 0xf3, 0x6f, xmm, (uint8_t)def->imm);
            return;
        }
        immediate(x, 0, lanes);
        ty = LT_I32;
    } else spill(x, 0, v, true);
    byte(x, 0x66);
    if (qword) byte(x, 0x48);
    byte(x, 0x0f); byte(x, 0x6e); byte(x, 0xc0 | (xmm << 3));
    if (ty == LT_I8) xmm_op(x, 0x66, 0x60, xmm, xmm); /* punpcklbw */
    if (ty == LT_I8 || ty == LT_I16) xmm_op(x, 0x66, 0x61, xmm, xmm);
    xmm_op(x, 0x66, 0x70, xmm, xmm); byte(x, qword ? 0x44 : 0); /* pshufd */
}

/* Each lane is 00/ff. Retain its low bit for an observable boolean, or
 * the complement's low bit for the inverse predicate. */
static void comparison_bytes(X86 *x, unsigned dst, bool invert, bool raw)
{
    if (!raw) {
        xmm_byte_splat_op(x, 0x66, invert ? 0xdf : 0xdb, dst, 1); /* pandn / pand */
    } else if (invert) {
        xmm_op(x, 0x66, 0x76, 2, 2);
        xmm_op(x, 0x66, 0xef, dst, 2);
    }
}

static void byte_vector_op(X86 *x, unsigned cond, unsigned dst, unsigned rhs, bool raw)
{
    static const uint8_t opcode[] = {0xdb, 0xeb, 0xef, 0xfc, 0xf8, 0x74, 0x74};
    if (cond < 7) {
        xmm_op(x, 0x66, opcode[cond], dst, rhs);
        if (cond >= 5) comparison_bytes(x, dst, cond == 6, raw);
    } else {
        /* Unsigned a >= b iff min(a,b) == b. For a <= b use max(a,b).
         * The strict comparisons invert the opposite non-strict predicate. */
        xmm_op(x, 0x66, (cond == 7 || cond == 10) ? 0xda : 0xde, dst, rhs);
        xmm_op(x, 0x66, 0x74, dst, rhs);
        comparison_bytes(x, dst, cond == 8 || cond == 10, raw);
    }
}

/* Group zero represents storage whose byte representation is observable.
 * A logical operation connects the representations of both inputs and its
 * output. Unifying with zero therefore rejects the entire connected group,
 * including uses reached through joins or loop backedges. */
static unsigned mask_slot(X86 *x, LirVReg addr)
{
    return x->mask_slots[addr];
}

static unsigned mask_root(unsigned *group, unsigned slot)
{
    while (group[slot] != slot) {
        group[slot] = group[group[slot]];
        slot = group[slot];
    }
    return slot;
}

static void join_masks(unsigned *group, unsigned a, unsigned b)
{
    a = mask_root(group, a);
    b = mask_root(group, b);
    if (a < b) group[b] = a;
    else group[a] = b;
}

static void select_mask_representation(X86 *x, unsigned incoming_slots)
{
    const LirFunc *f = x->fn;
    unsigned *group = arena_alloc(&x->c->arena, (f->slots.len + 1) * sizeof *group);
    x->mask_group = group;
    /* An aligned stack address may require real instructions to compute,
     * but still identifies private storage if its vreg has one definition. */
    size_t n = (size_t)f->nvregs + 1;
    x->mask_slots = arena_alloc(&x->c->arena, n * sizeof *x->mask_slots);
    memset(x->mask_slots, 0, n * sizeof *x->mask_slots);
    bool *defined = arena_alloc(&x->c->arena, n * sizeof *defined);
    memset(defined, 0, n * sizeof *defined);
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (!in->dst) continue;
            x->mask_slots[in->dst] = !defined[in->dst] && in->op == LI_SLOT_ADDR &&
                                      !in->imm ? in->slot + 1 : 0;
            defined[in->dst] = true;
        }
    }
    group[0] = 0;
    for (unsigned s = 0; s < f->slots.len; s++) {
        unsigned size = f->slots.items[s].size;
        group[s + 1] = s >= incoming_slots && (size == 16 || size == 32) ? s + 1 : 0;
    }
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->op == LI_SLOT_ADDR && mask_slot(x, in->dst) != in->slot + 1)
                join_masks(group, in->slot + 1, 0);
            bool bin = in->op == LI_V16_BINOP;
            bool reduction = in->op == LI_V16_BITMASK || in->op == LI_V16_ANY || in->op == LI_V16_ALL;
            unsigned dest = mask_slot(x, in->a);
            unsigned lhs = mask_slot(x, in->b);
            unsigned rhs = bin ? mask_slot(x, f->call_args.items[in->first_arg]) : 0;
            unsigned slots[] = {dest, lhs, rhs};
            for (unsigned k = 0; k < 3; k++) {
                unsigned slot = slots[k];
                if (slot && f->slots.items[slot - 1].size != in->imm)
                    join_masks(group, slot, 0);
            }
            if (bin && in->cond <= 2 && !in->src_ty) {
                join_masks(group, dest, lhs);
                join_masks(group, dest, rhs);
            } else {
                if (!reduction && !(bin && in->cond >= 5)) join_masks(group, dest, 0);
                join_masks(group, lhs, 0);
                for (unsigned k = 0; k < in->nargs; k++)
                    join_masks(group, mask_slot(x, f->call_args.items[in->first_arg + k]), 0);
            }
        }
        join_masks(group, mask_slot(x, bb->term.val), 0);
        join_masks(group, mask_slot(x, bb->term.val2), 0);
    }
    for (unsigned s = 1; s <= f->slots.len; s++) group[s] = mask_root(group, s);
}

static void vector_chunk(X86 *x, LirVReg addr, unsigned offset, unsigned xmm, bool load)
{
    unsigned reg = x->mask_regs[mask_slot(x, addr)];
    if (reg) {
        reg += offset / 16;
        if (reg != xmm) xmm_op(x, 0x66, 0x6f, load ? xmm : reg, load ? reg : xmm);
    } else {
        memory_op(x, (Address){.base = addr, .disp = offset}, xmm, LT_V128, load, false);
    }
}

static bool memory_vector_op(X86 *x, const LirInst *in)
{
    bool bytes = in->op == LI_V16_BINOP;
    unsigned size = bytes ? in->imm : in->imm * (in->ty == LT_F32 ? 4 : 8);
    if ((size != 16 && size != 32) || in->cond >= (bytes ? 11 : 4)) return false;
    LirVReg rhs = x->fn->call_args.items[in->first_arg];
    bool raw = bytes && x->mask_group[mask_slot(x, in->a)];
    unsigned cached = x->broadcast_use ? x->broadcast_use[rhs] : 0;
    if (in->src_ty && !cached) broadcast(x, 1, rhs, bytes ? LT_I8 : in->ty);
    for (unsigned off = 0; off < size; off += 16) {
        unsigned dest = x->mask_regs[mask_slot(x, in->a)];
        unsigned right = in->src_ty ? 0 : x->mask_regs[mask_slot(x, rhs)];
        if (right) right += off / 16;
        else {
            right = cached ? cached : 1;
            if (!in->src_ty) vector_chunk(x, rhs, off, right, true);
        }
        if (dest) dest += off / 16;
        if (dest == right) dest = 0;
        vector_chunk(x, in->b, off, dest, true);
        if (bytes) byte_vector_op(x, in->cond, dest, right, raw);
        else {
            static const uint8_t ops[] = {0x58, 0x5c, 0x59, 0x5e};
            xmm_op(x, in->ty == LT_F64 ? 0x66 : 0, ops[in->cond], dest, right);
        }
        vector_chunk(x, in->a, off, dest, false);
    }
    return true;
}

static unsigned byte_mask(X86 *x, const LirInst *in, bool flags_only)
{
    bool raw = x->mask_group[mask_slot(x, in->a)] != 0;
    if (!raw) xmm_op(x, 0x66, 0xef, 1, 1);
    unsigned reg = x->mask_regs[mask_slot(x, in->a)];
    unsigned size = in->imm;
    if (reg && size == 32 && in->op != LI_V16_BITMASK) {
        /* ANY and ALL are associative across the two halves. */
        xmm_op(x, 0x66, 0x6f, 0, reg);
        xmm_op(x, 0x66, in->op == LI_V16_ALL ? 0xdb : 0xeb, 0, reg + 1);
        xmm_op(x, 0x66, 0xd7, 0, 0);
        size = 16;
    } else {
        for (unsigned off = 0; off < size; off += 16) {
            unsigned src = reg ? reg + off / 16 : 0;
            if (!reg) vector_chunk(x, in->a, off, src, true);
            if (!raw) xmm_op(x, 0x66, 0x74, src, 1); /* lane == zero */
            xmm_op(x, 0x66, 0xd7, off ? 1 : 0, src); /* pmovmskb ecx/eax,xmm0 */
            if (off) {
                byte(x, 0xc1); byte(x, 0xe1); byte(x, 16);
                byte(x, 0x09); byte(x, 0xc8);
            }
        }
    }
    uint32_t full = size == 16 ? UINT16_MAX : UINT32_MAX;
    if (in->op == LI_V16_BITMASK) {
        if (!raw) { byte(x, 0x35); word32(x, full); }
        return 0;
    }
    bool all = in->op == LI_V16_ALL;
    if (raw == all) { byte(x, 0x3d); word32(x, full); }
    else { byte(x, 0x85); byte(x, 0xc0); }
    unsigned cc = all ? 4 : 5; /* equal / not equal */
    if (!flags_only) {
        byte(x, 0x0f); byte(x, 0x90 | cc); byte(x, 0xc0);
        extend(x, 0, LT_I8, false);
    }
    return cc;
}

static unsigned lane_op(uint8_t ty, bool sub)
{
    switch (ty) {
    case LT_I8:  return sub ? 0xf8 : 0xfc;
    case LT_I16: return sub ? 0xf9 : 0xfd;
    case LT_I32: return sub ? 0xfa : 0xfe;
    case LT_I64: return sub ? 0xfb : 0xd4;
    default: fatal("invalid integer vector lane type");
    }
}

/* Propagate unordered operands and select -0 for minimum, +0 for maximum.
 * MINPS/MAXPS alone choose the second operand for equal or unordered pairs. */
static void float_minmax(X86 *x, bool dbl, bool min)
{
    unsigned p = dbl ? 0x66 : 0;
    xmm_op(x, p, 0x28, 2, 0); /* a */
    xmm_op(x, p, 0x28, 3, 0);
    xmm_op(x, p, 0xc2, 3, 1); byte(x, 0); /* equal */
    xmm_op(x, p, min ? 0x56 : 0x54, 2, 1); /* signed-zero tie */
    xmm_op(x, p, 0x54, 2, 3);
    xmm_op(x, p, 0x28, 4, 0);
    xmm_op(x, p, 0xc2, 4, 1); byte(x, 3); /* unordered */
    xmm_op(x, p, 0x28, 5, 0);
    xmm_op(x, p, 0x58, 5, 1);
    xmm_op(x, p, 0x54, 5, 4);
    xmm_op(x, p, min ? 0x5d : 0x5f, 0, 1);
    xmm_op(x, p, 0x56, 3, 4);
    xmm_op(x, p, 0x55, 3, 0);
    xmm_op(x, p, 0x56, 2, 5);
    xmm_op(x, p, 0x56, 2, 3);
    xmm_op(x, p, 0x28, 0, 2);
}

/* Baseline SSE2 has no packed floor or fused multiply-add. Compute each
 * lane through libm, storing it before the next call clobbers the XMMs. */
static void vector_libm(X86 *x, const LirInst *in)
{
    bool dbl = in->src_ty == LT_F64;
    unsigned width = dbl ? 8 : 4;
    for (unsigned off = 0; off < 16; off += width) {
        fp_frame(x, 0, x->vec_disp[in->a] + off, in->src_ty, true);
        if (in->op == LI_VFFLOOR) {
            direct_call(x, dbl ? "floor" : "floorf");
        } else {
            if (in->op == LI_VFMLS) {
                fp_bits(x, in->src_ty, false);
                immediate(x, 1, UINT64_C(1) << (width * 8 - 1));
                byte(x, 0x48); byte(x, 0x31); byte(x, 0xc8);
                fp_bits(x, in->src_ty, true);
            }
            fp_frame(x, 1, x->vec_disp[in->b] + off, in->src_ty, true);
            LirVReg addend = x->fn->call_args.items[in->first_arg];
            fp_frame(x, 2, x->vec_disp[addend] + off, in->src_ty, true);
            direct_call(x, dbl ? "fma" : "fmaf");
        }
        fp_frame(x, 0, x->vec_disp[in->dst] + off, in->src_ty, false);
    }
}

static Address memory_address(const X86 *x, LirVReg pointer)
{
    return x->folded[pointer] ? x->addresses[pointer] : (Address){.base = pointer};
}

static bool vector_value(X86 *x, const LirInst *in)
{
    unsigned prefix = in->src_ty == LT_F64 ? 0x66 : 0;
    unsigned dst = x->xmm_phys[in->dst];
    unsigned opcode = 0;
    switch (in->op) {
    case LI_VADD: case LI_VSUB:
        opcode = lane_op(in->src_ty, in->op == LI_VSUB); prefix = 0x66; break;
    case LI_VPACK_I32_I16: opcode = 0x6b; prefix = 0x66; break;
    case LI_VEQ_I32: opcode = 0x76; prefix = 0x66; break;
    case LI_VANDNOT: opcode = 0xdf; prefix = 0x66; break;
    case LI_VMAX_I16: opcode = 0xee; prefix = 0x66; break;
    case LI_VZIP_LO_I16: opcode = 0x61; prefix = 0x66; break;
    case LI_VZIP_HI_I16: opcode = 0x69; prefix = 0x66; break;
    case LI_VAND: opcode = 0xdb; prefix = 0x66; break;
    case LI_VOR: opcode = 0xeb; prefix = 0x66; break;
    case LI_VXOR: opcode = 0xef; prefix = 0x66; break;
    case LI_VFADD: opcode = 0x58; break;
    case LI_VFSUB: opcode = 0x5c; break;
    case LI_VFMUL: opcode = 0x59; break;
    case LI_VFDIV: opcode = 0x5e; break;
    case LI_VZIP1: opcode = 0x14; break;
    case LI_VZIP2: opcode = 0x15; break;
    default: break;
    }
    if ((in->op == LI_STORE || in->op == LI_LOAD) && x->vector_slot_phys) {
        const LirInst *address = x->remat[in->a];
        unsigned home = address && address->op == LI_SLOT_ADDR ? x->vector_slot_phys[address->slot] : 0;
        if (home) {
            if (in->op == LI_STORE) xmm_slot(x, home, in->b, true);
            else xmm_slot(x, home, in->dst, false);
            return true;
        }
    }
    if ((in->op == LI_VLSHR_I32 || in->op == LI_VSHL_I32) && x->folded && x->folded[in->dst])
        return true;
    if (in->op == LI_VOR && x->vror16_src && x->vror16_src[in->dst]) {
        xmm_slot(x, dst, x->vror16_src[in->dst], true);
        xmm_op(x, 0xf2, 0x70, dst, dst); byte(x, 0xb1); /* pshuflw dst, dst, 0xb1 */
        xmm_op(x, 0xf3, 0x70, dst, dst); byte(x, 0xb1); /* pshufhw dst, dst, 0xb1 */
        if (!dst) xmm_slot(x, 0, in->dst, false);
        return true;
    }
    if (in->op == LI_X86_SHA256RNDS2) {
        LirVReg cv = x->fn->call_args.items[in->first_arg];
        unsigned out = dst ? dst : 2u;
        unsigned rb = x->xmm_phys[in->b];
        unsigned src = rb;
        if (rb == out && x->xmm_phys[in->a] != out) {
            xmm_op(x, 0x66, 0x6f, 1, rb);
            src = 1;
        }
        xmm_slot(x, out, in->a, true);
        if (!src) src = vector_input(x, in->b, 1);
        xmm_slot(x, 0, cv, true); /* implicit xmm0 = wk */
        xmm_op3(x, 0, 0x38, 0xcb, out, src); /* sha256rnds2 out, src, xmm0 */
        if (!dst) xmm_slot(x, out, in->dst, false);
        return true;
    }
    if (in->op == LI_X86_SHA256MSG1 || in->op == LI_X86_SHA256MSG2 || in->op == LI_X86_PALIGNR4) {
        unsigned rb = x->xmm_phys[in->b];
        unsigned src = rb;
        if (dst && rb == dst && x->xmm_phys[in->a] != dst) {
            xmm_op(x, 0x66, 0x6f, 1, rb);
            src = 1;
        }
        xmm_slot(x, dst, in->a, true);
        if (!src) src = vector_input(x, in->b, 1);
        if (in->op == LI_X86_PALIGNR4) {
            xmm_op3(x, 0x66, 0x3a, 0x0f, dst, src); byte(x, 4); /* palignr dst, src, 4 */
        } else {
            xmm_op3(x, 0, 0x38, in->op == LI_X86_SHA256MSG1 ? 0xcc : 0xcd, dst, src);
        }
        if (!dst) xmm_slot(x, 0, in->dst, false);
        return true;
    }
    if (opcode) {
        LirVReg lhs = in->a, rhs = in->b;
        bool comm = (in->op == LI_VADD || in->op == LI_VAND || in->op == LI_VOR ||
                     in->op == LI_VXOR || in->op == LI_VFADD || in->op == LI_VFMUL);
        unsigned rb = x->xmm_phys[rhs];
        if (dst && rb == dst && x->xmm_phys[lhs] != dst) {
            if (comm) {
                LirVReg tmp = lhs; lhs = rhs; rhs = tmp;
            } else {
                xmm_op(x, 0x66, 0x6f, 1, rb);
                xmm_slot(x, dst, lhs, true);
                xmm_op(x, prefix, opcode, dst, 1);
                return true;
            }
        }
        xmm_slot(x, dst, lhs, true);
        xmm_op(x, prefix, opcode, dst, vector_input(x, rhs, 1));
    } else if (in->op == LI_VDUP_LAST_I16) {
        xmm_slot(x, dst, in->a, true);
        xmm_op(x, 0xf3, 0x70, dst, dst); byte(x, 0xff); /* pshufhw */
        xmm_op(x, 0x66, 0x70, dst, dst); byte(x, 0xff); /* pshufd */
    } else if (in->op == LI_VSHL_BYTES || in->op == LI_VSHR_BYTES ||
               in->op == LI_VLSHR_I32 || in->op == LI_VSHL_I32) {
        unsigned group = in->op == LI_VSHL_BYTES ? 7 : in->op == LI_VSHR_BYTES ? 3
                       : in->op == LI_VSHL_I32 ? 6 : 2;
        xmm_slot(x, dst, in->a, true);
        xmm_op(x, 0x66, (in->op == LI_VLSHR_I32 || in->op == LI_VSHL_I32) ? 0x72 : 0x73, group, dst);
        byte(x, in->imm);
    } else if (in->op == LI_VCMEQ_U8) {
        xmm_slot(x, dst, in->a, true);
        byte_vector_op(x, in->cond ? 6 : 5, dst, vector_input(x, in->b, 1), false);
    } else if (in->op == LI_STORE) {
        memory_op(x, memory_address(x, in->a), vector_input(x, in->b, 0), LT_V128, false, false);
        return true;
    } else if (in->op == LI_LOAD) {
        memory_op(x, memory_address(x, in->a), dst, LT_V128, true, false);
    } else if (in->op == LI_VZERO) {
        xmm_op(x, 0x66, 0xef, dst, dst);
    } else if (in->op == LI_VDUP) {
        broadcast(x, 0, in->a, in->src_ty);
        xmm_slot(x, 0, in->dst, false);
        return true;
    } else if (in->op == LI_VGATHER4_I32) {
        int32_t s = (int32_t)in->imm;
        encode_memory(x, (Address){.base = in->a, .disp = 0},     0, false, false, 0xf3, 0x0f10); /* movss xmm0, [base] */
        encode_memory(x, (Address){.base = in->a, .disp = s},     1, false, false, 0xf3, 0x0f10); /* movss xmm1, [base+s] */
        xmm_op(x, 0x66, 0x62, 0, 1); /* punpckldq xmm0, xmm1 */
        encode_memory(x, (Address){.base = in->a, .disp = s * 2}, 1, false, false, 0xf3, 0x0f10); /* movss xmm1, [base+2s] */
        encode_memory(x, (Address){.base = in->a, .disp = s * 3}, 2, false, false, 0xf3, 0x0f10); /* movss xmm2, [base+3s] */
        xmm_op(x, 0x66, 0x62, 1, 2); /* punpckldq xmm1, xmm2 */
        xmm_op(x, 0x66, 0x6c, 0, 1); /* punpcklqdq xmm0, xmm1 */
        xmm_slot(x, 0, in->dst, false);
        return true;
    } else {
        xmm_slot(x, 0, in->a, true);
        if (in->b) xmm_slot(x, 1, in->b, true);
        switch (in->op) {
        case LI_VFMIN: case LI_VFMAX:
            float_minmax(x, in->src_ty == LT_F64, in->op == LI_VFMIN);
            break;
        case LI_VFABS:
            xmm_op(x, 0x66, 0x76, 1, 1);
            xmm_op(x, 0x66, in->src_ty == LT_F64 ? 0x73 : 0x72, 2, 1); byte(x, 1);
            xmm_op(x, 0x66, 0xdb, 0, 1);
            break;
        case LI_VFFLOOR: case LI_VFMLA: case LI_VFMLS:
            vector_libm(x, in);
            return true;
        case LI_VMUL:
            if (in->src_ty == LT_I16) {
                xmm_op(x, 0x66, 0xd5, 0, 1); /* pmullw */
            } else if (in->src_ty == LT_I32) {
                xmm_op(x, 0x66, 0x6f, 2, 0);
                xmm_op(x, 0x66, 0xf4, 0, 1); /* even lanes, 32x32 -> 64 */
                xmm_op(x, 0x66, 0x73, 3, 2); byte(x, 4);
                xmm_op(x, 0x66, 0x73, 3, 1); byte(x, 4);
                xmm_op(x, 0x66, 0xf4, 2, 1);
                xmm_op(x, 0x66, 0x70, 0, 0); byte(x, 0x88);
                xmm_op(x, 0x66, 0x70, 2, 2); byte(x, 0x88);
                xmm_op(x, 0x66, 0x62, 0, 2);
            } else if (in->src_ty == LT_I8) {
                xmm_op(x, 0x66, 0x6f, 2, 0);
                xmm_op(x, 0x66, 0x6f, 3, 1);
                xmm_op(x, 0x66, 0x71, 2, 2); byte(x, 8);
                xmm_op(x, 0x66, 0x71, 2, 3); byte(x, 8);
                xmm_op(x, 0x66, 0xd5, 2, 3);
                xmm_op(x, 0x66, 0x71, 6, 2); byte(x, 8);
                xmm_op(x, 0x66, 0xd5, 0, 1);
                xmm_op(x, 0x66, 0x71, 6, 0); byte(x, 8);
                xmm_op(x, 0x66, 0x71, 2, 0); byte(x, 8);
                xmm_op(x, 0x66, 0xeb, 0, 2);
            } else return false;
            break;
        case LI_VADD_OVF:
            xmm_op(x, 0x66, 0x6f, 2, 0);
            xmm_op(x, 0x66, 0xfe, 0, 1);
            xmm_op(x, 0x66, 0xef, 2, 0);
            xmm_op(x, 0x66, 0xef, 1, 0);
            xmm_op(x, 0x66, 0xdb, 2, 1);
            xmm_op(x, 0, 0x50, 0, 2); /* sign bits of (a^sum)&(b^sum) */
            byte(x, 0x85); byte(x, 0xc0);
            check(x, in, 4, "integer-overflow");
            break;
        case LI_VSMIN: case LI_VSMAX:
            /* Blend lanes using a signed comparison mask. */
            xmm_op(x, 0x66, 0x6f, 2, 0);
            xmm_op(x, 0x66, 0x66, 2, 1);
            xmm_op(x, 0x66, 0xef, 1, 0);
            xmm_op(x, 0x66, in->op == LI_VSMIN ? 0xdb : 0xdf, 2, 1);
            xmm_op(x, 0x66, 0xef, 0, 2);
            break;
        case LI_VFSQRT: xmm_op(x, prefix, 0x51, 0, 0); break;
        default: return false;
        }
        xmm_slot(x, 0, in->dst, false);
        return true;
    }
    if (!dst) xmm_slot(x, 0, in->dst, false);
    return true;
}

static const uint8_t int_cc[] = {
    [LC_EQ] = 4, [LC_NE] = 5, [LC_SLT] = 12, [LC_SLE] = 14,
    [LC_SGT] = 15, [LC_SGE] = 13, [LC_ULT] = 2, [LC_ULE] = 6,
    [LC_UGT] = 7, [LC_UGE] = 3,
};

/* Encode both scalar memory operations and LEA from the same x86 address
 * representation. A frame address needs no temporary base register. */
static void encode_memory(X86 *x, Address addr, unsigned reg, bool wide, bool byte_reg,
                          unsigned prefix, unsigned opcode)
{
    const LirInst *def = x->remat[addr.base];
    unsigned base = 5;
    int64_t disp = addr.disp;
    if (def && def->op == LI_SLOT_ADDR)
        disp += (int32_t)((uint32_t)x->fn->slots.items[def->slot].offset + def->imm);
    if (def && def->op == LI_SLOT_ADDR && disp >= INT32_MIN && disp <= INT32_MAX)
        addr.disp = (int32_t)disp;
    else
        base = read_reg(x, addr.base, 1);
    unsigned idx = addr.index ? read_reg(x, addr.index, 2) : 4;
    unsigned mod = 0;
    if (addr.disp || (base & 7) == 5) mod = addr.disp == (int8_t)addr.disp ? 1 : 2;
    bool sib = addr.index || (base & 7) == 4;
    unsigned rex = 0x40 | (wide ? 8 : 0) | ((reg >> 3) << 2) | ((idx >> 3) << 1) | (base >> 3);
    if (prefix) byte(x, prefix);
    if (rex != 0x40 || (byte_reg && reg >= 4)) byte(x, rex);
    if (opcode > 0xff) byte(x, opcode >> 8);
    byte(x, opcode);
    byte(x, (mod << 6) | ((reg & 7) << 3) | (sib ? 4 : (base & 7)));
    if (sib) byte(x, (addr.scale << 6) | ((idx & 7) << 3) | (base & 7));
    if (mod == 1) byte(x, addr.disp);
    if (mod == 2) word32(x, addr.disp);
}

static void memory_op(X86 *x, Address addr, unsigned reg, uint8_t ty, bool load, bool lea)
{
    unsigned opcode;
    if (ty == LT_V128) opcode = load ? 0x0f6f : 0x0f7f;
    else if (lea) opcode = 0x8d;
    else if (load && (ty == LT_I8 || ty == LT_I16)) opcode = ty == LT_I8 ? 0x0fb6 : 0x0fb7;
    else opcode = load ? 0x8b : ty == LT_I8 ? 0x88 : 0x89;
    unsigned prefix = ty == LT_V128 ? 0xf3 : !load && ty == LT_I16 ? 0x66 : 0;
    encode_memory(x, addr, reg, ty == LT_I64 || ty == LT_PTR || ty == LT_F64,
                  !load && ty == LT_I8, prefix, opcode);
}

/* At most four packed loads cover 64 bytes. Stage every source before the
 * first store for memmove semantics. The final chunk can overlap the prior
 * chunk, but its last byte is exactly the last byte of the object. */
enum { INLINE_MEMORY_BYTES = 64 };

static void small_memory_op(X86 *x, const LirInst *in)
{
    unsigned size = in->imm;
    if (!size) return;
    unsigned width = size >= 16 ? 16 : size >= 8 ? 8 : size >= 4 ? 4 : size >= 2 ? 2 : 1;
    /* A copy of two machine words often follows separate field stores.
     * Two word loads can forward those stores individually, while a wider
     * SIMD load must wait for both stores to reach the cache. */
    if (in->op == LI_MEMCPY && size == 2 * sizeof(uint64_t) &&
        (x->word_access[in->a] || x->word_access[in->b])) width = 8;
    unsigned chunks = (size + width - 1) / width;
    uint8_t ty = width == 16 ? LT_V128 : width == 8 ? LT_I64 : width == 4 ? LT_I32 :
                 width == 2 ? LT_I16 : LT_I8;
    bool copy = in->op == LI_MEMCPY;
    if (!copy) {
        if (ty == LT_V128) xmm_op(x, 0x66, 0xef, 0, 0);
        else { byte(x, 0x31); byte(x, 0xc0); }
    }
    for (unsigned pass = copy ? 0 : 1; pass < 2; pass++) {
        bool load = pass == 0;
        for (unsigned i = 0; i < chunks; i++) {
            unsigned off = i + 1 == chunks ? size - width : i * width;
            Address addr = {.base = load ? in->b : in->a, .disp = (int32_t)off};
            /* RCX is reserved for materializing an address. Scalar chunks
             * use RAX/RDX, packed chunks use XMM0..3. */
            unsigned reg = !copy ? 0 : ty == LT_V128 ? i : 2 * i;
            memory_op(x, addr, reg, ty, load, false);
        }
    }
}

static void test_reg(X86 *x, unsigned reg, uint8_t ty)
{
    reg_prefix(x, ty, reg, reg);
    byte(x, ty == LT_I8 ? 0x84 : 0x85);
    byte(x, 0xc0 | ((reg & 7) << 3) | (reg & 7));
}

static unsigned scalar_compare(X86 *x, LirVReg lhs, LirVReg rhs, uint8_t ty, unsigned cond)
{
    static const uint8_t reversed[] = {
        [LC_EQ] = LC_EQ, [LC_NE] = LC_NE, [LC_SLT] = LC_SGT, [LC_SLE] = LC_SGE,
        [LC_SGT] = LC_SLT, [LC_SGE] = LC_SLE, [LC_ULT] = LC_UGT, [LC_ULE] = LC_UGE,
        [LC_UGT] = LC_ULT, [LC_UGE] = LC_ULE,
    };
    const LirInst *lit = x->remat[lhs];
    if (lit && lit->op == LI_CONST) {
        LirVReg swap = lhs; lhs = rhs; rhs = swap;
        cond = reversed[cond];
    }
    unsigned reg = read_reg(x, lhs, 0);
    lit = x->remat[rhs];
    if (lit && lit->op == LI_CONST) {
        uint64_t sign = UINT64_C(1) << (width_bits(ty) - 1);
        uint64_t value = lit->imm & (sign | (sign - 1));
        if (!value) {
            test_reg(x, reg, ty);
            return int_cc[cond];
        }
        /* An unsigned comparison at the signed midpoint tests one bit. */
        if ((value == sign - 1 && (cond == LC_UGT || cond == LC_ULE)) ||
            (value == sign && (cond == LC_UGE || cond == LC_ULT))) {
            test_reg(x, reg, ty);
            return cond == LC_UGT || cond == LC_UGE ? 8 : 9; /* s / ns */
        }
    }
    alu_operand(x, 7, ty, reg, rhs);
    return int_cc[cond];
}

static unsigned int_compare(X86 *x, const LirInst *in)
{
    if (!scalar(in->src_ty) || in->cond >= sizeof int_cc) return 16;
    FlagTest test = x->tests ? x->tests[in->dst] : (FlagTest){0};
    if (test.value) {
        uint8_t ty = in->src_ty;
        unsigned data = read_reg(x, test.value, 0);
        const LirInst *lit = x->remat[test.mask];
        if (test.indexed) {
            unsigned idx = read_reg(x, test.mask, 1);
            reg_prefix(x, ty, idx, data);
            byte(x, 0x0f); byte(x, 0xa3);
            byte(x, 0xc0 | ((idx & 7) << 3) | (data & 7));
            return in->cond == LC_NE ? 2 : 3; /* carry / no carry */
        }
        if (lit && lit->op == LI_CONST &&
            (width_bits(ty) <= 32 || (int64_t)lit->imm == (int32_t)lit->imm)) {
            reg_prefix(x, ty, 0, data);
            byte(x, ty == LT_I8 ? 0xf6 : 0xf7); byte(x, 0xc0 | (data & 7));
            if (ty == LT_I8 || ty == LT_I16) {
                byte(x, lit->imm);
                if (ty == LT_I16) byte(x, lit->imm >> 8);
            } else word32(x, lit->imm);
        } else {
            unsigned mask = read_reg(x, test.mask, 1);
            reg_prefix(x, ty, mask, data);
            byte(x, ty == LT_I8 ? 0x84 : 0x85);
            byte(x, 0xc0 | ((mask & 7) << 3) | (data & 7));
        }
        return int_cc[in->cond];
    }
    return scalar_compare(x, in->a, in->b, in->src_ty, in->cond);
}

/* Prepare flags at the consuming instruction, after any intervening
 * arithmetic. Selection has already checked the delayed compare's type. */
static unsigned condition_flags(X86 *x, LirVReg value)
{
    const LirInst *cmp = x->conditions[value];
    if (cmp) return int_compare(x, cmp);
    test_reg(x, read_reg(x, value, 0), LT_I8);
    return 5; /* ne */
}

static void condition_value(X86 *x, unsigned dst, unsigned cc)
{
    byte(x, 0x0f); byte(x, 0x90 | cc); byte(x, 0xc0);
    reg_prefix(x, LT_I8, dst, 0);
    byte(x, 0x0f); byte(x, 0xb6); byte(x, 0xc0 | ((dst & 7) << 3));
}

static void select_value(X86 *x, const LirInst *in)
{
    unsigned dst = x->phys[in->dst];
    LirVReg predicate = x->fn->call_args.items[in->first_arg];
    const LirInst *yes = x->remat[in->a], *no = x->remat[in->b];
    if (scalar(in->ty) && yes && yes->op == LI_CONST && no && no->op == LI_CONST &&
        (yes->imm | no->imm) == 1 && yes->imm != no->imm) {
        if (yes->imm && !x->conditions[predicate] && x->clean_width[predicate] == 1)
            spill(x, dst, predicate, true);
        else condition_value(x, dst, condition_flags(x, predicate) ^ (yes->imm == 0));
        if (!dst) spill(x, 0, in->dst, false);
        return;
    }
    unsigned cc = condition_flags(x, predicate);
    /* CMOV accepts a register or a spill slot, but no immediate. Put a
     * rematerialized arm in the destination so it doesn't need a scratch
     * register. Either polarity is valid when the arms cost the same. */
    LirVReg initial = in->b, conditional = in->a;
    if (x->remat[in->a]) {
        initial = in->a;
        conditional = in->b;
        cc ^= 1;
    }
    if (dst && x->phys[conditional] == dst && x->phys[initial] != dst) {
        LirVReg swap = initial;
        initial = conditional;
        conditional = swap;
        cc ^= 1;
    }
    uint8_t ty = in->ty == LT_I32 ? LT_I32 : LT_I64;
    const LirInst *init = x->remat[initial];
    if (ty == LT_I32 && init && init->op == LI_CONST) immediate(x, dst, (uint32_t)init->imm);
    else spill(x, dst, initial, true);
    if (!x->phys[conditional] && !x->remat[conditional]) {
        reg_prefix(x, ty, dst, 5);
        byte(x, 0x0f); byte(x, 0x40 | cc);
        frame_operand(x, dst, x->spill_disp[conditional]);
    } else {
        const LirInst *alt = x->remat[conditional];
        unsigned src = 1;
        if (ty == LT_I32 && alt && alt->op == LI_CONST) immediate(x, src, (uint32_t)alt->imm);
        else src = read_reg(x, conditional, src);
        reg_prefix(x, ty, dst, src);
        byte(x, 0x0f); byte(x, 0x40 | cc);
        byte(x, 0xc0 | ((dst & 7) << 3) | (src & 7));
    }
    if (in->dst && !dst) spill(x, 0, in->dst, false);
}

/* Keep register homes in the same zero-extended form as scalar loads. */
static void move_slot_value(X86 *x, unsigned dst, unsigned src, uint8_t ty)
{
    if (ty == LT_I8 || ty == LT_I16) {
        reg_prefix(x, LT_I8, dst, src);
        byte(x, 0x0f); byte(x, ty == LT_I8 ? 0xb6 : 0xb7);
        byte(x, 0xc0 | ((dst & 7) << 3) | (src & 7));
    } else {
        move_reg(x, dst, src, ty != LT_I32);
    }
}

/* Reading a byte or word from memory zero-extends it. Keep the same
 * representation when the memory slot lives in a register instead. */
static void copy_zero_extended(X86 *x, unsigned dst, LirVReg value, uint8_t ty)
{
    if (x->phys[value] && x->clean_width[value] && x->clean_width[value] <= width_bits(ty)) {
        if (dst != x->phys[value]) move_reg(x, dst, x->phys[value], false);
        return;
    }
    if (ty == LT_I8 || ty == LT_I16 || ty == LT_I32) {
        const LirInst *def = x->remat[value];
        if (def && def->op == LI_CONST) {
            uint64_t mask = ty == LT_I8 ? UINT8_MAX : ty == LT_I16 ? UINT16_MAX : UINT32_MAX;
            immediate(x, dst, def->imm & mask);
            return;
        }
    }
    unsigned src = read_reg(x, value, dst);
    if (src == dst && ty == LT_I32 && x->clean_width[value] && x->clean_width[value] <= 32)
        return;
    move_slot_value(x, dst, src, ty);
}

static bool instruction(X86 *x, const LirBlock *bb, unsigned ii, const LirInst *in)
{
    if (in->dst && (x->remat[in->dst] || x->folded[in->dst])) return true;
    if (in->dst && x->addresses[in->dst].base) {
        unsigned reg = x->phys[in->dst];
        memory_op(x, x->addresses[in->dst], reg, in->ty, true, true);
        if (!reg) spill(x, 0, in->dst, false);
        return true;
    }
    if (in->ty == LT_V128) return vector_value(x, in);
    if (in->ty != LT_VOID && !scalar(in->ty) && !fp(in->ty))
        return false;
    switch (in->op) {
    case LI_VF_BINOP: case LI_V16_BINOP:
        return memory_vector_op(x, in);
    case LI_V16_BITMASK: case LI_V16_ANY: case LI_V16_ALL:
        byte_mask(x, in, false);
        break;
    case LI_VLAST_U16:
        xmm_op(x, 0x66, 0xc5, 0, vector_input(x, in->a, 1)); byte(x, 7); /* pextrw */
        break;
    case LI_VSIGN_MASK_I32:
        xmm_op(x, 0, 0x50, 0, vector_input(x, in->a, 1)); /* movmskps */
        break;
    case LI_VSMINV:
        xmm_slot(x, 0, in->a, true);
        for (unsigned bytes = 8; bytes >= 4; bytes /= 2) {
            xmm_op(x, 0x66, 0x6f, 1, 0);
            xmm_op(x, 0x66, 0x73, 3, 1); byte(x, bytes); /* psrldq */
            xmm_op(x, 0x66, 0x6f, 2, 0);
            xmm_op(x, 0x66, 0x66, 2, 1); /* pcmpgtd */
            xmm_op(x, 0x66, 0xef, 1, 0); /* pxor */
            xmm_op(x, 0x66, in->cond ? 0xdf : 0xdb, 2, 1); /* pandn/pand */
            xmm_op(x, 0x66, 0xef, 0, 2); /* pxor */
        }
        xmm_op(x, 0x66, 0x7e, 0, 0); /* movd eax, xmm0 */
        break;
    case LI_VADDV:
        if (in->ty == LT_I8) {
            /* PSADBW against zero sums each group of eight unsigned bytes.
             * The low byte of their sum is the wrapping byte reduction. */
            unsigned src = vector_input(x, in->a, 1);
            xmm_op(x, 0x66, 0xef, 0, 0);
            xmm_op(x, 0x66, 0xf6, 0, src);
            xmm_op(x, 0x66, 0x70, 1, 0); byte(x, 0x4e);
            xmm_op(x, 0x66, 0xd4, 0, 1);
        } else {
            xmm_slot(x, 0, in->a, true);
            for (unsigned bytes = 8; bytes >= width_bits(in->ty) / 8; bytes /= 2) {
                xmm_op(x, 0x66, 0x6f, 1, 0);
                xmm_op(x, 0x66, 0x73, 3, 1); byte(x, bytes); /* psrldq */
                xmm_op(x, 0x66, lane_op(in->ty, false), 0, 1);
            }
        }
        fp_bits(x, LT_F64, false);
        extend(x, 0, in->ty, false);
        break;
    case LI_CLZ: case LI_CTZ: {
        spill(x, 0, in->a, true);
        extend(x, 0, in->src_ty, false);
        unsigned bits = width_bits(in->src_ty);
        byte(x, 0x48); byte(x, 0x0f); byte(x, in->op == LI_CLZ ? 0xbd : 0xbc); byte(x, 0xc0);
        immediate(x, 1, in->op == LI_CLZ ? UINT64_MAX : bits);
        byte(x, 0x48); byte(x, 0x0f); byte(x, 0x44); byte(x, 0xc1);
        if (in->op == LI_CLZ) {
            byte(x, 0xf7); byte(x, 0xd8);
            byte(x, 0x83); byte(x, 0xc0); byte(x, bits - 1);
        }
        break;
    }
    case LI_CONST:
        byte(x, 0x48); byte(x, 0xb8); /* movabs rax,imm64 */
        word32(x, in->imm); word32(x, in->imm >> 32);
        break;
    case LI_SYM_ADDR:
        byte(x, 0x48); byte(x, 0x8b); byte(x, 0x05);
        relocation(x, (NativeReloc){.kind = NREL_X86_GOTPCREL, .symbol = in->callee, .addend = -4});
        if (in->imm) {
            immediate(x, 1, in->imm);
            byte(x, 0x48); byte(x, 0x01); byte(x, 0xc8);
        }
        break;
    case LI_FRAME_ADDR:
        byte(x, 0x48); byte(x, 0x89); byte(x, 0xe8);
        break;
    case LI_SLOT_ADDR: {
        const LirSlot *slot = &x->fn->slots.items[in->slot];
        byte(x, 0x48); byte(x, 0x8d); byte(x, 0x85);
        if (slot->align <= 16) {
            word32(x, slot->offset + in->imm);
        } else {
            /* The frame pointer is 16-byte aligned. Round the address
             * inside the padded slot before applying the field offset. */
            word32(x, slot->offset + slot->align - 1);
            byte(x, 0x48); byte(x, 0x25); word32(x, 0u - slot->align);
            if (in->imm) {
                byte(x, 0x48); byte(x, 0x05); word32(x, in->imm);
            }
        }
        break;
    }
    case LI_RODATA_ADDR:
    case LI_DATA_ADDR:
        byte(x, 0x48); byte(x, 0x8d); byte(x, 0x05); /* lea rax,[rip+disp32] */
        relocation(x, (NativeReloc){.kind = NREL_X86_PC32,
            .is_rodata = in->op == LI_RODATA_ADDR, .is_data = in->op == LI_DATA_ADDR,
            .addend = (int64_t)in->imm - 4});
        break;
    case LI_ADD: case LI_SUB: case LI_AND: case LI_OR: case LI_XOR:
    case LI_ADD_OVF: case LI_SUB_OVF:
        integer_binary(x, in);
        return true;
    case LI_MUL: case LI_MUL_OVF: case LI_SMULH: case LI_UMULH:
        multiply(x, in);
        return true;
    case LI_SDIV: case LI_UDIV: case LI_SREM: case LI_UREM:
        divide(x, in);
        break;
    case LI_NOT: case LI_NEG: {
        unsigned dst = x->phys[in->dst];
        spill(x, dst, in->a, true);
        reg_prefix(x, in->ty, 0, dst);
        byte(x, in->ty == LT_I8 ? 0xf6 : 0xf7);
        byte(x, (in->op == LI_NEG ? 0xd8 : 0xd0) | (dst & 7));
        if (in->op == LI_NEG && in->cond) check(x, in, 1, "integer-overflow");
        if (!dst) spill(x, 0, in->dst, false);
        return true;
    }
    case LI_SEXT: case LI_ZEXT: case LI_TRUNC: case LI_BITCAST: {
        unsigned dst = x->phys[in->dst];
        if (in->op == LI_BITCAST || (in->op == LI_SEXT && width_bits(in->src_ty) == 64)) {
            spill(x, dst, in->a, true);
        } else if (in->op == LI_SEXT) {
            unsigned src = read_reg(x, in->a, dst);
            reg_prefix(x, LT_I64, dst, src);
            if (in->src_ty == LT_I32) byte(x, 0x63);
            else { byte(x, 0x0f); byte(x, in->src_ty == LT_I16 ? 0xbf : 0xbe); }
            byte(x, 0xc0 | ((dst & 7) << 3) | (src & 7));
        } else {
            copy_zero_extended(x, dst, in->a, in->op == LI_TRUNC ? in->ty : in->src_ty);
        }
        if (!dst) spill(x, 0, in->dst, false);
        return true;
    }
    case LI_SHL: case LI_ASHR: case LI_LSHR: case LI_ROR_IMM: case LI_ROL: case LI_ROR: {
        const LirInst *count = x->remat[in->b];
        bool rot_imm = in->op == LI_ROR_IMM;
        bool imm = rot_imm || (count && count->op == LI_CONST);
        unsigned mask = width_bits(in->ty) - 1;
        unsigned amount = rot_imm ? in->imm : imm ? ((uint8_t)count->imm & mask) : 0;
        unsigned dst = x->phys[in->dst];
        unsigned group = in->op == LI_ROL ? 0 :
                         (in->op == LI_ROR || rot_imm) ? 1 :
                         in->op == LI_SHL ? 4 : in->op == LI_ASHR ? 7 : 5;
        if (!imm) spill(x, 1, in->b, true);
        spill(x, dst, in->a, true);
        if (!imm || amount != 0) {
            reg_prefix(x, in->ty, 0, dst);
            unsigned opcode = !imm ? 0xd2 : amount == 1 ? 0xd0 : 0xc0;
            byte(x, opcode | (in->ty != LT_I8));
            byte(x, 0xc0 | (group << 3) | (dst & 7));
            if (opcode == 0xc0) byte(x, amount);
        }
        if (!dst) spill(x, 0, in->dst, false);
        return true;
    }
    case LI_BSWAP: {
        unsigned dst = x->phys[in->dst];
        spill(x, dst, in->a, true);
        reg_prefix(x, in->ty, 0, dst);
        byte(x, 0x0f);
        byte(x, 0xc8 | (dst & 7));
        if (!dst) spill(x, 0, in->dst, false);
        return true;
    }
    case LI_CHECK_BOUNDS:
        check(x, in, scalar_compare(x, in->a, in->b, LT_I64, LC_ULT), "index-out-of-bounds");
        break;
    case LI_CHECK_SOME:
        spill(x, 0, in->a, true);
        byte(x, 0x84); byte(x, 0xc0);
        check(x, in, 5, "unwrap-null");
        break;
    case LI_SELECT:
        select_value(x, in);
        return true;
    case LI_TRAP:
        byte(x, 0x0f); byte(x, 0x0b);
        break;
    case LI_FABS: case LI_FNEG:
        spill(x, 0, in->a, true);
        immediate(x, 1, UINT64_C(1) << (in->ty == LT_F64 ? 63 : 31));
        if (in->op == LI_FABS) {
            byte(x, 0x48); byte(x, 0xf7); byte(x, 0xd1);
        }
        byte(x, 0x48); byte(x, in->op == LI_FABS ? 0x21 : 0x31); byte(x, 0xc8);
        break;
    case LI_ITOF:
        spill(x, 0, in->a, true);
        extend(x, 0, in->src_ty, in->cond != 0);
        if (!in->cond && in->src_ty == LT_I64) {
            /* For the upper half, halve with a sticky low bit, convert, double. */
            byte(x, 0x48); byte(x, 0x85); byte(x, 0xc0);
            byte(x, 0x79);
            unsigned low = x->obj->text.len; byte(x, 0);
            byte(x, 0x89); byte(x, 0xc1);
            byte(x, 0x83); byte(x, 0xe1); byte(x, 1);
            byte(x, 0x48); byte(x, 0xd1); byte(x, 0xe8);
            byte(x, 0x48); byte(x, 0x09); byte(x, 0xc8);
            byte(x, in->ty == LT_F32 ? 0xf3 : 0xf2);
            byte(x, 0x48); byte(x, 0x0f); byte(x, 0x2a); byte(x, 0xc0);
            fp_op(x, in->ty, 0x58, 0xc0);
            byte(x, 0xeb); byte(x, 5);
            x->obj->text.items[low] = x->obj->text.len - low - 1;
        }
        byte(x, in->ty == LT_F32 ? 0xf3 : 0xf2);
        byte(x, 0x48); byte(x, 0x0f); byte(x, 0x2a); byte(x, 0xc0);
        fp_bits(x, in->ty, false);
        break;
    case LI_F16_TO_F32: case LI_BF16_TO_F32:
        spill(x, 7, in->a, true);
        direct_call(x, in->op == LI_F16_TO_F32 ? "bhop_rt_f16_to_f64" : "bhop_rt_bf16_to_f64");
        fp_op(x, LT_F64, 0x5a, 0xc0);
        fp_bits(x, LT_F32, false);
        break;
    case LI_F32_TO_F16: case LI_F32_TO_BF16:
        fp_load(x, 0, in->a, LT_F32);
        fp_op(x, LT_F32, 0x5a, 0xc0);
        direct_call(x, in->op == LI_F32_TO_F16 ? "bhop_rt_f64_to_f16" : "bhop_rt_f64_to_bf16");
        break;
    case LI_FMIN: case LI_FMAX:
        fp_load(x, 0, in->a, in->ty);
        fp_load(x, 1, in->b, in->ty);
        float_minmax(x, in->ty == LT_F64, in->op == LI_FMIN);
        fp_bits(x, in->ty, false);
        break;
    case LI_FRINT: {
        static const char *const names[][2] = {
            {"floorf", "floor"}, {"ceilf", "ceil"}, {"truncf", "trunc"}, {"roundf", "round"},
        };
        if (in->cond >= 4) return false;
        fp_load(x, 0, in->a, in->ty);
        direct_call(x, names[in->cond][in->ty == LT_F64]);
        fp_bits(x, in->ty, false);
        break;
    }
    case LI_FMA:
        fp_load(x, 0, in->a, in->ty);
        fp_load(x, 1, in->b, in->ty);
        fp_load(x, 2, x->fn->call_args.items[in->first_arg], in->ty);
        direct_call(x, in->ty == LT_F64 ? "fma" : "fmaf");
        fp_bits(x, in->ty, false);
        break;
    case LI_FCMP:
        float_compare(x, in);
        break;
    case LI_FTOI:
        float_to_int(x, in);
        break;
    case LI_FEXT: case LI_FTRUNC:
        fp_load(x, 0, in->a, in->src_ty);
        fp_op(x, in->src_ty, 0x5a, 0xc0);
        fp_bits(x, in->ty, false);
        break;
    case LI_FADD: case LI_FSUB: case LI_FMUL: case LI_FDIV: case LI_FSQRT:
        fp_load(x, 0, in->a, in->ty);
        if (in->op != LI_FSQRT) fp_load(x, 1, in->b, in->ty);
        fp_op(x, in->ty, in->op == LI_FADD ? 0x58 : in->op == LI_FSUB ? 0x5c :
              in->op == LI_FMUL ? 0x59 : in->op == LI_FDIV ? 0x5e : 0x51,
              in->op == LI_FSQRT ? 0xc0 : 0xc1);
        fp_bits(x, in->ty, false);
        break;
    case LI_ICMP: {
        unsigned cc = int_compare(x, in);
        if (cc >= 16) return false;
        unsigned dst = x->phys[in->dst];
        condition_value(x, dst, cc);
        if (!dst) spill(x, 0, in->dst, false);
        return true;
    }
    case LI_LOAD:
    case LI_STORE: {
        bool load = in->op == LI_LOAD;
        const LirInst *addr = x->remat[in->a];
        bool frame = addr && addr->op == LI_SLOT_ADDR;
        if (!load && frame && x->broadcast_slot && x->broadcast_slot[addr->slot]) {
            broadcast(x, 1, in->b, LT_I8);
            xmm_op(x, 0x66, 0x6f, x->broadcast_slot[addr->slot], 1);
        }
        if (frame && x->slot_phys[addr->slot]) {
            unsigned reg = x->slot_phys[addr->slot];
            if (load) spill(x, reg, in->dst, false);
            else copy_zero_extended(x, reg, in->b, in->ty);
            return true;
        }
        Address mem = memory_address(x, in->a);
        const LirInst *value = x->remat[in->b];
        if (!load && scalar(in->ty) && value && value->op == LI_CONST &&
            (width_bits(in->ty) <= 32 || (int64_t)value->imm == (int32_t)value->imm)) {
            unsigned width = width_bits(in->ty);
            encode_memory(x, mem, 0, width == 64, false, width == 16 ? 0x66 : 0,
                          width == 8 ? 0xc6 : 0xc7);
            if (width >= 32) word32(x, value->imm);
            else {
                byte(x, value->imm);
                if (width == 16) byte(x, value->imm >> 8);
            }
            return true;
        }
        unsigned reg = x->phys[load ? in->dst : in->b];
        if (!load && !reg) spill(x, 0, in->b, true);
        memory_op(x, mem, reg, in->ty, load, false);
        if (load && !reg) spill(x, 0, in->dst, false);
        return true;
    }
    case LI_GET_RET1:
        spill(x, 2, in->dst, false);
        return true;
    case LI_MEMZERO:
    case LI_MEMCPY:
        if (in->imm <= INLINE_MEMORY_BYTES) { small_memory_op(x, in); break; }
        spill(x, 7, in->a, true);
        if (in->op == LI_MEMCPY) spill(x, 6, in->b, true);
        else { byte(x, 0x31); byte(x, 0xf6); }
        byte(x, 0x48); byte(x, 0xba); word32(x, in->imm); word32(x, in->imm >> 32);
        direct_call(x, in->op == LI_MEMCPY ? "memmove" : "memset");
        break;
    case LI_CALL: case LI_CALL_INDIRECT:
        if (!emit_call(x, bb, ii, in)) return false;
        if (fp(in->ty) && in->dst) {
            fp_frame(x, 0, x->spill_disp[in->dst], in->ty, false);
            return true;
        }
        break;
    default:
        return false;
    }
    if (in->dst) spill(x, 0, in->dst, false);
    return true;
}

static void jump(X86 *x, LirBlockId target)
{
    vec_push(&x->c->arena, &x->jumps, ((Jump){x->obj->text.len, target}));
    word32(x, 0);
}

/* Keep single-definition temporaries whose entire lifetime lies in one
 * basic block in callee-saved registers, including across nested calls. */
typedef struct LiveRange {
    unsigned block, last;
    unsigned second_block, second_last;
    bool defined;
} LiveRange;

static void touch(LiveRange *ranges, LirVReg v, unsigned b, unsigned i)
{
    if (!v) return;
    LiveRange *r = &ranges[v];
    if (!r->block) {
        r->block = b + 1;
        r->last = i;
    } else if (r->block == b + 1) {
        r->last = i;
    } else if (r->block != UINT_MAX && (!r->second_block || r->second_block == b + 1)) {
        r->second_block = b + 1;
        r->second_last = i;
    } else {
        r->block = UINT_MAX;
    }
}

static const unsigned saved_regs[] = {3, 12, 13, 14, 15};

static bool scalar_scratch_only(const LirInst *in);
static bool temporary_registers_available(const LirInst *in);

static uint64_t slot_access(X86 *x, const LirInst *in, const uint64_t *bits)
{
    const LirInst *addr = x->remat[in->a];
    if (!addr || addr->op != LI_SLOT_ADDR) return 0;
    return bits[addr->slot];
}

/* Callee-saved registers first, then argument registers that are available
 * between call/scratch barriers. The local allocator uses the remaining GPRs. */
static const unsigned slot_regs[] = {3, 12, 13, 14, 15, 7, 6, 8, 9};
static unsigned promote_slots(X86 *x, LirFunc *f, bool vector)
{
    size_t n = (size_t)f->slots.len + 1;
    bool *eligible = lir_private_register_slots(&x->c->arena, f, x->remat, vector);
    uint64_t *score = arena_alloc(&x->c->arena, n * sizeof *score);
    unsigned regs[16];
    unsigned count_regs = 0;
    if (vector) {
        for (unsigned r = x->first_broadcast_reg; r > 6; r--) regs[count_regs++] = r - 1;
    } else {
        count_regs = sizeof slot_regs / sizeof *slot_regs;
        memcpy(regs, slot_regs, sizeof slot_regs);
    }
    uint8_t *homes = arena_alloc(&x->c->arena, n);
    if (vector) x->vector_slot_phys = homes;
    else x->slot_phys = homes;
    memset(score, 0, n * sizeof *score);
    memset(homes, 0, n);
    unsigned nb = f->blocks.len;
    for (unsigned b = 0; b < nb; b++) {
        if (x->is_cold && x->is_cold[b]) continue;
        const LirBlock *bb = &f->blocks.items[b];
        unsigned d = x->loop_depth[b] > 3 ? 3 : x->loop_depth[b];
        unsigned weight = 1u << (2 * d);
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            const LirInst *addr = x->remat[in->a];
            if (addr && addr->op == LI_SLOT_ADDR &&
                (in->op == LI_LOAD || in->op == LI_STORE) &&
                (vector ? in->ty == LT_V128 : scalar(in->ty))) {
                unsigned mult = (in->op == LI_LOAD && in->dst && x->uses && x->uses[in->dst] > 1u)
                    ? (x->uses[in->dst] > 32u ? 32u : x->uses[in->dst]) : 1u;
                score[addr->slot] += (uint64_t)weight * mult;
            }
        }
    }
    /* Bound the dataflow work to one machine word per block. The hottest
     * candidates get first choice. Slots outside this set stay in memory. */
    unsigned candidates[64], count = 0;
    uint64_t *bits = arena_alloc(&x->c->arena, n * sizeof *bits);
    memset(bits, 0, n * sizeof *bits);
    for (; count < 64; count++) {
        unsigned best = UINT_MAX;
        for (unsigned slot = 0; slot < f->slots.len; slot++)
            if (eligible[slot] && score[slot] > 3 && (best == UINT_MAX || score[slot] > score[best]))
                best = slot;
        if (best == UINT_MAX) break;
        candidates[count] = best;
        bits[best] = UINT64_C(1) << count;
        eligible[best] = false;
    }
    /* A cold parameter can stay in its incoming register without paying
     * for a callee-save. Give hot slots first choice as usual. C aggregate
     * parameters have a separate classification and staging convention. */
    unsigned hot_count = count;
    unsigned incoming_reg[64] = {0};
    if (!vector && !f->c_signature) {
        CallLayout layout = {0};
        unsigned slot = f->ret_ty != LT_VOID;
        for (unsigned i = 0; i < f->param_tys.len && count < 64; i++) {
            uint8_t ty = f->param_tys.items[i];
            if (ty == LT_VOID) continue;
            ArgLoc loc;
            if (slot >= f->slots.len || !next_arg(&layout, ty, &loc)) break;
            if (eligible[slot] && score[slot] && loc.kind == ARG_GP) {
                for (unsigned r = 5; r < count_regs; r++) {
                    if (regs[r] != loc.index) continue;
                    candidates[count] = slot;
                    incoming_reg[count] = loc.index;
                    bits[slot] = UINT64_C(1) << count++;
                    break;
                }
            }
            slot++;
        }
    }
    unsigned *blocked_regs = arena_alloc(&x->c->arena, nb * sizeof *blocked_regs);
    memset(blocked_regs, 0, nb * sizeof *blocked_regs);
    if (vector) x->block_vector_regs = blocked_regs;
    else x->block_slot_regs = blocked_regs;
    if (!count) return 0;
    LirSlotFlow *flow = arena_alloc(&x->c->arena, nb * sizeof *flow);
    memset(flow, 0, nb * sizeof *flow);
    for (unsigned b = 0; b < nb; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            uint64_t bit = slot_access(x, in, bits);
            if (in->op == LI_LOAD) flow[b].gen |= bit & ~flow[b].kill;
            if (in->op == LI_STORE) flow[b].kill |= bit;
        }
    }
    lir_solve_slot_flow(f, flow);

    uint64_t conflicts[64] = {0}, crosses_barrier = 0;
    for (unsigned b = 0; b < nb; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        uint64_t live = flow[b].out;
        for (unsigned end = bb->insts.len; end > 0; end--) {
            const LirInst *in = &bb->insts.items[end - 1];
            if (!temporary_registers_available(in)) crosses_barrier |= live;
            uint64_t bit = slot_access(x, in, bits);
            if (bit && in->op == LI_STORE) {
                unsigned k = 0;
                for (uint64_t tmp = bit; tmp > 1; tmp >>= 1) k++;
                conflicts[k] |= live & ~bit;
                live &= ~bit;
            }
            if (in->op == LI_LOAD) live |= bit;
        }
    }
    unsigned incoming = f->ret_ty != LT_VOID;
    for (unsigned i = 0; i < f->param_tys.len; i++) incoming += f->param_tys.items[i] != LT_VOID;
    uint64_t entry = flow[0].in;
    for (unsigned s = 0; s < incoming && s < f->slots.len; s++) entry |= bits[s];
    uint64_t occupants[16] = {0};
    unsigned saved = 0;
    for (unsigned k = 0; k < count; k++) {
        uint64_t bit = UINT64_C(1) << k;
        if (vector && (entry & bit)) continue;
        uint64_t blocked = conflicts[k] | ((bit & entry) ? entry : 0);
        for (unsigned j = 0; j < k; j++)
            if (conflicts[j] & bit) blocked |= UINT64_C(1) << j;
        for (unsigned r = 0; r < count_regs; r++) {
            if (k >= hot_count && regs[r] != incoming_reg[k]) continue;
            if ((blocked & occupants[r]) || ((vector || r >= 5) && (crosses_barrier & bit))) continue;
            homes[candidates[k]] = regs[r];
            occupants[r] |= bit;
            if (!vector && r < 5 && saved <= r) saved = r + 1;
            break;
        }
    }
    /* A register with a frame-slot home in one block is still available
     * for temporaries in blocks that neither touch nor carry that slot. */
    for (unsigned b = 0; b < nb; b++) {
        uint64_t active = flow[b].in | flow[b].out | flow[b].kill;
        for (unsigned r = 0; r < count_regs; r++)
            if (occupants[r] & active) blocked_regs[b] |= 1u << regs[r];
    }
    return saved;
}

/* These scalar instructions only use the accumulator, rcx and rdx for
 * scratch. Panic paths do not return. Other instructions fence temporary
 * allocation in caller-saved registers (including argument marshalling). */
static bool scalar_scratch_only(const LirInst *in)
{
    if (in->ty == LT_V128) return false;
    switch (in->op) {
    case LI_MEMZERO: case LI_MEMCPY:
        return in->imm <= INLINE_MEMORY_BYTES;
    case LI_CONST: case LI_SLOT_ADDR: case LI_FRAME_ADDR: case LI_SYM_ADDR:
    case LI_DATA_ADDR: case LI_RODATA_ADDR: case LI_LOAD: case LI_STORE:
    case LI_ADD: case LI_SUB: case LI_ADD_OVF: case LI_SUB_OVF:
    case LI_MUL: case LI_MUL_OVF: case LI_SMULH: case LI_UMULH:
    case LI_SDIV: case LI_UDIV: case LI_SREM: case LI_UREM:
    case LI_AND: case LI_OR: case LI_XOR: case LI_NOT: case LI_NEG:
    case LI_SHL: case LI_LSHR: case LI_ASHR: case LI_ROR_IMM: case LI_BSWAP: case LI_ROL: case LI_ROR: case LI_ICMP: case LI_SELECT:
    case LI_SEXT: case LI_ZEXT: case LI_TRUNC: case LI_BITCAST:
    case LI_CHECK_BOUNDS: case LI_CHECK_SOME:
    case LI_V16_BINOP: case LI_VF_BINOP: case LI_V16_ANY: case LI_V16_ALL: case LI_V16_BITMASK:
        return true;
    default: return false;
    }
}

/* Track the same private mask across reductions on different CFG paths.
 * XMM3..5 hold one 16-byte mask each, or two consecutive halves of a
 * 32-byte mask. Calls and instructions that need these scratch registers
 * force a live mask to keep its frame home. */
static uint64_t mask_reads(X86 *x, const LirInst *in, const uint64_t *bits)
{
    if (in->op == LI_V16_BINOP) {
        LirVReg rhs = x->fn->call_args.items[in->first_arg];
        return bits[mask_slot(x, in->b)] | bits[mask_slot(x, rhs)];
    }
    if (in->op == LI_V16_ANY || in->op == LI_V16_ALL || in->op == LI_V16_BITMASK)
        return bits[mask_slot(x, in->a)];
    return 0;
}

static void assign_mask_registers(X86 *x)
{
    const LirFunc *f = x->fn;
    size_t n = (size_t)f->slots.len + 1;
    x->mask_regs = arena_alloc(&x->c->arena, n);
    memset(x->mask_regs, 0, n);
    uint64_t *bits = arena_alloc(&x->c->arena, n * sizeof *bits);
    memset(bits, 0, n * sizeof *bits);
    unsigned slots[64], count = 0;
    for (unsigned b = 0; b < f->blocks.len && count < 64; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len && count < 64; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->op != LI_V16_BINOP) continue;
            unsigned s = mask_slot(x, in->a);
            if (!x->mask_group[s] || bits[s]) continue;
            slots[count] = s;
            bits[s] = UINT64_C(1) << count++;
        }
    }
    if (!count) return;
    unsigned nb = f->blocks.len;
    LirSlotFlow *flow = arena_alloc(&x->c->arena, nb * sizeof *flow);
    memset(flow, 0, nb * sizeof *flow);
    for (unsigned b = 0; b < nb; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            flow[b].gen |= mask_reads(x, in, bits) & ~flow[b].kill;
            if (in->op == LI_V16_BINOP) flow[b].kill |= bits[mask_slot(x, in->a)];
        }
    }
    lir_solve_slot_flow(f, flow);
    uint64_t conflicts[64] = {0}, blocked = flow[0].in;
    for (unsigned b = 0; b < nb; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        uint64_t live = flow[b].out;
        for (unsigned end = bb->insts.len; end > 0; end--) {
            const LirInst *in = &bb->insts.items[end - 1];
            if (!scalar_scratch_only(in) || in->op == LI_MEMCPY || in->op == LI_MEMZERO)
                blocked |= live;
            uint64_t reads = mask_reads(x, in, bits);
            if (in->op == LI_V16_BINOP) {
                uint64_t dest = bits[mask_slot(x, in->a)];
                if (dest) {
                    unsigned k = 0;
                    for (uint64_t bit = dest; bit > 1; bit >>= 1) k++;
                    /* A paired result writes its low half before reading
                     * the high halves. Keep distinct inputs disjoint. */
                    conflicts[k] |= (live | reads) & ~dest;
                    live &= ~dest;
                }
            }
            live |= reads;
        }
    }
    uint64_t occupants[3] = {0};
    for (unsigned k = 0; k < count; k++) {
        uint64_t bit = UINT64_C(1) << k;
        if (blocked & bit) continue;
        uint64_t overlap = conflicts[k];
        for (unsigned j = 0; j < k; j++)
            if (conflicts[j] & bit) overlap |= UINT64_C(1) << j;
        unsigned s = slots[k], halves = f->slots.items[s - 1].size / 16;
        for (unsigned r = 0; r + halves <= 3; r++) {
            if ((occupants[r] | occupants[r + halves - 1]) & overlap) continue;
            x->mask_regs[s] = 3 + r;
            for (unsigned j = 0; j < halves; j++) occupants[r + j] |= bit;
            break;
        }
    }
}

/* Only immutable operands can move to a later flags consumer. Keep the
 * comparison on the same side of each call to avoid extra live-across-call
 * operands. The allocator extends both input lifetimes to the new site. */
static void select_condition(X86 *x, LirVReg value, unsigned block, const unsigned *owner,
                             const LirInst *const *defs, const LirInst *first, const LirInst *end)
{
    if (!value || owner[value] != block + 1 || x->uses[value] != 1) return;
    const LirInst *cmp = defs[value];
    if (cmp < first || cmp >= end || cmp->op != LI_ICMP || !scalar(cmp->src_ty) ||
        cmp->cond >= sizeof int_cc || owner[cmp->a] == UINT_MAX || owner[cmp->b] == UINT_MAX) return;
    x->conditions[value] = cmp;
    x->folded[value] = true;
}

/* TEST consumes the unmodified operands of (a & mask) == 0. For a
 * single-use variable one-bit mask, BT tests the index directly in CF. */
static void select_flag_test(X86 *x, const LirInst *cmp, unsigned block,
                             const unsigned *owner, const LirInst *const *defs)
{
    if (owner[cmp->dst] != block + 1 || (cmp->cond != LC_EQ && cmp->cond != LC_NE)) return;
    LirVReg value = cmp->a, zero = cmp->b;
    if (x->remat[value]) { zero = cmp->a; value = cmp->b; }
    const LirInst *lit = x->remat[zero], *bits = defs[value];
    if (!lit || lit->op != LI_CONST || lit->imm || owner[value] != block + 1 ||
        x->uses[value] != 1 || bits->op != LI_AND || bits >= cmp || bits->ty != cmp->src_ty ||
        owner[bits->a] == UINT_MAX || owner[bits->b] == UINT_MAX ||
        x->load_operand[bits->a].base || x->load_operand[bits->b].base) return;
    FlagTest test = {bits->a, bits->b, false};
    if (x->remat[bits->a]) test = (FlagTest){bits->b, bits->a, false};
    if (bits->ty == LT_I32 || bits->ty == LT_I64) {
        for (unsigned side = 0; side < 2; side++) {
            LirVReg mask = side ? bits->a : bits->b;
            const LirInst *sh = defs[mask];
            if (owner[mask] != block + 1 || x->uses[mask] != 1 || sh->op != LI_SHL ||
                sh >= bits || sh->ty != bits->ty || owner[sh->b] == UINT_MAX ||
                x->remat[sh->b]) continue;
            const LirInst *one = x->remat[sh->a];
            if (!one || one->op != LI_CONST || one->imm != 1) continue;
            test = (FlagTest){side ? bits->b : bits->a, sh->b, true};
            x->folded[mask] = true;
            break;
        }
    }
    if (!x->tests) {
        size_t n = (size_t)x->fn->nvregs + 1;
        x->tests = arena_alloc(&x->c->arena, n * sizeof *x->tests);
        memset(x->tests, 0, n * sizeof *x->tests);
    }
    x->tests[cmp->dst] = test;
    x->folded[value] = true;
}

/* Broadcast at the defining store when a private byte is read as a SIMD
 * operand in a deeper loop. A dominating store executes on every entry,
 * including re-entry with a different byte on an outer-loop iteration. */
static void select_loop_broadcasts(X86 *x, const LirFunc *f, unsigned incoming_slots,
                                   const int32_t *idom, const unsigned *owner,
                                   const LirInst *const *defs)
{
    size_t slots = (size_t)f->slots.len + 1;
    unsigned *writer = arena_alloc(&x->c->arena, slots * sizeof *writer);
    memset(writer, 0, slots * sizeof *writer);
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (!temporary_registers_available(in) && in->op != LI_CTZ && in->op != LI_CLZ) return;
            if (in->op != LI_STORE) continue;
            const LirInst *addr = x->remat[in->a];
            if (addr && addr->op == LI_SLOT_ADDR)
                writer[addr->slot] = writer[addr->slot] ? UINT_MAX : b + 1;
        }
    }
    const bool *private = NULL;
    for (unsigned b = 0; b < f->blocks.len; b++) {
        if (!x->loop_depth[b]) continue;
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->op != LI_V16_BINOP || !in->src_ty) continue;
            LirVReg rhs = f->call_args.items[in->first_arg];
            const LirInst *load = defs[rhs];
            if (owner[rhs] != b + 1 || x->uses[rhs] != 1 || load >= in ||
                load->op != LI_LOAD || load->ty != LT_I8) continue;
            const LirInst *addr = x->remat[load->a];
            if (!addr || addr->op != LI_SLOT_ADDR || addr->slot < incoming_slots) continue;
            unsigned s = addr->slot;
            if (!writer[s] || writer[s] == UINT_MAX) continue;
            unsigned w = writer[s] - 1;
            if (x->loop_depth[w] >= x->loop_depth[b]) continue;
            int32_t d = b;
            while (d > 0 && (unsigned)d != w) d = idom[d];
            if (d < 0 || (unsigned)d != w) continue;
            if (!private) private = lir_private_scalar_slots(&x->c->arena, f, x->remat);
            if (!private[s]) continue;
            if (!x->broadcast_slot) {
                x->broadcast_slot = arena_alloc(&x->c->arena, slots);
                memset(x->broadcast_slot, 0, slots);
                size_t n = (size_t)f->nvregs + 1;
                x->broadcast_use = arena_alloc(&x->c->arena, n);
                memset(x->broadcast_use, 0, n);
            }
            if (!x->broadcast_slot[s]) {
                if (x->first_broadcast_reg == 6) continue;
                x->broadcast_slot[s] = --x->first_broadcast_reg;
            }
            x->broadcast_use[rhs] = x->broadcast_slot[s];
            x->folded[rhs] = true;
        }
    }
}

/* A scaled add can consume (1 + 2^k) * x in its index register,
 * leaving the outer power of two in the SIB scale field. */
static bool scaled_product(X86 *x, const LirInst *mul, LirVReg *index,
                           unsigned *shift, unsigned *odd)
{
    if (!mul || mul->op != LI_MUL || (mul->ty != LT_I32 && mul->ty != LT_I64)) return false;
    const LirInst *c = x->remat[mul->b];
    *index = mul->a;
    if (!c || c->op != LI_CONST) { c = x->remat[mul->a]; *index = mul->b; }
    if (!c || c->op != LI_CONST) return false;
    uint64_t factor = mul->ty == LT_I32 ? (uint32_t)c->imm : c->imm;
    *shift = 0;
    while (*shift < 3 && !(factor & 1)) { factor >>= 1; ++*shift; }
    if (factor != 1 && factor != 3 && factor != 5 && factor != 9) return false;
    *odd = (unsigned)factor;
    return true;
}

static Address odd_product(LirVReg v, unsigned odd)
{
    return (Address){.base = v, .index = v, .scale = odd == 3 ? 1u : odd == 5 ? 2u : 3u};
}

/* Identify the stack allocation behind a copy source. A slice passed
 * through an inlined callee can have its pointer in a private scalar slot. */
static unsigned copy_source_slot(const LirInst **defs, const LirVReg *stored, LirVReg v)
{
    for (unsigned depth = 0; depth < 16 && v; depth++) {
        const LirInst *in = defs[v];
        if (!in || in->ty != LT_PTR) break;
        if (in->op == LI_SLOT_ADDR) return in->slot;
        const LirInst *a = defs[in->a];
        if (in->op == LI_ADD) {
            v = a && a->ty == LT_PTR ? in->a : in->b;
        } else if (in->op == LI_LOAD && a && a->op == LI_SLOT_ADDR) {
            v = stored[a->slot];
        } else {
            break;
        }
    }
    return UINT_MAX;
}

/* This is a cost heuristic: any short path from a byte store can benefit.
 * Calls and intervening wider stores cut that path. Bound both distance
 * and total blocks visited, including on cyclic or highly branched CFGs. */
static bool recent_byte_store(const LirFunc *f, const LirInst **defs, const LirVReg *stored,
                              unsigned slot, unsigned block, unsigned end,
                              unsigned distance, unsigned *blocks_left)
{
    if (!distance || !*blocks_left) return false;
    (*blocks_left)--;
    const LirBlock *bb = &f->blocks.items[block];
    while (end && distance) {
        const LirInst *in = &bb->insts.items[--end];
        if (in->op == LI_STORE && copy_source_slot(defs, stored, in->a) == slot)
            return in->ty == LT_I8;
        if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) return false;
        if (in->op != LI_CONST && in->op != LI_SLOT_ADDR) distance--;
    }
    if (distance <= 1) return false;
    for (unsigned j = 0; j < f->blocks.len && *blocks_left; j++) {
        const LirBlock *pred = &f->blocks.items[j];
        const LirTerm *t = &pred->term;
        if (j != block && ((t->kind == LTERM_JMP && t->target == block) ||
            (t->kind == LTERM_BR && (t->target == block || t->other == block))) &&
            recent_byte_store(f, defs, stored, slot, j, pred->insts.len, distance - 1, blocks_left))
            return true;
    }
    return false;
}

static LirVReg *copy_pointer_stores(X86 *x, LirFunc *f, const LirInst **defs)
{
    bool *private_slot = lir_private_scalar_slots(&x->c->arena, f, defs);
    LirVReg *stored = arena_alloc(&x->c->arena, (f->slots.len + 1) * sizeof *stored);
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            const LirInst *addr = defs[in->a];
            if (in->op != LI_STORE || !addr || addr->op != LI_SLOT_ADDR) continue;
            unsigned slot = addr->slot;
            if (private_slot[slot] && !stored[slot] && in->ty == LT_PTR)
                stored[slot] = in->b;
            else
                private_slot[slot] = false;
        }
    }
    for (unsigned slot = 0; slot < f->slots.len; slot++)
        if (!private_slot[slot]) stored[slot] = 0;
    return stored;
}

/* Select single-use address subexpressions before allocation so the
 * base/index lifetimes extend to the instruction that actually uses them.
 * Only unique definitions may be delayed across intervening instructions. */
static void select_operands(X86 *x, LirFunc *f, unsigned incoming_slots, const int32_t *idom)
{
    size_t n = (size_t)f->nvregs + 1;
    const LirInst **defs = arena_alloc(&x->c->arena, n * sizeof *defs);
    unsigned *owner = arena_alloc(&x->c->arena, n * sizeof *owner);
    memset(defs, 0, n * sizeof *defs);
    memset(owner, 0, n * sizeof *owner);
    x->tests = NULL;
    x->conditions = arena_alloc(&x->c->arena, n * sizeof *x->conditions);
    memset(x->conditions, 0, n * sizeof *x->conditions);
    x->load_operand = arena_alloc(&x->c->arena, n * sizeof *x->load_operand);
    memset(x->load_operand, 0, n * sizeof *x->load_operand);
    x->addresses = arena_alloc(&x->c->arena, n * sizeof *x->addresses);
    memset(x->addresses, 0, n * sizeof *x->addresses);
    x->folded = arena_alloc(&x->c->arena, n);
    memset(x->folded, 0, n);
    x->vror16_src = arena_alloc(&x->c->arena, n * sizeof *x->vror16_src);
    memset(x->vror16_src, 0, n * sizeof *x->vror16_src);
    x->uses = arena_alloc(&x->c->arena, n * sizeof *x->uses);
    memset(x->uses, 0, n * sizeof *x->uses);
    typedef struct CopySite { unsigned block, index; } CopySite;
    Vec(CopySite) copies = {0};
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->op == LI_CALL && in->ty == LT_VOID && !in->b && !in->c_signature &&
                in->nargs == 5 && !strcmp(in->callee, "bhop_buf_copy"))
                vec_push(&x->c->arena, &copies, ((CopySite){b, i}));
            if (in->dst) {
                owner[in->dst] = owner[in->dst] ? UINT_MAX : b + 1;
                defs[in->dst] = in;
            }
            x->uses[in->a]++;
            x->uses[in->b]++;
            for (unsigned k = 0; k < in->nargs; k++) x->uses[f->call_args.items[in->first_arg + k]]++;
        }
        x->uses[bb->term.val]++;
        x->uses[bb->term.val2]++;
    }
    x->clean_width = arena_alloc(&x->c->arena, n);
    memset(x->clean_width, 0, n);
    for (unsigned v = 1; v < n; v++) {
        const LirInst *in = defs[v];
        if (!in || owner[v] == UINT_MAX || in->ty < LT_I8 || in->ty > LT_I32) continue;
        if (in->op == LI_ICMP) x->clean_width[v] = 1;
        else if (in->op == LI_LOAD || (in->ty == LT_I32 &&
            (commutative_alu(in->op) || in->op == LI_SUB || in->op == LI_SUB_OVF || in->op == LI_SELECT ||
             in->op == LI_ROR_IMM || in->op == LI_ROR || in->op == LI_ROL || in->op == LI_BSWAP ||
             in->op == LI_SHL || in->op == LI_LSHR || in->op == LI_ASHR ||
             in->op == LI_NOT || in->op == LI_NEG)))
            x->clean_width[v] = width_bits(in->ty);
    }
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        const LirInst *first = bb->insts.items;
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (!scalar_scratch_only(in)) first = in + 1;
            if (in->op == LI_VOR && in->ty == LT_V128 && in->dst && in->a && in->b &&
                owner[in->a] == b + 1 && owner[in->b] == b + 1 &&
                x->uses[in->a] == 1 && x->uses[in->b] == 1) {
                const LirInst *da = defs[in->a], *db = defs[in->b];
                if (da && db && da->a && da->a == db->a && da->imm == 16 && db->imm == 16 &&
                    ((da->op == LI_VLSHR_I32 && db->op == LI_VSHL_I32) ||
                     (da->op == LI_VSHL_I32 && db->op == LI_VLSHR_I32))) {
                    x->vror16_src[in->dst] = da->a;
                    x->folded[in->a] = true;
                    x->folded[in->b] = true;
                }
            }
            if (in->op == LI_SELECT && (scalar(in->ty) || fp(in->ty)))
                select_condition(x, f->call_args.items[in->first_arg], b, owner, defs, first, in);
            unsigned shift, odd;
            LirVReg index;
            if (scaled_product(x, in, &index, &shift, &odd) && !shift && odd != 1 &&
                owner[index] != UINT_MAX && owner[in->dst] != UINT_MAX)
                x->addresses[in->dst] = odd_product(index, odd);
            if (in->op == LI_ADD && (in->ty == LT_PTR || in->ty == LT_I64 || in->ty == LT_I32) &&
                owner[in->dst] != UINT_MAX && owner[in->a] != UINT_MAX && owner[in->b] != UINT_MAX) {
                Address addr = {.base = in->a, .index = in->b};
                for (unsigned side = 0; side < 2; side++) {
                    LirVReg v = side ? in->a : in->b;
                    const LirInst *def = defs[v];
                    if (!def) continue;
                    if (def->op == LI_CONST && (uint64_t)(int64_t)(int32_t)def->imm == def->imm) {
                        addr = (Address){.base = side ? in->b : in->a, .disp = (int32_t)def->imm};
                        break;
                    }
                    if (x->uses[v] != 1 || owner[v] != b + 1 || def >= in ||
                        def->ty != (in->ty == LT_PTR ? LT_I64 : in->ty) ||
                        !scaled_product(x, def, &index, &shift, &odd) || !shift ||
                        owner[index] == UINT_MAX) continue;
                    if (odd == 1 && owner[index] == b + 1 && defs[index] > def && defs[index] < in)
                        continue;
                    if (odd == 1) x->folded[v] = true;
                    else x->addresses[v] = odd_product(index, odd);
                    addr = (Address){.base = side ? in->b : in->a, .index = odd == 1 ? index : v,
                                     .scale = shift};
                    break;
                }
                if (in->ty == LT_I32 && !addr.scale) continue;
                /* An offset on the index contributes scale * offset to the
                 * displacement, e.g. base + (i + 1) * sizeof(T). The input
                 * vregs have unique definitions and will be kept live up to
                 * the actual memory instruction by assign_registers. */
                for (unsigned side = 0; side < 2; side++) {
                    LirVReg v = side ? addr.index : addr.base;
                    if (!v || owner[v] != b + 1 || x->uses[v] != 1 || defs[v] >= in) continue;
                    Address inner = x->addresses[v];
                    if (defs[v]->ty == LT_I32 && in->ty != LT_I32) continue;
                    if (!inner.base || inner.index) continue;
                    int64_t factor = side ? 1u << addr.scale : 1;
                    int64_t disp = addr.disp + factor * inner.disp;
                    if (disp < INT32_MIN || disp > INT32_MAX) continue;
                    addr.disp = (int32_t)disp;
                    if (side) addr.index = inner.base;
                    else addr.base = inner.base;
                    x->folded[v] = true;
                }
                x->addresses[in->dst] = addr;
            }
            if ((in->op == LI_LOAD || in->op == LI_STORE) &&
                owner[in->a] == b + 1 && x->uses[in->a] == 1 && defs[in->a]->ty != LT_I32 && x->addresses[in->a].base)
                x->folded[in->a] = true;
        }
        /* Fold multi-use pure `base + disp` addresses when every use is a load/store
         * address in the same block (e.g. Keccak state row pointers `base + 0x30`). */
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            LirVReg v = in->dst;
            if (!v || x->folded[v] || owner[v] != b + 1 || x->uses[v] < 2 ||
                in->ty == LT_I32 || !x->addresses[v].base || x->addresses[v].index)
                continue;
            unsigned mem_uses = 0;
            for (unsigned j = i + 1; j < bb->insts.len; j++) {
                const LirInst *u = &bb->insts.items[j];
                if ((u->op == LI_LOAD || u->op == LI_STORE) && u->a == v && u->b != v)
                    mem_uses++;
            }
            if (mem_uses == x->uses[v])
                x->folded[v] = true;
        }
        /* Fold a single-use load into the adjacent integer ALU instruction.
         * Only rematerialized constants and addresses can intervene. Direct
         * slot reads may later acquire a register home of their own. */
        const LirInst *prev = NULL;
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->op == LI_ICMP) select_flag_test(x, in, b, owner, defs);
            if (x->remat[in->dst]) continue;
            const LirInst *load = prev;
            prev = in;
            if (!load || load->op != LI_LOAD || load->ty != in->ty || !scalar(in->ty) ||
                x->uses[load->dst] != 1 || owner[load->dst] != b + 1 ||
                x->addresses[in->dst].base || x->folded[in->dst]) continue;
            bool commutes = commutative_alu(in->op);
            if (!(commutes || in->op == LI_SUB || in->op == LI_SUB_OVF) ||
                (load->dst != in->b && !(commutes && load->dst == in->a))) continue;
            const LirInst *addr = x->remat[load->a];
            if (addr && addr->op == LI_SLOT_ADDR) continue;
            x->load_operand[load->dst] = x->folded[load->a] ?
                x->addresses[load->a] : (Address){.base = load->a};
            x->folded[load->dst] = true;
        }
        if (bb->term.kind == LTERM_BR && bb->insts.len)
            select_condition(x, bb->term.val, b, owner, defs, first, bb->insts.items + bb->insts.len);
    }
    if (idom) select_loop_broadcasts(x, f, incoming_slots, idom, owner, defs);
    if (!copies.len) return;
    for (unsigned v = 1; v <= f->nvregs; v++)
        if (owner[v] == UINT_MAX) defs[v] = NULL;
    LirVReg *stored = NULL;
    for (unsigned k = 0; k < copies.len; k++) {
        CopySite site = copies.items[k];
        LirInst *in = &f->blocks.items[site.block].insts.items[site.index];
        const LirVReg *args = f->call_args.items + in->first_arg;
        static const uint8_t signature[] = {LT_PTR, LT_I64, LT_PTR, LT_I64, LT_I64};
        if (memcmp(f->call_arg_tys.items + in->first_arg, signature, sizeof signature)) continue;
        const LirInst *size = x->remat[args[4]];
        if (!size || size->op != LI_CONST || size->imm != 1) continue;
        if (!stored) stored = copy_pointer_stores(x, f, defs);
        unsigned slot = copy_source_slot(defs, stored, args[2]);
        unsigned blocks_left = 16;
        if (slot != UINT_MAX && recent_byte_store(f, defs, stored, slot, site.block, site.index, 48, &blocks_left))
            in->cond |= LCF_RECENT_BYTE_COPY;
    }
}

/* Inline vector operations use XMM0..5 and the scalar scratch registers.
 * Both GPR and XMM temporaries survive these instructions. Operations with
 * a libm fallback need frame homes and clobber caller-saved registers. */
static bool temporary_registers_available(const LirInst *in)
{
    if (in->ty != LT_V128) return scalar_scratch_only(in) || in->op == LI_VADDV ||
                                   in->op == LI_VLAST_U16 || in->op == LI_VSIGN_MASK_I32;
    switch (in->op) {
    case LI_VSHL_BYTES: case LI_VSHR_BYTES: case LI_VPACK_I32_I16:
    case LI_VEQ_I32: case LI_VANDNOT: case LI_VMAX_I16: case LI_VLSHR_I32: case LI_VSHL_I32:
    case LI_VZIP_LO_I16: case LI_VZIP_HI_I16: case LI_VDUP_LAST_I16:
    case LI_LOAD: case LI_STORE: case LI_VZERO: case LI_VDUP:
    case LI_VADD: case LI_VADD_OVF: case LI_VSUB: case LI_VMUL:
    case LI_VAND: case LI_VOR: case LI_VXOR: case LI_VCMEQ_U8:
    case LI_X86_SHA256RNDS2: case LI_X86_SHA256MSG1: case LI_X86_SHA256MSG2: case LI_X86_PALIGNR4:
    case LI_VSMIN: case LI_VSMAX: case LI_VFADD: case LI_VFSUB:
    case LI_VFMUL: case LI_VFDIV: case LI_VFSQRT: case LI_VFABS:
    case LI_VFMIN: case LI_VFMAX: case LI_VZIP1: case LI_VZIP2:
        return true;
    default: return false;
    }
}

static void assign_vector_registers(X86 *x, const LirFunc *f, const LiveRange *ranges)
{
    size_t n = (size_t)f->nvregs + 1;
    x->xmm_phys = arena_alloc(&x->c->arena, n);
    memset(x->xmm_phys, 0, n);
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        /* Pre-pass: coalesce in-block LI_LOAD from / LI_STORE to promoted vector slots
         * directly into their home XMM register whenever the slot is not clobbered. */
        if (x->vector_slot_phys) {
            unsigned next_store[16];
            unsigned next_barrier = UINT_MAX;
            for (unsigned k = 0; k < 16; k++) next_store[k] = UINT_MAX;
            for (unsigned end = bb->insts.len; end > 0; end--) {
                unsigned i = end - 1;
                const LirInst *in = &bb->insts.items[i];
                if (!temporary_registers_available(in)) next_barrier = i;
                if (in->ty != LT_V128) continue;
                const LirInst *addr = x->remat[in->a];
                if (!addr || addr->op != LI_SLOT_ADDR) continue;
                unsigned reg = x->vector_slot_phys[addr->slot];
                if (!reg) continue;
                if (in->op == LI_STORE) {
                    unsigned write = i;
                    unsigned p = i;
                    while (p && x->remat[bb->insts.items[p - 1].dst]) p--;
                    if (p && ranges[in->b].block == b + 1 && !ranges[in->b].second_block &&
                        ranges[in->b].last <= next_store[reg] && ranges[in->b].last < next_barrier) {
                        const LirInst *src = &bb->insts.items[p - 1];
                        if (src->dst == in->b && src->ty == LT_V128 && !x->xmm_phys[src->dst] &&
                            temporary_registers_available(src) && src->op != LI_VDUP && src->op != LI_VGATHER4_I32) {
                            x->xmm_phys[src->dst] = (uint8_t)reg;
                            write = p - 1;
                        }
                    }
                    next_store[reg] = write;
                } else if (in->op == LI_LOAD && in->dst && !x->xmm_phys[in->dst] &&
                           ranges[in->dst].block == b + 1 && !ranges[in->dst].second_block &&
                           ranges[in->dst].last <= next_store[reg] &&
                           ranges[in->dst].last < next_barrier) {
                    x->xmm_phys[in->dst] = (uint8_t)reg;
                }
            }
        }
        bool has_fminmax = false;
        for (unsigned i = 0; i < bb->insts.len; i++) {
            uint8_t op = bb->insts.items[i].op;
            if (op == LI_FMIN || op == LI_FMAX || op == LI_VFMIN || op == LI_VFMAX) {
                has_fminmax = true;
                break;
            }
        }
        unsigned min_vec_reg = has_fminmax ? 6u : 3u;
        unsigned available[16] = {0}, fence = 0;
        LirVReg owner[16] = {0};
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->ty != LT_V128 || !in->dst || x->xmm_phys[in->dst]) continue;
            const LiveRange *range = &ranges[in->dst];
            if (range->block != b + 1 || range->second_block) continue;
            if (fence < i) fence = i;
            while (fence < bb->insts.len && temporary_registers_available(&bb->insts.items[fence]))
                fence++;
            if (range->last >= fence) continue;
            unsigned blocked = x->block_vector_regs ? x->block_vector_regs[b] : 0u;
            /* Two-address dying-source coalescing (check lhs, then rhs for commutative ops). */
            LirVReg tied = in->a;
            bool comm = (in->op == LI_VADD || in->op == LI_VAND || in->op == LI_VOR ||
                         in->op == LI_VXOR || in->op == LI_VFADD || in->op == LI_VFMUL);
            if (comm && in->b && x->xmm_phys[in->b] && ranges[in->b].last == i &&
                !(blocked & (1u << x->xmm_phys[in->b])) &&
                (!tied || !x->xmm_phys[tied] || ranges[tied].last != i || (blocked & (1u << x->xmm_phys[tied]))))
                tied = in->b;
            unsigned lhs = tied ? x->xmm_phys[tied] : 0u;
            if (lhs >= min_vec_reg && lhs < x->first_broadcast_reg &&
                ranges[tied].last == i && !(blocked & (1u << lhs))) {
                x->xmm_phys[in->dst] = (uint8_t)lhs;
                available[lhs] = range->last + 1;
                owner[lhs] = in->dst;
                continue;
            }
            for (unsigned reg = min_vec_reg; reg < x->first_broadcast_reg; reg++) {
                if (available[reg] > i || (blocked & (1u << reg))) continue;
                x->xmm_phys[in->dst] = (uint8_t)reg;
                available[reg] = range->last + 1;
                owner[reg] = in->dst;
                break;
            }
            if (x->xmm_phys[in->dst]) continue;
            /* Chaitin-Briggs spill-cost-density eviction for XMM temporaries. */
            uint32_t best_cost = x->v_spill_cost ? x->v_spill_cost[in->dst] : 1u;
            uint32_t best_len = (range->last > i) ? (range->last - i) : 1u;
            unsigned best_last = range->last;
            int best_reg = -1;
            for (unsigned reg = min_vec_reg; reg < x->first_broadcast_reg; reg++) {
                if (blocked & (1u << reg)) continue;
                LirVReg ow = owner[reg];
                if (!ow || available[reg] <= i) continue;
                uint32_t oc = x->v_spill_cost ? x->v_spill_cost[ow] : 1u;
                uint32_t ol = (ranges[ow].last > i) ? (ranges[ow].last - i) : 1u;
                uint64_t lhs_w = (uint64_t)oc * (uint64_t)best_len;
                uint64_t rhs_w = (uint64_t)best_cost * (uint64_t)ol;
                if (lhs_w < rhs_w || (lhs_w == rhs_w && ranges[ow].last > best_last)) {
                    best_cost = oc;
                    best_len = ol;
                    best_last = ranges[ow].last;
                    best_reg = (int)reg;
                }
            }
            if (best_reg >= 0) {
                x->xmm_phys[owner[best_reg]] = 0;
                x->xmm_phys[in->dst] = (uint8_t)best_reg;
                owner[best_reg] = in->dst;
                available[best_reg] = range->last + 1;
            }
        }
    }
}

static void touch_condition(X86 *x, LiveRange *ranges, LirVReg v, unsigned b, unsigned i)
{
    if (x->tests) {
        touch(ranges, x->tests[v].value, b, i);
        touch(ranges, x->tests[v].mask, b, i);
    }
    const LirInst *cmp = x->conditions[v];
    if (cmp) {
        touch(ranges, cmp->a, b, i);
        touch(ranges, cmp->b, b, i);
    }
}

static unsigned assign_registers(X86 *x, LirFunc *f, LiveRange **out_ranges)
{
    size_t n = (size_t)f->nvregs + 1;
    LiveRange *ranges = arena_alloc(&x->c->arena, n * sizeof *ranges);
    memset(ranges, 0, n * sizeof *ranges);
    *out_ranges = ranges;
    x->phys = arena_alloc(&x->c->arena, n);
    memset(x->phys, 0, n);
    bool vector_slots = false;
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->ty == LT_V128 && (in->op == LI_LOAD || in->op == LI_STORE) &&
                x->remat[in->a] && x->remat[in->a]->op == LI_SLOT_ADDR)
                vector_slots = true;
            Address addr = x->addresses[in->dst];
            if ((in->op == LI_LOAD || in->op == LI_STORE) && x->folded[in->a])
                addr = x->addresses[in->a];
            if (x->load_operand[in->a].base) addr = x->load_operand[in->a];
            if (x->load_operand[in->b].base) addr = x->load_operand[in->b];
            if (in->op == LI_ICMP) touch_condition(x, ranges, in->dst, b, i);
            if (in->op == LI_SELECT)
                touch_condition(x, ranges, f->call_args.items[in->first_arg], b, i);
            if (x->vror16_src && x->vror16_src[in->dst])
                touch(ranges, x->vror16_src[in->dst], b, i);
            touch(ranges, addr.base, b, i);
            touch(ranges, addr.index, b, i);
            touch(ranges, in->a, b, i);
            touch(ranges, in->b, b, i);
            for (unsigned k = 0; k < in->nargs; k++)
                touch(ranges, f->call_args.items[in->first_arg + k], b, i);
            if (in->dst) {
                LiveRange *r = &ranges[in->dst];
                if (r->block) r->block = UINT_MAX; /* multiple defs or use before def */
                touch(ranges, in->dst, b, i);
                r->defined = scalar(in->ty);
            }
        }
        touch_condition(x, ranges, bb->term.val, b, bb->insts.len);
        touch(ranges, bb->term.val, b, bb->insts.len);
        touch(ranges, bb->term.val2, b, bb->insts.len);
    }
    x->vector_slot_phys = NULL;
    x->block_vector_regs = NULL;
    if (vector_slots) promote_slots(x, f, true);
    assign_vector_registers(x, f, ranges);
    unsigned promoted = promote_slots(x, f, false);
    unsigned next_store[16];
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        unsigned next_barrier = UINT_MAX;
        for (unsigned k = 0; k < 16; k++) next_store[k] = UINT_MAX;
        for (unsigned end = bb->insts.len; end > 0; end--) {
            unsigned i = end - 1;
            const LirInst *in = &bb->insts.items[i];
            const LirInst *addr = x->remat[in->a];
            if (!temporary_registers_available(in)) next_barrier = i;
            if (!addr || addr->op != LI_SLOT_ADDR) continue;
            unsigned reg = x->slot_phys[addr->slot];
            if (!reg) continue;
            if (in->op == LI_STORE) {
                unsigned write = i;
                /* Compute directly in a promoted slot when the producer is in the
                 * same block and nothing between producer and store reads/writes
                 * the slot's register (or crosses a barrier for caller-saved regs). */
                if (in->b && !x->phys[in->b] && !x->folded[in->b] &&
                    ranges[in->b].block == b + 1 && !ranges[in->b].second_block &&
                    ranges[in->b].last <= next_store[reg] &&
                    ((reg == 3 || reg >= 12) || ranges[in->b].last < next_barrier)) {
                    unsigned limit = i > 32 ? i - 32 : 0;
                    for (unsigned p = i; p > limit; p--) {
                        const LirInst *src = &bb->insts.items[p - 1];
                        if (src->dst == in->b) {
                            if (src->ty == in->ty &&
                                (src->op == LI_LOAD || src->op == LI_SELECT ||
                                 x->addresses[src->dst].base || commutative_alu(src->op) ||
                                 src->op == LI_SUB || src->op == LI_ROR_IMM || src->op == LI_BSWAP ||
                                 src->op == LI_NOT || src->op == LI_NEG ||
                                 ((src->op == LI_ROR || src->op == LI_ROL || src->op == LI_SHL ||
                                   src->op == LI_LSHR || src->op == LI_ASHR) &&
                                  src->b && x->remat[src->b] && x->remat[src->b]->op == LI_CONST))) {
                                x->phys[src->dst] = reg;
                                write = p - 1;
                            }
                            break;
                        }
                        if (!(reg == 3 || reg >= 12) && !temporary_registers_available(src)) break;
                        const LirInst *sa = x->remat[src->a];
                        if (sa && sa->op == LI_SLOT_ADDR &&
                            (src->op == LI_LOAD || src->op == LI_STORE) &&
                            x->slot_phys[sa->slot] == reg)
                            break;
                        if (src->dst && x->phys[src->dst] == reg) break;
                    }
                }
                next_store[reg] = write;
            }
            if (in->op == LI_LOAD && !x->phys[in->dst] && ranges[in->dst].block == b + 1) {
                if (!ranges[in->dst].second_block) {
                    if (ranges[in->dst].last <= next_store[reg] &&
                        ((reg == 3 || reg >= 12) || ranges[in->dst].last < next_barrier))
                        x->phys[in->dst] = reg;
                } else if ((reg == 3 || reg >= 12) && next_store[reg] == UINT_MAX) {
                    unsigned b2 = ranges[in->dst].second_block - 1;
                    bool is_succ = b2 != b &&
                        ((bb->term.kind == LTERM_JMP && bb->term.target == b2) ||
                         (bb->term.kind == LTERM_BR && (bb->term.target == b2 || bb->term.other == b2)));
                    if (is_succ) {
                        /* Only reuse across the edge if `b` is the unique predecessor of `b2`
                         * (no detour path `b -> ... -> b2` where `reg` might not be reserved),
                         * no other slot shares `reg`, and `b2` does not store to `reg` before the last use. */
                        unsigned n_preds = 0;
                        for (unsigned pb = 0; pb < f->blocks.len; pb++) {
                            const LirTerm *pt = &f->blocks.items[pb].term;
                            if ((pt->kind == LTERM_JMP && pt->target == b2) ||
                                (pt->kind == LTERM_BR && (pt->target == b2 || pt->other == b2))) {
                                if (++n_preds > 1) break;
                            }
                        }
                        unsigned owners = 0;
                        for (unsigned s = 0; s < f->slots.len; s++)
                            if (x->slot_phys[s] == reg) owners++;
                        bool clobbered = (n_preds != 1) || (owners != 1);
                        if (!clobbered) {
                            const LirBlock *sb = &f->blocks.items[b2];
                            unsigned lim = ranges[in->dst].second_last;
                            for (unsigned j = 0; j < sb->insts.len && j <= lim; j++) {
                                const LirInst *si = &sb->insts.items[j];
                                const LirInst *sa = x->remat[si->a];
                                if (si->op == LI_STORE && sa && sa->op == LI_SLOT_ADDR &&
                                    x->slot_phys[sa->slot] == reg) {
                                    clobbered = true;
                                    break;
                                }
                            }
                        }
                        if (!clobbered) {
                            x->phys[in->dst] = reg;
                            x->block_slot_regs[b2] |= (1u << reg);
                        }
                    }
                }
            }
        }
    }
    unsigned used = promoted;
    /* Global multi-block GPR allocation: keep hot cross-block SSA vregs (loop counters,
     * loop-invariant bases/bounds) in free callee-saved (or barrier-free caller-saved)
     * registers instead of unconditionally spilling them to stack. */
    if (f->blocks.len > 1 && f->blocks.len <= 512) {
        unsigned nb = f->blocks.len;
        unsigned nwords = (nb + 63u) / 64u;
        /* Track single-def block/inst and use-block bitsets for cross-block candidates. */
        unsigned *def_blk = arena_alloc(&x->c->arena, n * sizeof *def_blk);
        unsigned *def_idx = arena_alloc(&x->c->arena, n * sizeof *def_idx);
        memset(def_blk, 0, n * sizeof *def_blk);
        memset(def_idx, 0, n * sizeof *def_idx);
        bool *blk_bar = arena_alloc(&x->c->arena, nb * sizeof *blk_bar);
        unsigned *blk_last_bar = arena_alloc(&x->c->arena, nb * sizeof *blk_last_bar);
        memset(blk_bar, 0, nb * sizeof *blk_bar);
        memset(blk_last_bar, 0, nb * sizeof *blk_last_bar);
        for (unsigned b = 0; b < nb; b++) {
            const LirBlock *bb = &f->blocks.items[b];
            for (unsigned i = 0; i < bb->insts.len; i++) {
                const LirInst *in = &bb->insts.items[i];
                if (!temporary_registers_available(in)) {
                    blk_bar[b] = true;
                    blk_last_bar[b] = i;
                }
                if (in->dst) {
                    if (!def_blk[in->dst]) { def_blk[in->dst] = b + 1u; def_idx[in->dst] = i; }
                    else def_blk[in->dst] = UINT_MAX;
                }
            }
        }
        /* Collect top 64 cross-block scalar SSA vregs sorted by spill cost descending. */
        LirVReg gcands[64];
        unsigned ngc = 0;
        for (LirVReg v = 1; v < n; v++) {
            LiveRange *r = &ranges[v];
            if (x->phys[v] || !r->defined || x->remat[v] || x->folded[v]) continue;
            if (!def_blk[v] || def_blk[v] == UINT_MAX) continue;
            if (r->block != UINT_MAX && !r->second_block) continue;
            if (x->uses[v] < 2u) continue;
            uint32_t vc = x->v_spill_cost ? x->v_spill_cost[v] : 1u;
            if (vc <= 2u) continue;
            if (ngc < 64u) {
                gcands[ngc++] = v;
            } else {
                unsigned mi = 0;
                uint32_t mc = x->v_spill_cost ? x->v_spill_cost[gcands[0]] : 1u;
                for (unsigned k = 1; k < 64u; k++) {
                    uint32_t kc = x->v_spill_cost ? x->v_spill_cost[gcands[k]] : 1u;
                    if (kc < mc) { mc = kc; mi = k; }
                }
                if (vc > mc) gcands[mi] = v;
            }
        }
        if (ngc > 0) {
            for (unsigned i = 1; i < ngc; i++) {
                LirVReg kv = gcands[i];
                uint32_t kc = x->v_spill_cost ? x->v_spill_cost[kv] : 1u;
                unsigned j = i;
                while (j > 0 && (x->v_spill_cost ? x->v_spill_cost[gcands[j - 1]] : 1u) < kc) {
                    gcands[j] = gcands[j - 1];
                    j--;
                }
                gcands[j] = kv;
            }
            int8_t *v_gidx = arena_alloc(&x->c->arena, n * sizeof *v_gidx);
            memset(v_gidx, -1, n * sizeof *v_gidx);
            for (unsigned gi = 0; gi < ngc; gi++) v_gidx[gcands[gi]] = (int8_t)gi;
            uint64_t *use_blks = arena_alloc(&x->c->arena, (size_t)ngc * nwords * sizeof *use_blks);
            memset(use_blks, 0, (size_t)ngc * nwords * sizeof *use_blks);
            #define MARK_GUSE(v_, b_) do { \
                LirVReg _gv = (v_); \
                if (_gv && _gv < n && v_gidx[_gv] >= 0) \
                    use_blks[(size_t)v_gidx[_gv] * nwords + ((b_) >> 6)] |= (UINT64_C(1) << ((b_) & 63u)); \
            } while (0)
            for (unsigned b = 0; b < nb; b++) {
                const LirBlock *bb = &f->blocks.items[b];
                for (unsigned i = 0; i < bb->insts.len; i++) {
                    const LirInst *in = &bb->insts.items[i];
                    Address addr = x->addresses[in->dst];
                    if ((in->op == LI_LOAD || in->op == LI_STORE) && x->folded[in->a])
                        addr = x->addresses[in->a];
                    if (x->load_operand[in->a].base) addr = x->load_operand[in->a];
                    if (x->load_operand[in->b].base) addr = x->load_operand[in->b];
                    MARK_GUSE(addr.base, b);
                    MARK_GUSE(addr.index, b);
                    MARK_GUSE(in->a, b);
                    MARK_GUSE(in->b, b);
                    if (x->vror16_src && x->vror16_src[in->dst])
                        MARK_GUSE(x->vror16_src[in->dst], b);
                    if (in->op == LI_ICMP && x->tests) {
                        MARK_GUSE(x->tests[in->dst].value, b);
                        MARK_GUSE(x->tests[in->dst].mask, b);
                    }
                    if (in->op == LI_SELECT && x->tests) {
                        LirVReg cv = f->call_args.items[in->first_arg];
                        MARK_GUSE(x->tests[cv].value, b);
                        MARK_GUSE(x->tests[cv].mask, b);
                    }
                    for (unsigned k = 0; k < in->nargs; k++)
                        MARK_GUSE(f->call_args.items[in->first_arg + k], b);
                }
                MARK_GUSE(bb->term.val, b);
                MARK_GUSE(bb->term.val2, b);
                if (bb->term.val && x->tests) {
                    MARK_GUSE(x->tests[bb->term.val].value, b);
                    MARK_GUSE(x->tests[bb->term.val].mask, b);
                }
            }
            #undef MARK_GUSE
            /* Build predecessor lists for reverse BFS. */
            unsigned *pcnt = arena_alloc(&x->c->arena, (nb + 1u) * sizeof *pcnt);
            memset(pcnt, 0, (nb + 1u) * sizeof *pcnt);
            for (unsigned b = 0; b < nb; b++) {
                const LirTerm *t = &f->blocks.items[b].term;
                if (t->kind == LTERM_JMP && t->target < nb) pcnt[t->target]++;
                else if (t->kind == LTERM_BR) {
                    if (t->target < nb) pcnt[t->target]++;
                    if (t->other < nb) pcnt[t->other]++;
                }
            }
            unsigned *poff = arena_alloc(&x->c->arena, (nb + 2u) * sizeof *poff);
            poff[0] = 0;
            for (unsigned b = 0; b < nb; b++) poff[b + 1u] = poff[b] + pcnt[b];
            unsigned *preds = arena_alloc(&x->c->arena, (poff[nb] + 1u) * sizeof *preds);
            unsigned *pcur = arena_alloc(&x->c->arena, (nb + 1u) * sizeof *pcur);
            memcpy(pcur, poff, nb * sizeof *pcur);
            for (unsigned b = 0; b < nb; b++) {
                const LirTerm *t = &f->blocks.items[b].term;
                if (t->kind == LTERM_JMP && t->target < nb) preds[pcur[t->target]++] = b;
                else if (t->kind == LTERM_BR) {
                    if (t->target < nb) preds[pcur[t->target]++] = b;
                    if (t->other < nb) preds[pcur[t->other]++] = b;
                }
            }
            unsigned *bfs_q = arena_alloc(&x->c->arena, (nb + 1u) * sizeof *bfs_q);
            uint64_t live_b[8]; /* 8 * 64 = 512 blocks */
            static const unsigned g_caller[] = {7, 6, 8, 9};
            for (unsigned gi = 0; gi < ngc; gi++) {
                LirVReg v = gcands[gi];
                unsigned db = def_blk[v] - 1u;
                memset(live_b, 0, nwords * sizeof(uint64_t));
                unsigned qh = 0, qt = 0;
                const uint64_t *ub = use_blks + (size_t)gi * nwords;
                for (unsigned b = 0; b < nb; b++) {
                    if (ub[b >> 6] & (UINT64_C(1) << (b & 63u))) {
                        live_b[b >> 6] |= (UINT64_C(1) << (b & 63u));
                        if (b != db) bfs_q[qt++] = b;
                    }
                }
                live_b[db >> 6] |= (UINT64_C(1) << (db & 63u));
                while (qh < qt) {
                    unsigned cur = bfs_q[qh++];
                    for (unsigned pi = poff[cur]; pi < poff[cur + 1u]; pi++) {
                        unsigned pr = preds[pi];
                        if (!(live_b[pr >> 6] & (UINT64_C(1) << (pr & 63u)))) {
                            live_b[pr >> 6] |= (UINT64_C(1) << (pr & 63u));
                            if (pr != db) bfs_q[qt++] = pr;
                        }
                    }
                }
                unsigned blocked_mask = 0;
                bool crosses_bar = false;
                uint8_t v_depth = x->v_max_depth ? x->v_max_depth[v] : 0;
                bool starves_deeper = false;
                for (unsigned b = 0; b < nb; b++) {
                    if (!(live_b[b >> 6] & (UINT64_C(1) << (b & 63u)))) continue;
                    if (x->loop_depth[b] > v_depth) { starves_deeper = true; break; }
                    blocked_mask |= x->block_slot_regs[b];
                    if (b == db) {
                        if (blk_bar[b] && blk_last_bar[b] > def_idx[v]) crosses_bar = true;
                    } else if (blk_bar[b]) {
                        crosses_bar = true;
                    }
                }
                if (starves_deeper) continue;
                unsigned chosen = 0;
                if (!crosses_bar) {
                    /* Preserve at least 1 caller-saved temp in {rdi,rsi,r8,r9} (plus r10,r11)
                     * so inner loops always have >= 3 temp registers. */
                    unsigned caller_used = 0;
                    for (unsigned k = 0; k < sizeof g_caller / sizeof *g_caller; k++) {
                        if (blocked_mask & (1u << g_caller[k])) caller_used++;
                    }
                    if (caller_used < 3u) {
                        for (unsigned k = 0; k < sizeof g_caller / sizeof *g_caller; k++) {
                            if (!(blocked_mask & (1u << g_caller[k]))) { chosen = g_caller[k]; break; }
                        }
                    }
                }
                if (!chosen) {
                    for (unsigned k = 0; k < 5u; k++) {
                        if (!(blocked_mask & (1u << saved_regs[k]))) {
                            chosen = saved_regs[k];
                            if (used <= k) used = k + 1u;
                            break;
                        }
                    }
                }
                if (chosen) {
                    x->phys[v] = (uint8_t)chosen;
                    for (unsigned b = 0; b < nb; b++) {
                        if (live_b[b >> 6] & (UINT64_C(1) << (b & 63u)))
                            x->block_slot_regs[b] |= (1u << chosen);
                    }
                }
            }
        }
    }
    for (unsigned b = 0; b < f->blocks.len; b++) {
        static const unsigned temps[] = {10, 11, 8, 9, 6, 7};
        unsigned available[5] = {0}, volatile_free[sizeof temps / sizeof *temps] = {0};
        LirVReg saved_owner[5] = {0}, volatile_owner[sizeof temps / sizeof *temps] = {0};
        unsigned fence = 0;
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            if (fence < i) fence = i;
            while (fence < bb->insts.len && temporary_registers_available(&bb->insts.items[fence])) fence++;
            LirVReg v = bb->insts.items[i].dst;
            LiveRange *r = &ranges[v];
            if (x->phys[v] || !r->defined || r->block != b + 1 || r->second_block || x->remat[v] || x->folded[v]) continue;
            bool can_temp = r->last < fence || (fence == bb->insts.len && r->last == fence);
            /* A two-address operation can overwrite its first operand at
             * its final use. Never recycle a dedicated slot register.
             * SELECT initializes its destination from the chosen arm. */
            const LirInst *in = &bb->insts.items[i];
            LirVReg tied = in->op == LI_SELECT && !x->remat[in->a] ? in->b : in->a;
            if (commutative_alu(in->op) && ranges[in->b].last == i &&
                (x->remat[tied] || !x->phys[tied] || ranges[tied].last != i))
                tied = in->b;
            unsigned tied_reg = x->phys[tied];
            if (tied_reg && ranges[tied].last == i && !(x->block_slot_regs[b] & (1u << tied_reg))) {
                if (can_temp) {
                    for (unsigned k = 0; k < sizeof temps / sizeof *temps; k++) {
                        if (temps[k] != tied_reg) continue;
                        x->phys[v] = tied_reg;
                        volatile_free[k] = r->last + 1;
                        volatile_owner[k] = v;
                        break;
                    }
                    if (x->phys[v]) continue;
                }
                for (unsigned k = 0; k < 5; k++) {
                    if (saved_regs[k] != tied_reg) continue;
                    x->phys[v] = tied_reg;
                    available[k] = r->last + 1;
                    saved_owner[k] = v;
                    if (used <= k) used = k + 1;
                    break;
                }
                if (x->phys[v]) continue;
            }
            if (can_temp) {
                for (unsigned k = 0; k < sizeof temps / sizeof *temps; k++) {
                    if (volatile_free[k] > i || (x->block_slot_regs[b] & (1u << temps[k]))) continue;
                    x->phys[v] = temps[k];
                    volatile_free[k] = r->last + 1;
                    volatile_owner[k] = v;
                    break;
                }
                if (x->phys[v]) continue;
            }
            for (unsigned k = 0; k < 5; k++) {
                if (available[k] > i || (x->block_slot_regs[b] & (1u << saved_regs[k]))) continue;
                available[k] = r->last + 1;
                saved_owner[k] = v;
                x->phys[v] = saved_regs[k];
                if (used <= k) used = k + 1;
                break;
            }
            if (x->phys[v]) continue;
            /* Chaitin-Briggs spill-cost-density eviction: compare `spill_cost / remaining_len`
             * so multi-use values (like Keccak d0..d4 or loop base pointers) outrank 1-use
             * temporaries while short intermediates still evict cold long-lived ranges. */
            uint32_t v_cost = x->v_spill_cost ? x->v_spill_cost[v] : 1u;
            uint32_t best_cost = v_cost;
            uint32_t best_len = (r->last > i) ? (r->last - i) : 1u;
            unsigned best_last = r->last;
            int best_temp = -1, best_saved = -1;
            if (can_temp) {
                for (unsigned k = 0; k < sizeof temps / sizeof *temps; k++) {
                    if (x->block_slot_regs[b] & (1u << temps[k])) continue;
                    LirVReg ow = volatile_owner[k];
                    if (ow && volatile_free[k] > i) {
                        uint32_t oc = x->v_spill_cost ? x->v_spill_cost[ow] : 1u;
                        uint32_t ol = (ranges[ow].last > i) ? (ranges[ow].last - i) : 1u;
                        uint64_t lhs_w = (uint64_t)oc * (uint64_t)best_len;
                        uint64_t rhs_w = (uint64_t)best_cost * (uint64_t)ol;
                        if (lhs_w < rhs_w || (lhs_w == rhs_w && ranges[ow].last > best_last)) {
                            best_cost = oc;
                            best_len = ol;
                            best_last = ranges[ow].last;
                            best_temp = (int)k;
                            best_saved = -1;
                        }
                    }
                }
            }
            for (unsigned k = 0; k < 5; k++) {
                if (x->block_slot_regs[b] & (1u << saved_regs[k])) continue;
                LirVReg ow = saved_owner[k];
                if (ow && available[k] > i) {
                    uint32_t oc = x->v_spill_cost ? x->v_spill_cost[ow] : 1u;
                    uint32_t ol = (ranges[ow].last > i) ? (ranges[ow].last - i) : 1u;
                    uint64_t lhs_w = (uint64_t)oc * (uint64_t)best_len;
                    uint64_t rhs_w = (uint64_t)best_cost * (uint64_t)ol;
                    if (lhs_w < rhs_w || (lhs_w == rhs_w && ranges[ow].last > best_last)) {
                        best_cost = oc;
                        best_len = ol;
                        best_last = ranges[ow].last;
                        best_saved = (int)k;
                        best_temp = -1;
                    }
                }
            }
            if (best_temp >= 0) {
                x->phys[volatile_owner[best_temp]] = 0;
                x->phys[v] = temps[best_temp];
                volatile_owner[best_temp] = v;
                volatile_free[best_temp] = r->last + 1;
            } else if (best_saved >= 0) {
                x->phys[saved_owner[best_saved]] = 0;
                x->phys[v] = saved_regs[best_saved];
                saved_owner[best_saved] = v;
                available[best_saved] = r->last + 1;
            }
        }
    }
    return used;
}

static void saved_reg_frame(X86 *x, unsigned reg, int32_t offset, bool restore)
{
    byte(x, reg >= 8 ? 0x4c : 0x48); byte(x, restore ? 0x8b : 0x89);
    frame_operand(x, reg, offset);
}

/* Align entries and loop headers using at most two NOP instructions. */
static void align_text_16(X86 *x)
{
    static const uint8_t nop[][8] = {
        {0x90}, {0x66, 0x90}, {0x0f, 0x1f, 0x00}, {0x0f, 0x1f, 0x40, 0x00},
        {0x0f, 0x1f, 0x44, 0, 0}, {0x66, 0x0f, 0x1f, 0x44, 0, 0},
        {0x0f, 0x1f, 0x80, 0, 0, 0, 0}, {0x0f, 0x1f, 0x84, 0, 0, 0, 0, 0},
    };
    unsigned padding = (0u - x->obj->text.len) & 15;
    while (padding) {
        unsigned size = padding > 8 ? 8 : padding;
        for (unsigned i = 0; i < size; i++) byte(x, nop[size - 1][i]);
        padding -= size;
    }
}

static bool emit_function(X86 *x, LirFunc *f)
{
    if (!f->blocks.len)
        return false;
    if (f->ret_ty != LT_VOID && !scalar(f->ret_ty) && !fp(f->ret_ty))
        return false;
    x->fn = f;
    x->jumps.len = 0;
    x->panics.len = 0;
    uint64_t frame = 0;
    size_t n = (size_t)f->nvregs + 1;
    x->word_access = arena_alloc(&x->c->arena, n * sizeof *x->word_access);
    memset(x->word_access, 0, n * sizeof *x->word_access);
    bool *used_slots = arena_alloc(&x->c->arena, f->slots.len + 1);
    memset(used_slots, 0, f->slots.len + 1);
    bool has_memory_vectors = false;
    unsigned incoming_slots = f->ret_ty != LT_VOID;
    for (unsigned i = 0; i < f->param_tys.len; i++)
        incoming_slots += f->param_tys.items[i] != LT_VOID;
    x->spill_disp = arena_alloc(&x->c->arena, n * sizeof *x->spill_disp);
    x->remat = arena_alloc(&x->c->arena, n * sizeof *x->remat);
    memset(x->spill_disp, 0, n * sizeof *x->spill_disp);
    memset(x->remat, 0, n * sizeof *x->remat);
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->op == LI_SLOT_ADDR) used_slots[in->slot] = true;
            if ((in->op == LI_LOAD || in->op == LI_STORE) &&
                (in->ty == LT_I64 || in->ty == LT_PTR || in->ty == LT_F64))
                x->word_access[in->a] = true;
            if (in->op == LI_V16_BINOP || in->op == LI_VF_BINOP ||
                in->op == LI_V16_ANY || in->op == LI_V16_ALL || in->op == LI_V16_BITMASK)
                has_memory_vectors = true;
            if (!in->dst) continue;
            bool simple = in->op == LI_CONST ||
                (in->op == LI_SLOT_ADDR && f->slots.items[in->slot].align <= 16);
            x->remat[in->dst] = simple && !x->spill_disp[in->dst] ? in : NULL;
            x->spill_disp[in->dst] = 1;
        }
    }
    if (has_memory_vectors) {
        select_mask_representation(x, incoming_slots);
        assign_mask_registers(x);
    }
    bool *loop_headers;
    int32_t *idom = NULL;
    LirLiveness lv = lir_compute_liveness_weights(&x->c->arena, f);
    if (has_memory_vectors) {
        x->loop_depth = lir_loop_depths(&x->c->arena, f, &idom, &loop_headers);
    } else {
        x->loop_depth = lv.loop_depth;
        loop_headers = lv.loop_headers;
    }
    x->is_cold = lv.is_cold;
    x->v_spill_cost = lv.v_spill_cost;
    x->v_max_depth = lv.v_max_depth;
    x->broadcast_slot = x->broadcast_use = NULL;
    x->first_broadcast_reg = 16;
    select_operands(x, f, incoming_slots, idom);
    if (has_memory_vectors) {
        for (unsigned v = 1; v <= f->nvregs; v++)
            if (x->mask_regs[mask_slot(x, v)]) x->folded[v] = true;
    }
    LiveRange *ranges = NULL;
    unsigned saved = assign_registers(x, f, &ranges);
    frame = 8 * saved;
    /* Reuse 8-byte spill slots across non-overlapping single-block vregs so
     * high-pressure blocks stay compact and keep 1-byte rbp displacements. */
    unsigned spill_pool_free[256];
    int32_t spill_pool_disp[256];
    unsigned n_pool = 0;
    for (unsigned b = 0; b < f->blocks.len; b++) {
        memset(spill_pool_free, 0, n_pool * sizeof *spill_pool_free);
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            LirVReg v = bb->insts.items[i].dst;
            if (!v || x->spill_disp[v] != 1 || x->remat[v] || x->folded[v] || x->phys[v] || x->xmm_phys[v])
                continue;
            if (ranges[v].block != b + 1 || ranges[v].second_block)
                continue;
            int slot_idx = -1;
            for (unsigned k = 0; k < n_pool; k++) {
                if (spill_pool_free[k] <= i) { slot_idx = (int)k; break; }
            }
            if (slot_idx >= 0) {
                x->spill_disp[v] = spill_pool_disp[slot_idx];
                spill_pool_free[slot_idx] = ranges[v].last + 1;
            } else if (n_pool < 256) {
                frame += 8;
                if (frame > INT32_MAX) return false;
                spill_pool_disp[n_pool] = -(int32_t)frame;
                spill_pool_free[n_pool] = ranges[v].last + 1;
                x->spill_disp[v] = spill_pool_disp[n_pool++];
            }
        }
    }
    for (unsigned v = 1; v <= f->nvregs; v++) {
        if (x->spill_disp[v] == 1 && !x->remat[v] && !x->folded[v] && !x->phys[v] && !x->xmm_phys[v]) {
            frame += 8;
            if (frame > INT32_MAX) return false;
            x->spill_disp[v] = -(int32_t)frame;
        }
    }
    x->vec_disp = arena_alloc(&x->c->arena, ((size_t)f->nvregs + 1) * sizeof *x->vec_disp);
    memset(x->vec_disp, 0, ((size_t)f->nvregs + 1) * sizeof *x->vec_disp);
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->ty == LT_V128 && in->dst && !x->xmm_phys[in->dst] && !x->vec_disp[in->dst]) {
                frame = (frame + 31) & ~UINT64_C(15);
                if (frame > INT32_MAX) return false;
                x->vec_disp[in->dst] = -(int32_t)frame;
            }
        }
    }
    bool *slot_needs_frame = arena_alloc(&x->c->arena, ((size_t)f->slots.len + 1u) * sizeof *slot_needs_frame);
    for (unsigned i = 0; i < f->slots.len; i++)
        slot_needs_frame[i] = (i < incoming_slots) || used_slots[i];
    if (!lir_color_stack_slots(&x->c->arena, f, incoming_slots, slot_needs_frame, 16u, &frame))
        return false;
    CValue result = {0};
    CValue *params = NULL;
    if (f->c_signature) {
        params = arena_alloc(&x->c->arena, f->param_tys.len * sizeof *params);
        memset(params, 0, f->param_tys.len * sizeof *params);
        if (f->c_signature->result) {
            if (!classify_c(x->c, f->c_signature->result, &result)) return false;
            if (!result.memory) {
                frame = (frame + 31) & ~UINT64_C(15);
                if (frame > INT32_MAX) return false;
                result.frame = -(int32_t)frame;
                result_regs(&result);
            }
        }
        for (unsigned i = 0; i < f->param_tys.len; i++) {
            TypeId t = f->c_signature->args[i];
            if (!t) continue;
            if (!classify_c(x->c, t, &params[i])) return false;
            if (!params[i].memory) {
                frame = (frame + 31) & ~UINT64_C(15);
                if (frame > INT32_MAX) return false;
                params[i].frame = -(int32_t)frame;
            }
        }
    }
    frame = (frame + 15) & ~UINT64_C(15);
    if (frame > INT32_MAX) return false;
    if (!x->c->opt_debug) align_text_16(x);
    unsigned start = x->obj->text.len;
    byte(x, 0x55); /* push rbp; mov rbp,rsp */
    byte(x, 0x48); byte(x, 0x89); byte(x, 0xe5);
    adjust_stack(x, frame, true);
    for (unsigned k = 0; k < saved; k++)
        saved_reg_frame(x, saved_regs[k], -8 * (int32_t)(k + 1), false);
    unsigned slot = f->ret_ty != LT_VOID;
    CallLayout incoming = {0};
    unsigned initialized = 0;
    for (unsigned i = 0; i < f->param_tys.len; i++) {
        uint8_t ty = f->param_tys.items[i];
        if (ty == LT_VOID) continue;
        ArgLoc loc;
        if (slot >= f->slots.len) return false;
        int32_t disp = f->slots.items[slot++].offset;
        if ((i == 0 && result.size && !result.memory) || (params && params[i].size)) {
            int32_t addr = result.frame;
            if (params[i].size) {
                CValue *v = &params[i];
                if (!place_c(&incoming, v)) return false;
                if (!v->memory) c_parts(x, v, true, false);
                addr = v->memory ? (int32_t)(16 + v->stage) : v->frame;
            }
            byte(x, 0x48); byte(x, 0x8d); frame_operand(x, 0, addr);
            saved_reg_frame(x, 0, disp, false);
            continue;
        }
        if (!next_arg(&incoming, ty, &loc)) return false;
        if (loc.kind == ARG_FP) {
            fp_frame(x, loc.index, disp, ty, false);
            continue;
        }
        unsigned home = x->slot_phys[slot - 1];
        if (home && loc.kind == ARG_GP) {
            /* Unconsumed SysV argument registers still hold later scalar
             * or aggregate arguments. Stage a conflicting move in its frame
             * slot until every incoming argument has been consumed. */
            bool available = true;
            for (unsigned j = incoming.gp; j < sizeof arg_regs / sizeof *arg_regs; j++)
                if (home == arg_regs[j]) available = false;
            if (available) {
                move_slot_value(x, home, loc.index, ty);
                initialized |= 1u << home;
                continue;
            }
        }
        unsigned reg = loc.index;
        if (loc.kind == ARG_STACK) {
            reg = 0;
            byte(x, 0x48); byte(x, 0x8b); frame_operand(x, 0, 16 + loc.index);
        }
        if (ty == LT_F32) ty = LT_I32;
        if (ty == LT_F64) ty = LT_I64;
        if (ty == LT_I16) byte(x, 0x66);
        uint8_t rex = 0x40 | (reg >= 8 ? 4 : 0) | (ty == LT_I64 || ty == LT_PTR ? 8 : 0);
        if (rex != 0x40 || ty == LT_I8) byte(x, rex);
        byte(x, ty == LT_I8 ? 0x88 : 0x89);
        frame_operand(x, reg, disp);
    }
    /* Finish staged moves after consuming all ABI registers. Incoming
     * slots interfere at entry, so their register homes are distinct. */
    for (unsigned k = f->ret_ty != LT_VOID; k < slot; k++) {
        unsigned reg = x->slot_phys[k];
        if (!reg || (initialized & (1u << reg))) continue;
        unsigned size = f->slots.items[k].size;
        byte(x, (size == 8 ? 0x48 : 0x40) | (reg >= 8 ? 4 : 0));
        if (size < 4) { byte(x, 0x0f); byte(x, size == 1 ? 0xb6 : 0xb7); }
        else byte(x, 0x8b);
        frame_operand(x, reg, f->slots.items[k].offset);
    }
    uint32_t *blocks = arena_alloc(&x->c->arena, f->blocks.len * sizeof *blocks);
    uint32_t *order = arena_alloc(&x->c->arena, (f->blocks.len + 1) * sizeof *order);
    unsigned count = lir_layout_blocks(&x->c->arena, f, x->loop_depth, order);
    for (unsigned i = 0; i < count; i++) {
        unsigned b = order[i];
        unsigned next = i + 1 < count ? order[i + 1] : UINT_MAX;
        const LirBlock *bb = &f->blocks.items[b];
        if (loop_headers[b]) align_text_16(x);
        blocks[b] = x->obj->text.len;
        unsigned reduction_cc = 0;
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->file_id && in->line)
                vec_push(&x->c->arena, &x->obj->debug_lines,
                         ((NativeLineEntry){x->obj->text.len, in->file_id, in->line, in->col}));
            /* A range check followed by its remaining length can use one
             * subtraction. JA accepts exactly len > index, including when
             * either operand has its high bit set. */
            if (in->op == LI_CHECK_BOUNDS && i + 1 < bb->insts.len) {
                const LirInst *sub = in + 1;
                if (sub->op == LI_SUB && sub->ty == LT_I64 && sub->a == in->b &&
                    sub->b == in->a && !x->folded[sub->dst]) {
                    integer_binary(x, sub);
                    check(x, in, 7, "index-out-of-bounds");
                    i++;
                    continue;
                }
            }
            if (i + 1 == bb->insts.len && bb->term.kind == LTERM_BR &&
                bb->term.val == in->dst && x->uses[in->dst] == 1 &&
                (in->op == LI_V16_ANY || in->op == LI_V16_ALL))
                reduction_cc = byte_mask(x, in, true);
            else if (!instruction(x, bb, i, in))
                return false;
        }
        const LirTerm *t = &bb->term;
        switch (t->kind) {
        case LTERM_RET:
            if (result.size) {
                if (result.memory) saved_reg_frame(x, 0, f->slots.items[0].offset, true);
                else c_parts(x, &result, true, true);
            }
            if (t->val2) spill(x, 2, t->val2, true);
            if (fp(f->ret_ty) && t->val) fp_load(x, 0, t->val, f->ret_ty);
            else if (t->val) spill(x, 0, t->val, true);
            for (unsigned k = 0; k < saved; k++)
                saved_reg_frame(x, saved_regs[k], -8 * (int32_t)(k + 1), true);
            /* Outgoing argument areas have been released at every return.
             * Small fixed frames can restore rsp independently of rbp. */
            if (frame <= INT8_MAX) {
                adjust_stack(x, frame, false);
                byte(x, 0x5d); /* pop rbp */
            } else {
                byte(x, 0xc9); /* leave */
            }
            byte(x, 0xc3);
            break;
        case LTERM_BR: {
            unsigned branch_cc = reduction_cc ? reduction_cc : condition_flags(x, t->val);
            byte(x, 0x0f);
            if (t->target == next) {
                byte(x, 0x80 | (branch_cc ^ 1)); jump(x, t->other);
            } else {
                byte(x, 0x80 | branch_cc); jump(x, t->target);
                if (t->other != next) { byte(x, 0xe9); jump(x, t->other); }
            }
            break;
        }
        case LTERM_JMP:
            if (t->target != next) { byte(x, 0xe9); jump(x, t->target); }
            break;
        case LTERM_UNREACHABLE:
            byte(x, 0x0f); byte(x, 0x0b); /* ud2 */
            break;
        default:
            return false;
        }
    }
    for (unsigned i = 0; i < x->panics.len; i++) emit_panic(x, x->panics.items[i]);
    for (unsigned i = 0; i < x->jumps.len; i++) {
        Jump j = x->jumps.items[i];
        patch_rel32(x, j.disp, blocks[j.target]);
    }
    uint32_t sym_idx = x->obj->syms.len;
    vec_push(&x->c->arena, &x->obj->syms,
             ((NativeSym){f->name, start, x->obj->text.len - start, f->exported, f->keep}));
    static const uint8_t x86_dwarf_gpr[16] = {
        0, 2, 1, 3, 7, 6, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15
    };
    for (uint32_t i = 0; i < f->debug_vars.len; i++) {
        const LirDebugVar *dv = &f->debug_vars.items[i];
        if (dv->slot >= f->slots.len) continue;
        uint8_t lk = 0;
        int32_t lv = 0;
        if (x->slot_phys && x->slot_phys[dv->slot]) {
            lk = 1;
            lv = (int32_t)x86_dwarf_gpr[x->slot_phys[dv->slot] & 15u];
        } else if (x->vector_slot_phys && x->vector_slot_phys[dv->slot]) {
            lk = 2;
            lv = (int32_t)x->vector_slot_phys[dv->slot];
        } else if (f->slots.items[dv->slot].offset != 0) {
            lk = 0;
            lv = f->slots.items[dv->slot].offset;
        } else {
            continue;
        }
        vec_push(&x->c->arena, &x->obj->debug_vars, ((NativeDebugVar){
            .sym_idx = sym_idx,
            .name = dv->name,
            .loc_val = lv,
            .loc_kind = lk,
            .dbg_type = dv->dbg_type,
            .is_param = dv->is_param,
            .by_ptr = dv->by_ptr,
        }));
    }
    return true;
}

bool x86_64_emit_program(Compiler *c, const TargetSpec *tgt, const LirProgram *lp, NativeObj *obj)
{
    if (tgt->abi != TARGET_ABI_SYSV_AMD64 || tgt->obj_fmt != TARGET_OBJ_ELF64)
        return false;
    X86 x = {.c = c, .obj = obj, .program = lp};
    for (unsigned i = 0; i < lp->rodata.len; i++)
        vec_push(&c->arena, &obj->rodata, lp->rodata.items[i]);
    for (unsigned i = 0; i < lp->data.len; i++)
        vec_push(&c->arena, &obj->data, lp->data.items[i]);
    for (unsigned i = 0; i < lp->debug_files.len; i++)
        vec_push(&c->arena, &obj->debug_files, lp->debug_files.items[i]);
    for (unsigned i = 0; i < lp->debug_types.len; i++)
        vec_push(&c->arena, &obj->debug_types, lp->debug_types.items[i]);
    for (unsigned i = 0; i < lp->debug_fields.len; i++)
        vec_push(&c->arena, &obj->debug_fields, lp->debug_fields.items[i]);
    for (unsigned i = 0; i < lp->data_relocs.len; i++) {
        const LirDataReloc *r = &lp->data_relocs.items[i];
        vec_push(&c->arena, &obj->data_relocs, ((NativeReloc){
            .offset = r->offset, .kind = NREL_X86_64, .symbol = r->symbol,
            .addend = r->addend, .is_rodata = r->is_rodata, .is_data = r->is_data}));
    }
    for (unsigned i = 0; i < lp->funcs.len; i++)
        if (!emit_function(&x, lp->funcs.items[i])) return false;
    return true;
}
