/* ARM64 (AArch64) machine-code emitter from LIR (Milestone 2).
 * Uses AAPCS64 calling convention (GPR x0-x7 + FP s0-s7/d0-d7) and standard
 * frame pointers (x29/x30). */
#include "arm64_internal.h"

static uint32_t cur_off(const Arm64Cx *cx) { return cx->obj->text.len; }

static void emit32(Arm64Cx *cx, uint32_t w)
{
    for (int i = 0; i < 4; i++)
        vec_push(&cx->c->arena, &cx->obj->text, (uint8_t)((w >> (i * 8)) & 0xFF));
}

static void patch32(Arm64Cx *cx, uint32_t off, uint32_t w)
{
    for (int i = 0; i < 4; i++)
        cx->obj->text.items[off + i] = (uint8_t)((w >> (i * 8)) & 0xFF);
}

/* ---- ARM64 integer & branch encoders ---- */
static uint32_t enc_movz(bool sf, uint32_t rd, uint16_t imm16, uint32_t shift)
{
    return (sf ? 0xD2800000u : 0x52800000u) | ((shift / 16) << 21) | ((uint32_t)imm16 << 5) | rd;
}

static uint32_t enc_movk(bool sf, uint32_t rd, uint16_t imm16, uint32_t shift)
{
    return (sf ? 0xF2800000u : 0x72800000u) | ((shift / 16) << 21) | ((uint32_t)imm16 << 5) | rd;
}

static uint32_t enc_movn(bool sf, uint32_t rd, uint16_t imm16, uint32_t shift)
{
    return (sf ? 0x92800000u : 0x12800000u) | ((shift / 16u) << 21) | ((uint32_t)imm16 << 5) | rd;
}

static bool enc_orr_imm64(uint32_t rd, uint32_t rn, uint64_t mask, uint32_t *out)
{
    if (mask == 0 || mask == UINT64_MAX) return false;
    /* Contiguous low bits: (1 << k) - 1 (e.g. INT64_MAX = 0x7fffffffffffffff) */
    if ((mask & (mask + 1u)) == 0) {
        uint32_t k = 0;
        uint64_t tmp = mask;
        while (tmp) { k++; tmp >>= 1; }
        if (k >= 1 && k < 64) {
            *out = 0xB2400000u | ((k - 1u) << 10) | (rn << 5) | rd;
            return true;
        }
    }
    /* Single bit: 1 << bit (e.g. INT64_MIN = 0x8000000000000000) */
    if ((mask & (mask - 1u)) == 0) {
        uint32_t bit = 0;
        uint64_t tmp = mask;
        while (tmp > 1) { bit++; tmp >>= 1; }
        if (bit < 64) {
            uint32_t immr = (64u - bit) & 63u;
            *out = 0xB2400000u | (immr << 16) | (rn << 5) | rd;
            return true;
        }
    }
    /* Contiguous high bits: ~((1 << k) - 1) */
    uint64_t inv = ~mask;
    if ((inv & (inv + 1u)) == 0) {
        uint32_t k = 0;
        uint64_t tmp = inv;
        while (tmp) { k++; tmp >>= 1; }
        if (k >= 1 && k < 64) {
            uint32_t immr = (64u - k) & 63u;
            uint32_t imms = (64u - k) - 1u;
            *out = 0xB2400000u | (immr << 16) | (imms << 10) | (rn << 5) | rd;
            return true;
        }
    }
    return false;
}

static void emit_mov_imm64(Arm64Cx *cx, uint32_t rd, uint64_t imm)
{
    uint16_t h[4] = {
        (uint16_t)(imm & 0xFFFFu),
        (uint16_t)((imm >> 16) & 0xFFFFu),
        (uint16_t)((imm >> 32) & 0xFFFFu),
        (uint16_t)((imm >> 48) & 0xFFFFu),
    };
    uint32_t n_zero = 0, n_ones = 0;
    for (uint32_t i = 0; i < 4; i++) {
        if (h[i] == 0) n_zero++;
        else if (h[i] == 0xFFFFu) n_ones++;
    }
    /* 1-instruction MOVZ */
    if (imm == 0) {
        emit32(cx, enc_movz(true, rd, 0, 0));
        return;
    }
    if (n_zero >= 3) {
        for (uint32_t i = 0; i < 4; i++) {
            if (h[i] != 0) {
                emit32(cx, enc_movz(true, rd, h[i], i * 16u));
                return;
            }
        }
    }
    /* 1-instruction MOVN (e.g. -1, small negative constants) */
    if (imm == UINT64_MAX) {
        emit32(cx, enc_movn(true, rd, 0, 0));
        return;
    }
    if (n_ones >= 3) {
        for (uint32_t i = 0; i < 4; i++) {
            if (h[i] != 0xFFFFu) {
                emit32(cx, enc_movn(true, rd, (uint16_t)(~h[i]), i * 16u));
                return;
            }
        }
    }
    /* 1-instruction ORR Xd, XZR, #bitmask (e.g. INT64_MAX, INT64_MIN, masks) */
    uint32_t enc = 0;
    if (enc_orr_imm64(rd, 31, imm, &enc)) {
        emit32(cx, enc);
        return;
    }
    /* Minimal MOVZ/MOVN + MOVK sequence */
    if (n_ones > n_zero) {
        bool first = true;
        for (uint32_t i = 0; i < 4; i++) {
            if (h[i] == 0xFFFFu) continue;
            if (first) {
                emit32(cx, enc_movn(true, rd, (uint16_t)(~h[i]), i * 16u));
                first = false;
            } else {
                emit32(cx, enc_movk(true, rd, h[i], i * 16u));
            }
        }
    } else {
        bool first = true;
        for (uint32_t i = 0; i < 4; i++) {
            if (h[i] == 0) continue;
            if (first) {
                emit32(cx, enc_movz(true, rd, h[i], i * 16u));
                first = false;
            } else {
                emit32(cx, enc_movk(true, rd, h[i], i * 16u));
            }
        }
    }
}

static bool addr_def_is_recent(const Arm64Cx *cx, const LirBlock *bb, uint32_t ii, LirVReg v,
                               LirVReg base_v, LirVReg idx_v)
{
    uint8_t rb = (base_v && cx->vreg_reg) ? cx->vreg_reg[base_v] : 0;
    uint8_t ri = (idx_v && cx->vreg_reg) ? cx->vreg_reg[idx_v] : 0;
    if (!rb && base_v && cx->vreg_is_remat_add && cx->vreg_is_remat_add[base_v])
        rb = cx->vreg_remat_add_reg[base_v];
    if (!ri && idx_v && cx->vreg_is_remat_add && cx->vreg_is_remat_add[idx_v])
        ri = cx->vreg_remat_add_reg[idx_v];
    for (uint32_t back = 1; back <= 24 && back <= ii; back++) {
        const LirInst *prev = &bb->insts.items[ii - back];
        if (prev->dst == v) return true;
        if (prev->op == LI_CALL || prev->op == LI_CALL_INDIRECT ||
            prev->op == LI_MEMCPY || prev->op == LI_MEMZERO)
            return false;
        if (prev->op == LI_STORE && prev->a && cx->vreg_slot_alias &&
            cx->vreg_slot_alias[prev->a] != UINT32_MAX) {
            uint8_t sr = cx->slot_reg[cx->vreg_slot_alias[prev->a]];
            if (sr && (sr == rb || sr == ri)) return false;
        }
        if (prev->dst && cx->vreg_reg) {
            uint8_t pr = cx->vreg_reg[prev->dst];
            if (pr && (pr == rb || pr == ri)) return false;
        }
    }
    return false;
}

static uint32_t enc_add_imm(bool sf, uint32_t rd, uint32_t rn, uint32_t imm12)
{
    return (sf ? 0x91000000u : 0x11000000u) | ((imm12 & 0xFFFu) << 10) | (rn << 5) | rd;
}

static uint32_t enc_sub_imm(bool sf, uint32_t rd, uint32_t rn, uint32_t imm12)
{
    return (sf ? 0xD1000000u : 0x51000000u) | ((imm12 & 0xFFFu) << 10) | (rn << 5) | rd;
}

static uint32_t enc_adds_imm(bool sf, uint32_t rd, uint32_t rn, uint32_t imm12)
{
    return (sf ? 0xB1000000u : 0x31000000u) | ((imm12 & 0xFFFu) << 10) | (rn << 5) | rd;
}

static uint32_t enc_subs_imm(bool sf, uint32_t rd, uint32_t rn, uint32_t imm12)
{
    return (sf ? 0xF1000000u : 0x71000000u) | ((imm12 & 0xFFFu) << 10) | (rn << 5) | rd;
}

static uint32_t enc_add_reg(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0x8B000000u : 0x0B000000u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_add_lsl(bool sf, uint32_t rd, uint32_t rn, uint32_t rm, uint32_t sh)
{
    return (sf ? 0x8B000000u : 0x0B000000u) | (rm << 16) | ((sh & 63u) << 10) | (rn << 5) | rd;
}

static uint32_t enc_adds_reg(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0xAB000000u : 0x2B000000u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_sub_reg(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0xCB000000u : 0x4B000000u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_subs_reg(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0xEB000000u : 0x6B000000u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_mul(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0x9B007C00u : 0x1B007C00u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_smulh(uint32_t rd, uint32_t rn, uint32_t rm)
{
    return 0x9B407C00u | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_umulh(uint32_t rd, uint32_t rn, uint32_t rm)
{
    return 0x9BC07C00u | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_sdiv(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0x9AC00C00u : 0x1AC00C00u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_udiv(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0x9AC00800u : 0x1AC00800u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_madd(bool sf, uint32_t rd, uint32_t rn, uint32_t rm, uint32_t ra)
{
    return (sf ? 0x9B000000u : 0x1B000000u) | (rm << 16) | (ra << 10) | (rn << 5) | rd;
}

static uint32_t enc_msub(bool sf, uint32_t rd, uint32_t rn, uint32_t rm, uint32_t ra)
{
    return (sf ? 0x9B008000u : 0x1B008000u) | (rm << 16) | (ra << 10) | (rn << 5) | rd;
}

static uint32_t enc_csel(bool sf, uint32_t rd, uint32_t rn, uint32_t rm, uint32_t cond)
{
    return (sf ? 0x9A800000u : 0x1A800000u) | (rm << 16) | ((cond & 0xFu) << 12) | (rn << 5) | rd;
}

static uint32_t enc_and(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0x8A000000u : 0x0A000000u) | (rm << 16) | (rn << 5) | rd;
}

static bool enc_and_imm(bool sf, uint32_t rd, uint32_t rn, uint64_t mask, uint32_t *out)
{
    uint32_t w = sf ? 64u : 32u;
    if (!sf) mask &= 0xFFFFFFFFu;
    if (mask == 0 || (sf ? mask == UINT64_MAX : mask == 0xFFFFFFFFu)) return false;
    uint32_t base = sf ? 0x92400000u : 0x12000000u;
    /* Contiguous low bits: (1 << k) - 1 */
    if ((mask & (mask + 1u)) == 0) {
        uint32_t k = 0;
        uint64_t tmp = mask;
        while (tmp) { k++; tmp >>= 1; }
        if (k >= 1 && k < w) {
            *out = base | ((k - 1u) << 10) | (rn << 5) | rd;
            return true;
        }
    }
    /* Single bit: 1 << bit */
    if ((mask & (mask - 1u)) == 0) {
        uint32_t bit = 0;
        uint64_t tmp = mask;
        while (tmp > 1) { bit++; tmp >>= 1; }
        if (bit < w) {
            uint32_t immr = (w - bit) & (w - 1u);
            *out = base | (immr << 16) | (rn << 5) | rd;
            return true;
        }
    }
    return false;
}

/* LDR Xt, [Xn, Xm] with a byte offset, unlike an element-scaled index. */
static uint32_t enc_ldr64_byte_index(uint32_t rt, uint32_t rn, uint32_t rm)
{
    return 0xF8606800u | (rm << 16) | (rn << 5) | rt;
}

static void emit_mem_load_idx(Arm64Cx *cx, uint8_t ty, uint32_t rt, uint32_t rn, uint32_t rm, bool scaled)
{
    uint32_t sbit = scaled ? 0x1000u : 0u;
    switch (ty) {
    case LT_I8:  emit32(cx, 0x38606800u | (rm << 16) | (rn << 5) | rt); break;
    case LT_I16: emit32(cx, (0x78606800u | sbit) | (rm << 16) | (rn << 5) | rt); break;
    case LT_I32:
    case LT_F32: emit32(cx, (0xB8606800u | sbit) | (rm << 16) | (rn << 5) | rt); break;
    default:     emit32(cx, (0xF8606800u | sbit) | (rm << 16) | (rn << 5) | rt); break;
    }
}

static void emit_mem_store_idx(Arm64Cx *cx, uint8_t ty, uint32_t rt, uint32_t rn, uint32_t rm, bool scaled)
{
    uint32_t sbit = scaled ? 0x1000u : 0u;
    switch (ty) {
    case LT_I8:  emit32(cx, 0x38206800u | (rm << 16) | (rn << 5) | rt); break;
    case LT_I16: emit32(cx, (0x78206800u | sbit) | (rm << 16) | (rn << 5) | rt); break;
    case LT_I32:
    case LT_F32: emit32(cx, (0xB8206800u | sbit) | (rm << 16) | (rn << 5) | rt); break;
    default:     emit32(cx, (0xF8206800u | sbit) | (rm << 16) | (rn << 5) | rt); break;
    }
}

static uint32_t lir_type_shift(uint8_t ty)
{
    switch (ty) {
    case LT_I8:  return 0;
    case LT_I16: return 1;
    case LT_I32:
    case LT_F32: return 2;
    default:     return 3;
    }
}

static uint32_t enc_orr(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0xAA000000u : 0x2A000000u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_eor(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0xCA000000u : 0x4A000000u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_orn(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0xAA200000u : 0x2A200000u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_bic(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0x8A200000u : 0x0A200000u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_eon(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0xCA200000u : 0x4A200000u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_lslv(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0x9AC02000u : 0x1AC02000u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_lsrv(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0x9AC02400u : 0x1AC02400u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_asrv(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0x9AC02800u : 0x1AC02800u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_rorv(bool sf, uint32_t rd, uint32_t rn, uint32_t rm)
{
    return (sf ? 0x9AC02C00u : 0x1AC02C00u) | (rm << 16) | (rn << 5) | rd;
}

static uint32_t enc_lsl_imm(bool sf, uint32_t rd, uint32_t rn, uint32_t sh)
{
    if (sf) return 0xD3400000u | (((64u - sh) & 63u) << 16) | (((63u - sh) & 63u) << 10) | (rn << 5) | rd;
    return 0x53000000u | (((32u - sh) & 31u) << 16) | (((31u - sh) & 31u) << 10) | (rn << 5) | rd;
}

static uint32_t enc_lsr_imm(bool sf, uint32_t rd, uint32_t rn, uint32_t sh)
{
    if (sf) return 0xD340FC00u | ((sh & 63u) << 16) | (rn << 5) | rd;
    return 0x53007C00u | ((sh & 31u) << 16) | (rn << 5) | rd;
}

static uint32_t enc_asr_imm(bool sf, uint32_t rd, uint32_t rn, uint32_t sh)
{
    if (sf) return 0x9340FC00u | ((sh & 63u) << 16) | (rn << 5) | rd;
    return 0x13007C00u | ((sh & 31u) << 16) | (rn << 5) | rd;
}

static bool is_pow2_shift(uint64_t v, uint32_t *out_sh)
{
    if (v == 0 || (v & (v - 1)) != 0 || v >= (1ULL << 63)) return false;
    uint32_t sh = 0;
    while ((v >> sh) > 1) sh++;
    *out_sh = sh;
    return true;
}

static uint32_t enc_cset(uint32_t rd, uint32_t cond)
{
    return 0x1A9F07E0u | ((cond ^ 1u) << 12) | rd;
}

static uint32_t enc_b_cond(uint32_t cond, int32_t imm19_words)
{
    return 0x54000000u | (((uint32_t)imm19_words & 0x7FFFFu) << 5) | (cond & 0xFu);
}

static uint32_t enc_cbz(bool sf, uint32_t rt, int32_t imm19_words)
{
    return (sf ? 0xB4000000u : 0x34000000u) | (((uint32_t)imm19_words & 0x7FFFFu) << 5) | rt;
}

static uint32_t enc_cbnz(bool sf, uint32_t rt, int32_t imm19_words)
{
    return (sf ? 0xB5000000u : 0x35000000u) | (((uint32_t)imm19_words & 0x7FFFFu) << 5) | rt;
}

static uint32_t enc_b(int32_t imm26_words)
{
    return 0x14000000u | ((uint32_t)imm26_words & 0x03FFFFFFu);
}

static uint32_t enc_brk(uint16_t imm16)
{
    return 0xD4200000u | ((uint32_t)imm16 << 5);
}

static uint32_t enc_ccmp_reg(bool sf, uint32_t rn, uint32_t rm, uint32_t nzcv, uint32_t cond)
{
    return (sf ? 0xFA400000u : 0x7A400000u) | (rm << 16) | (cond << 12) | (rn << 5) | (nzcv & 0xFu);
}

static uint32_t arm64_nzcv_false(uint32_t cond)
{
    switch (cond) {
    case 0x0: return 0x0; /* EQ (Z==1) -> false when Z=0 */
    case 0x1: return 0x4; /* NE (Z==0) -> false when Z=1 */
    case 0x2: return 0x0; /* CS/HS (C==1) -> false when C=0 */
    case 0x3: return 0x2; /* CC/LO (C==0) -> false when C=1 */
    case 0x8: return 0x4; /* HI (C==1 && Z==0) -> false when Z=1 */
    case 0x9: return 0x2; /* LS (C==0 || Z==1) -> false when C=1, Z=0 */
    case 0xA: return 0x8; /* GE (N==V) -> false when N=1, V=0 */
    case 0xB: return 0x0; /* LT (N!=V) -> false when N=0, V=0 */
    case 0xC: return 0x4; /* GT (Z==0 && N==V) -> false when Z=1 */
    case 0xD: return 0x0; /* LE (Z==1 || N!=V) -> false when Z=0, N=0, V=0 */
    default:  return 0x0;
    }
}

/* ---- ARM64 FP encoders ---- */
static uint32_t enc_fmov_to_fp(bool f64, uint32_t fd, uint32_t rn)
{
    return (f64 ? 0x9E670000u : 0x1E270000u) | (rn << 5) | fd;
}

static uint32_t enc_fmov_from_fp(bool f64, uint32_t rd, uint32_t fn)
{
    return (f64 ? 0x9E660000u : 0x1E260000u) | (fn << 5) | rd;
}

static inline int32_t fp_to_sp_off(const Arm64Cx *cx, int32_t fp_off)
{
    return (int32_t)cx->frame_size + (int32_t)cx->sp_adjust + fp_off;
}

static void emit_fp_addr(Arm64Cx *cx, uint32_t rd, int32_t off)
{
    int32_t sp_off = fp_to_sp_off(cx, off);
    if (off == 0) {
        emit32(cx, enc_add_imm(true, rd, 29, 0));
    } else if (off < 0 && -off < 4096) {
        emit32(cx, enc_sub_imm(true, rd, 29, (uint32_t)(-off)));
    } else if (off > 0 && off < 4096) {
        emit32(cx, enc_add_imm(true, rd, 29, (uint32_t)off));
    } else if (sp_off >= 0 && sp_off < 4096) {
        emit32(cx, enc_add_imm(true, rd, 31, (uint32_t)sp_off)); /* ADD Xd, SP, #sp_off (1 insn!) */
    } else if (off < 0 && (uint32_t)(-off) <= 0xFFFFFFu) {
        uint32_t mag = (uint32_t)(-off);
        uint32_t hi = (mag >> 12) & 0xFFFu;
        uint32_t lo = mag & 0xFFFu;
        emit32(cx, 0xD1400000u | (hi << 10) | (29u << 5) | rd); /* SUB Xd, X29, #hi, LSL #12 */
        if (lo) emit32(cx, enc_sub_imm(true, rd, rd, lo));
    } else if (off > 0 && (uint32_t)off <= 0xFFFFFFu) {
        uint32_t mag = (uint32_t)off;
        uint32_t hi = (mag >> 12) & 0xFFFu;
        uint32_t lo = mag & 0xFFFu;
        emit32(cx, 0x91400000u | (hi << 10) | (29u << 5) | rd); /* ADD Xd, X29, #hi, LSL #12 */
        if (lo) emit32(cx, enc_add_imm(true, rd, rd, lo));
    } else {
        emit_mov_imm64(cx, 16, (uint64_t)(int64_t)off);
        emit32(cx, enc_add_reg(true, rd, 29, 16));
    }
}

static void emit_fp_load64(Arm64Cx *cx, uint32_t rt, int32_t off)
{
    int32_t sp_off = fp_to_sp_off(cx, off);
    if (off >= -256 && off <= 255) {
        emit32(cx, 0xF8400000u | (((uint32_t)off & 0x1FFu) << 12) | (29u << 5) | rt);
    } else if (sp_off >= 0 && (sp_off & 7) == 0 && (uint32_t)sp_off <= 32760u) {
        emit32(cx, 0xF9400000u | (((uint32_t)sp_off / 8u) << 10) | (31u << 5) | rt); /* LDR Xt, [SP, #sp_off] */
    } else {
        emit_fp_addr(cx, 17, off);
        emit32(cx, 0xF9400000u | (17u << 5) | rt);
    }
}

static void emit_fp_store64(Arm64Cx *cx, uint32_t rt, int32_t off)
{
    int32_t sp_off = fp_to_sp_off(cx, off);
    if (off >= -256 && off <= 255) {
        emit32(cx, 0xF8000000u | (((uint32_t)off & 0x1FFu) << 12) | (29u << 5) | rt);
    } else if (sp_off >= 0 && (sp_off & 7) == 0 && (uint32_t)sp_off <= 32760u) {
        emit32(cx, 0xF9000000u | (((uint32_t)sp_off / 8u) << 10) | (31u << 5) | rt); /* STR Xt, [SP, #sp_off] */
    } else {
        emit_fp_addr(cx, 17, off);
        emit32(cx, 0xF9000000u | (17u << 5) | rt);
    }
}

static void emit_load_vreg(Arm64Cx *cx, uint32_t rt, LirVReg v)
{
    if (cx->vreg_freg && cx->vreg_freg[v]) {
        emit32(cx, enc_fmov_from_fp(true, rt, cx->vreg_freg[v] - 1u));
        return;
    }
    if (cx->vreg_reg[v]) {
        if (rt != cx->vreg_reg[v])
            emit32(cx, enc_orr(true, rt, 31, cx->vreg_reg[v]));
        return;
    }
    if (cx->vreg_is_remat_fp[v]) {
        emit_fp_addr(cx, rt, cx->vreg_remat_fp_off[v]);
        return;
    }
    if (cx->vreg_is_remat_const[v]) {
        emit_mov_imm64(cx, rt, cx->vreg_remat_const_val[v]);
        return;
    }
    if (cx->vreg_is_remat_add[v]) {
        emit32(cx, enc_add_imm(true, rt, cx->vreg_remat_add_reg[v], cx->vreg_remat_add_imm[v]));
        return;
    }
    emit_fp_load64(cx, rt, cx->vreg_off[v]);
}

static void emit_store_vreg(Arm64Cx *cx, uint32_t rt, LirVReg v)
{
    if (cx->vreg_freg && cx->vreg_freg[v]) {
        emit32(cx, enc_fmov_to_fp(true, cx->vreg_freg[v] - 1u, rt));
        return;
    }
    if (cx->vreg_reg[v]) {
        if (rt != cx->vreg_reg[v])
            emit32(cx, enc_orr(true, cx->vreg_reg[v], 31, rt));
        return;
    }
    emit_fp_store64(cx, rt, cx->vreg_off[v]);
}

static uint32_t enc_fmov_reg(bool f64, uint32_t rd, uint32_t rn)
{
    return (f64 ? 0x1E604000u : 0x1E204000u) | (rn << 5) | rd;
}

static void emit_fp_mem_load_off(Arm64Cx *cx, bool f64, uint32_t fd, uint32_t raddr, uint32_t uimm)
{
    uint32_t sc = f64 ? 8u : 4u;
    uint32_t imm12 = (uimm / sc) << 10;
    emit32(cx, (f64 ? 0xFD400000u : 0xBD400000u) | imm12 | (raddr << 5) | fd);
}

static void emit_fp_mem_store_off(Arm64Cx *cx, bool f64, uint32_t fd, uint32_t raddr, uint32_t uimm)
{
    uint32_t sc = f64 ? 8u : 4u;
    uint32_t imm12 = (uimm / sc) << 10;
    emit32(cx, (f64 ? 0xFD000000u : 0xBD000000u) | imm12 | (raddr << 5) | fd);
}

static void emit_fp_mem_ldur(Arm64Cx *cx, bool f64, uint32_t fd, uint32_t rn, int32_t simm9)
{
    uint32_t imm = ((uint32_t)simm9 & 0x1FFu) << 12;
    emit32(cx, (f64 ? 0xFC400000u : 0xBC400000u) | imm | (rn << 5) | fd);
}

static void emit_fp_mem_stur(Arm64Cx *cx, bool f64, uint32_t fd, uint32_t rn, int32_t simm9)
{
    uint32_t imm = ((uint32_t)simm9 & 0x1FFu) << 12;
    emit32(cx, (f64 ? 0xFC000000u : 0xBC000000u) | imm | (rn << 5) | fd);
}

static void emit_fp_mem_load_idx(Arm64Cx *cx, bool f64, uint32_t fd, uint32_t rbase, uint32_t ridx)
{
    emit32(cx, (f64 ? 0xFC607800u : 0xBC607800u) | (ridx << 16) | (rbase << 5) | fd);
}

static void emit_fp_mem_store_idx(Arm64Cx *cx, bool f64, uint32_t fd, uint32_t rbase, uint32_t ridx)
{
    emit32(cx, (f64 ? 0xFC207800u : 0xBC207800u) | (ridx << 16) | (rbase << 5) | fd);
}

static uint32_t fp_in(Arm64Cx *cx, uint32_t scratch_f, LirVReg v, bool f64)
{
    if (cx->vreg_freg && cx->vreg_freg[v])
        return cx->vreg_freg[v] - 1u;
    if (cx->vreg_reg[v]) {
        emit32(cx, enc_fmov_to_fp(f64, scratch_f, cx->vreg_reg[v]));
        return scratch_f;
    }
    int32_t off = cx->vreg_off[v];
    int32_t sp_off = fp_to_sp_off(cx, off);
    uint32_t sc = f64 ? 8u : 4u;
    if (off >= -256 && off <= 255) {
        emit_fp_mem_ldur(cx, f64, scratch_f, 29, off);
    } else if (sp_off >= 0 && ((uint32_t)sp_off & (sc - 1u)) == 0 && (uint32_t)sp_off <= 4095u * sc) {
        emit_fp_mem_load_off(cx, f64, scratch_f, 31, (uint32_t)sp_off);
    } else {
        emit_fp_addr(cx, 17, off);
        emit_fp_mem_load_off(cx, f64, scratch_f, 17, 0);
    }
    return scratch_f;
}

static uint32_t fp_dst(Arm64Cx *cx, uint32_t scratch_f, LirVReg v)
{
    return (cx->vreg_freg && cx->vreg_freg[v]) ? (cx->vreg_freg[v] - 1u) : scratch_f;
}

static void fp_commit(Arm64Cx *cx, uint32_t fd, LirVReg v, bool f64)
{
    if (cx->vreg_freg && cx->vreg_freg[v]) {
        uint32_t dst_f = cx->vreg_freg[v] - 1u;
        if (fd != dst_f)
            emit32(cx, enc_fmov_reg(f64, dst_f, fd));
        return;
    }
    if (cx->vreg_reg[v]) {
        emit32(cx, enc_fmov_from_fp(f64, cx->vreg_reg[v], fd));
        return;
    }
    int32_t off = cx->vreg_off[v];
    int32_t sp_off = fp_to_sp_off(cx, off);
    uint32_t sc = f64 ? 8u : 4u;
    if (off >= -256 && off <= 255) {
        emit_fp_mem_stur(cx, f64, fd, 29, off);
    } else if (sp_off >= 0 && ((uint32_t)sp_off & (sc - 1u)) == 0 && (uint32_t)sp_off <= 4095u * sc) {
        emit_fp_mem_store_off(cx, f64, fd, 31, (uint32_t)sp_off);
    } else {
        emit_fp_addr(cx, 17, off);
        emit_fp_mem_store_off(cx, f64, fd, 17, 0);
    }
}

static void emit_q_load_off(Arm64Cx *cx, uint32_t qd, uint32_t rbase, uint32_t off)
{
    emit32(cx, 0x3DC00000u | (((off / 16u) & 0xFFFu) << 10) | (rbase << 5) | qd);
}

static void emit_q_store_off(Arm64Cx *cx, uint32_t qd, uint32_t rbase, uint32_t off)
{
    emit32(cx, 0x3D800000u | (((off / 16u) & 0xFFFu) << 10) | (rbase << 5) | qd);
}

static void emit_q_load_idx(Arm64Cx *cx, uint32_t qd, uint32_t rbase, uint32_t ridx)
{
    emit32(cx, 0x3CE06800u | (ridx << 16) | (rbase << 5) | qd); /* LDR Qd, [Xbase, Xidx] */
}

static void emit_q_store_idx(Arm64Cx *cx, uint32_t qd, uint32_t rbase, uint32_t ridx)
{
    emit32(cx, 0x3CA06800u | (ridx << 16) | (rbase << 5) | qd); /* STR Qd, [Xbase, Xidx] */
}

static void emit_q_ldur(Arm64Cx *cx, uint32_t qd, uint32_t rbase, int32_t off)
{
    emit32(cx, 0x3CC00000u | (((uint32_t)off & 0x1FFu) << 12) | (rbase << 5) | qd);
}

static void emit_q_stur(Arm64Cx *cx, uint32_t qd, uint32_t rbase, int32_t off)
{
    emit32(cx, 0x3C800000u | (((uint32_t)off & 0x1FFu) << 12) | (rbase << 5) | qd);
}

static void emit_q_mov(Arm64Cx *cx, uint32_t qd, uint32_t qs)
{
    emit32(cx, 0x4EA01C00u | (qs << 16) | (qs << 5) | qd); /* ORR Vd.16B, Vs.16B, Vs.16B */
}

static uint32_t v128_in(Arm64Cx *cx, uint32_t scratch_q, LirVReg v)
{
    if (cx->vreg_freg && cx->vreg_freg[v])
        return cx->vreg_freg[v] - 1u;
    int32_t off = cx->vreg_off[v];
    int32_t sp_off = fp_to_sp_off(cx, off);
    if (off >= -256 && off <= 255) {
        emit_q_ldur(cx, scratch_q, 29, off);
    } else if (sp_off >= 0 && (sp_off & 15) == 0 && (uint32_t)sp_off <= 65520u) {
        emit_q_load_off(cx, scratch_q, 31, (uint32_t)sp_off);
    } else {
        emit_fp_addr(cx, 17, off);
        emit_q_load_off(cx, scratch_q, 17, 0);
    }
    return scratch_q;
}

static uint32_t v128_dst(Arm64Cx *cx, uint32_t scratch_q, LirVReg v)
{
    return (cx->vreg_freg && cx->vreg_freg[v]) ? (cx->vreg_freg[v] - 1u) : scratch_q;
}

static void v128_commit(Arm64Cx *cx, uint32_t qd, LirVReg v)
{
    if (cx->vreg_freg && cx->vreg_freg[v]) {
        uint32_t dst_q = cx->vreg_freg[v] - 1u;
        if (qd != dst_q)
            emit_q_mov(cx, dst_q, qd);
        return;
    }
    int32_t off = cx->vreg_off[v];
    int32_t sp_off = fp_to_sp_off(cx, off);
    if (off >= -256 && off <= 255) {
        emit_q_stur(cx, qd, 29, off);
    } else if (sp_off >= 0 && (sp_off & 15) == 0 && (uint32_t)sp_off <= 65520u) {
        emit_q_store_off(cx, qd, 31, (uint32_t)sp_off);
    } else {
        emit_fp_addr(cx, 17, off);
        emit_q_store_off(cx, qd, 17, 0);
    }
}

static uint32_t vreg_in(Arm64Cx *cx, uint32_t scratch, LirVReg v)
{
    if (cx->vreg_reg[v])
        return cx->vreg_reg[v];
    emit_load_vreg(cx, scratch, v);
    return scratch;
}

static uint32_t vreg_dst(Arm64Cx *cx, uint32_t scratch, LirVReg v)
{
    return cx->vreg_reg[v] ? cx->vreg_reg[v] : scratch;
}

static void vreg_commit(Arm64Cx *cx, uint32_t reg, LirVReg v)
{
    if (cx->vreg_reg[v]) {
        if (reg != cx->vreg_reg[v])
            emit32(cx, enc_orr(true, cx->vreg_reg[v], 31, reg));
    } else {
        emit_store_vreg(cx, reg, v);
    }
}

static void emit_mem_load_off(Arm64Cx *cx, uint8_t ty, uint32_t rt, uint32_t raddr, uint32_t uimm)
{
    uint32_t sc = (ty == LT_I8) ? 1u : (ty == LT_I16) ? 2u : (ty == LT_I32 || ty == LT_F32) ? 4u : 8u;
    uint32_t imm12 = (uimm / sc) << 10;
    switch (ty) {
    case LT_I8:  emit32(cx, 0x39400000u | imm12 | (raddr << 5) | rt); break;
    case LT_I16: emit32(cx, 0x79400000u | imm12 | (raddr << 5) | rt); break;
    case LT_I32:
    case LT_F32: emit32(cx, 0xB9400000u | imm12 | (raddr << 5) | rt); break;
    default:     emit32(cx, 0xF9400000u | imm12 | (raddr << 5) | rt); break;
    }
}

static void emit_mem_load(Arm64Cx *cx, uint8_t ty, uint32_t rt, uint32_t raddr)
{
    emit_mem_load_off(cx, ty, rt, raddr, 0);
}

static void emit_mem_store_off(Arm64Cx *cx, uint8_t ty, uint32_t rt, uint32_t raddr, uint32_t uimm)
{
    uint32_t sc = (ty == LT_I8) ? 1u : (ty == LT_I16) ? 2u : (ty == LT_I32 || ty == LT_F32) ? 4u : 8u;
    uint32_t imm12 = (uimm / sc) << 10;
    switch (ty) {
    case LT_I8:  emit32(cx, 0x39000000u | imm12 | (raddr << 5) | rt); break;
    case LT_I16: emit32(cx, 0x79000000u | imm12 | (raddr << 5) | rt); break;
    case LT_I32:
    case LT_F32: emit32(cx, 0xB9000000u | imm12 | (raddr << 5) | rt); break;
    default:     emit32(cx, 0xF9000000u | imm12 | (raddr << 5) | rt); break;
    }
}

static void emit_mem_store(Arm64Cx *cx, uint8_t ty, uint32_t rt, uint32_t raddr)
{
    emit_mem_store_off(cx, ty, rt, raddr, 0);
}

static void emit_mem_ldur(Arm64Cx *cx, uint8_t ty, uint32_t rt, uint32_t rn, int32_t simm9)
{
    uint32_t imm = ((uint32_t)simm9 & 0x1FFu) << 12;
    switch (ty) {
    case LT_I8:  emit32(cx, 0x38400000u | imm | (rn << 5) | rt); break;
    case LT_I16: emit32(cx, 0x78400000u | imm | (rn << 5) | rt); break;
    case LT_I32:
    case LT_F32: emit32(cx, 0xB8400000u | imm | (rn << 5) | rt); break;
    default:     emit32(cx, 0xF8400000u | imm | (rn << 5) | rt); break;
    }
}

static void emit_mem_stur(Arm64Cx *cx, uint8_t ty, uint32_t rt, uint32_t rn, int32_t simm9)
{
    uint32_t imm = ((uint32_t)simm9 & 0x1FFu) << 12;
    switch (ty) {
    case LT_I8:  emit32(cx, 0x38000000u | imm | (rn << 5) | rt); break;
    case LT_I16: emit32(cx, 0x78000000u | imm | (rn << 5) | rt); break;
    case LT_I32:
    case LT_F32: emit32(cx, 0xB8000000u | imm | (rn << 5) | rt); break;
    default:     emit32(cx, 0xF8000000u | imm | (rn << 5) | rt); break;
    }
}

static void emit_ext(Arm64Cx *cx, uint32_t rd, uint32_t rn, uint8_t from_ty, bool is_signed)
{
    switch (from_ty) {
    case LT_I8:
        emit32(cx, (is_signed ? 0x93401C00u : 0x53001C00u) | (rn << 5) | rd);
        break;
    case LT_I16:
        emit32(cx, (is_signed ? 0x93403C00u : 0x53003C00u) | (rn << 5) | rd);
        break;
    case LT_I32:
        if (is_signed)
            emit32(cx, 0x93407C00u | (rn << 5) | rd);
        else
            emit32(cx, enc_orr(false, rd, 31, rn));
        break;
    default:
        if (rd != rn)
            emit32(cx, enc_orr(true, rd, 31, rn));
        break;
    }
}

static uint32_t lir_cond_to_arm64(uint8_t c)
{
    switch (c) {
    case LC_EQ:  return 0x0;
    case LC_NE:  return 0x1;
    case LC_SLT: return 0xB;
    case LC_SLE: return 0xD;
    case LC_SGT: return 0xC;
    case LC_SGE: return 0xA;
    case LC_ULT: return 0x3;
    case LC_ULE: return 0x9;
    case LC_UGT: return 0x8;
    case LC_UGE: return 0x2;
    default:     return 0x0;
    }
}

static uint32_t lir_fcond_to_arm64(uint8_t c)
{
    switch (c) {
    case LC_EQ:  return 0x0; /* EQ */
    case LC_NE:  return 0x1; /* NE */
    case LC_SLT: return 0x4; /* MI (less than, false on NaN) */
    case LC_SLE: return 0x9; /* LS (less or equal, false on NaN) */
    case LC_SGT: return 0xC; /* GT (greater than, false on NaN) */
    case LC_SGE: return 0xA; /* GE (greater or equal, false on NaN) */
    default:     return 0x0;
    }
}

static bool is_defined_func(const Arm64Cx *cx, const char *sym)
{
    if (!sym || !cx->lp)
        return false;
    for (uint32_t i = 0; i < cx->lp->funcs.len; i++) {
        if (cx->lp->funcs.items[i]->name && strcmp(cx->lp->funcs.items[i]->name, sym) == 0)
            return true;
    }
    return false;
}

static void emit_sp_alloc(Arm64Cx *cx, uint32_t frame)
{
    if (frame == 0)
        return;
    if (frame < 4096) {
        emit32(cx, enc_sub_imm(true, 31, 31, frame));
        return;
    }
    if (cx->tgt && cx->tgt->probe_stack_pages) {
        uint32_t pages = frame / 4096u;
        uint32_t tail = frame % 4096u;
        if (pages <= 4u) {
            for (uint32_t p = 0; p < pages; p++) {
                emit32(cx, 0xD14007FFu); /* SUB sp, sp, #4096 */
                emit32(cx, 0xF90003FFu); /* STR xzr, [sp] */
            }
        } else {
            emit_mov_imm64(cx, 16, pages);
            emit32(cx, 0xD14007FFu);     /* .loop: SUB sp, sp, #4096 */
            emit32(cx, 0xF90003FFu);     /* STR xzr, [sp] */
            emit32(cx, 0xF1000610u);     /* SUBS x16, x16, #1 */
            emit32(cx, enc_b_cond(0x1, -3)); /* B.NE .loop */
        }
        if (tail > 0)
            emit32(cx, enc_sub_imm(true, 31, 31, tail));
        return;
    }
    emit_mov_imm64(cx, 16, frame);
    emit32(cx, 0xCB3063FFu);
}

static void emit_rodata_cstr(Arm64Cx *cx, uint32_t reg, const char *s)
{
    uint32_t len = (uint32_t)strlen(s) + 1;
    uint32_t off = cx->obj->rodata.len;
    for (uint32_t i = 0; i < len; i++)
        vec_push(&cx->c->arena, &cx->obj->rodata, (uint8_t)s[i]);
    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
        .offset = cur_off(cx), .kind = NREL_ARM64_PAGE21,
        .symbol = NULL, .addend = 0, .is_rodata = true, .is_data = false,
    }));
    emit32(cx, 0x90000000u | reg); /* ADRP Xreg, rodata@PAGE */
    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
        .offset = cur_off(cx), .kind = NREL_ARM64_PAGEOFF12,
        .symbol = NULL, .addend = 0, .is_rodata = true, .is_data = false,
    }));
    emit32(cx, 0x91000000u | (reg << 5) | reg); /* ADD Xreg, Xreg, rodata@PAGEOFF */
    if (off > 0) {
        if (off < 4096) {
            emit32(cx, enc_add_imm(true, reg, reg, off));
        } else {
            emit_mov_imm64(cx, 10, off);
            emit32(cx, enc_add_reg(true, reg, reg, 10));
        }
    }
}

typedef struct TrapFix {
    uint32_t inst_off;
    uint8_t kind;        /* 0: b.cond, 1: cbz32, 2: cbnz64, 3: cbz64 */
    uint8_t cond_or_reg;
    uint32_t file_id;
    uint32_t line;
    const char *panic_kind;
} TrapFix;
typedef Vec(TrapFix) TrapFixVec;
typedef Vec(BranchFix) BranchFixVec;

/* Emits AAPCS64 direct/indirect call (caller-saved slot_regs, register/stack args,
 * optional tail-call elision, and return value unpacking). */
/* Each save occupies 16 bytes. Only adjacent architectural registers can
 * share a Windows save-pair unwind code. */
static void win_frame_saves(NativeWinFrame *frame, const uint32_t *regs, uint32_t count, bool fp)
{
    for (uint32_t k = 0; k < count;) {
        uint32_t reg = regs[k++];
        bool pair = k < count && regs[k] == reg + 1;
        frame->saves[frame->count++] = (NativeWinSave){(uint8_t)reg, fp, pair};
        if (pair) ++k;
    }
}

static void emit_win_save(Arm64Cx *cx, NativeWinSave s, bool restore)
{
    if (s.pair) {
        uint32_t op = s.fp ? 0x6D800000u : 0xA9800000u; /* STP pre-index */
        if (restore) op = s.fp ? 0x6CC00000u : 0xA8C00000u; /* LDP post-index */
        uint32_t imm = restore ? 2u : 126u; /* +/-16, scaled by 8 */
        emit32(cx, op | (imm << 15) | ((s.reg + 1u) << 10) | (31u << 5) | s.reg);
    } else {
        uint32_t op = s.fp ? 0xFC000C00u : 0xF8000C00u; /* STR pre-index */
        if (restore) op = s.fp ? 0xFC400400u : 0xF8400400u; /* LDR post-index */
        uint32_t imm = restore ? 16u : 496u;
        emit32(cx, op | (imm << 12) | (31u << 5) | s.reg);
    }
}

static void emit_win_epilogue(Arm64Cx *cx)
{
    NativeWinFrame *w = cx->win_frame;
    vec_push(&cx->c->arena, &w->epilogues, cur_off(cx) - w->start);
    emit32(cx, 0x910003BFu); /* MOV sp, x29 */
    emit32(cx, 0xA8C17BFDu); /* LDP x29, x30, [sp], #16 */
    for (uint32_t k = w->count; k; --k)
        emit_win_save(cx, w->saves[k-1], true);
}

static uint32_t arm64_hfa_stack(Arm64Hfa h, bool packed, uint32_t *offset)
{
    uint32_t align = packed ? h.align : h.align > 8 ? h.align : 8;
    uint32_t start = (*offset + align - 1) & ~(align - 1);
    uint32_t size = h.count * h.width;
    *offset = start + (packed ? size : (size + 7u) & ~7u);
    return start;
}

static void emit_hfa_regs(Arm64Cx *cx, Arm64Hfa h, uint32_t first, uint32_t addr, bool load)
{
    for (unsigned j = 0; j < h.count; ++j) {
        if (load) emit_fp_mem_load_off(cx, h.width == 8, first + j, addr, j * h.width);
        else emit_fp_mem_store_off(cx, h.width == 8, first + j, addr, j * h.width);
    }
}

static bool only_compared_to_zero(const LirBlock *bb, uint32_t ii, LirVReg result,
                                  const uint32_t *uses, const bool *is_const,
                                  const uint64_t *imm)
{
    if (!result || uses[result] != 1)
        return false;
    while (++ii < bb->insts.len) {
        const LirInst *next = &bb->insts.items[ii];
        if (next->op == LI_CONST)
            continue;
        if (next->op != LI_ICMP || (next->cond != LC_EQ && next->cond != LC_NE))
            return false;
        LirVReg other = next->a == result ? next->b : next->b == result ? next->a : 0;
        return other && is_const[other] && imm[other] == 0;
    }
    return false;
}

/* CCMP Xn, Xm, #0, EQ: retain a mismatch (Z=0) from an earlier comparison. */
static uint32_t enc_ccmp_if_equal(uint32_t rn, uint32_t rm)
{
    return 0xFA400000u | (rm << 16) | (rn << 5);
}

/* Compare pairs of words, then cover any tail with in-range scalar loads. */
static void emit_fixed_memcmp_for_equality(Arm64Cx *cx, uint32_t size)
{
    if (!size) {
        emit_mov_imm64(cx, 0, 0);
        return;
    }
    uint32_t off = 0;
    while (size - off >= 16) {
        uint32_t ldp = 0xA9400000u | ((off / 8) << 15);
        emit32(cx, ldp | (10u << 10) | 9u);               /* LDP x9, x10, [x0, #off] */
        emit32(cx, ldp | (16u << 10) | (1u << 5) | 11u); /* LDP x11, x16, [x1, #off] */
        emit32(cx, off ? enc_ccmp_if_equal(9, 11) : enc_subs_reg(true, 31, 9, 11));
        emit32(cx, enc_ccmp_if_equal(10, 16));
        off += 16;
    }
    if (off < size) {
        LirType ty = size >= 8 ? LT_I64 : size >= 4 ? LT_I32 : size >= 2 ? LT_I16 : LT_I8;
        uint32_t last = size - arm64_lir_type_size(ty);
        if (off < last) {
            emit_mem_load_off(cx, ty, 9, 0, off);
            emit_mem_load_off(cx, ty, 10, 1, off);
            emit32(cx, off ? enc_ccmp_if_equal(9, 10) : enc_subs_reg(true, 31, 9, 10));
        }
        emit_mem_ldur(cx, ty, 9, 0, (int32_t)last);
        emit_mem_ldur(cx, ty, 10, 1, (int32_t)last);
        emit32(cx, off || last ? enc_ccmp_if_equal(9, 10) : enc_subs_reg(true, 31, 9, 10));
    }
    emit32(cx, enc_cset(0, 1)); /* w0 = (any byte differs) */
}

/* STUR B/H/S/D/Q uses a byte offset even when the tail is unaligned.
 * The matching LDUR sets bit 22. For a fill, v0 already contains the byte. */
static void emit_memory_chunk(Arm64Cx *cx, uint32_t dst, uint32_t src, bool copy,
                              unsigned log_width, unsigned offset)
{
    static const uint32_t stores[] = {
        0x3C000000u, 0x7C000000u, 0xBC000000u, 0xFC000000u, 0x3C800000u
    };
    uint32_t op = stores[log_width] | (offset << 12);
    if (copy)
        emit32(cx, op | (1u << 22) | (src << 5));
    emit32(cx, op | (dst << 5));
}

static bool emit_fixed_memory_call(Arm64Cx *cx, const LirFunc *f, const LirInst *in,
                                   const bool *is_const, const uint64_t *imm)
{
    if (in->op != LI_CALL || !in->callee || in->nargs != 3 || in->ty != LT_PTR)
        return false;
    const LirVReg *args = f->call_args.items + in->first_arg;
    const uint8_t *types = f->call_arg_tys.items + in->first_arg;
    if (types[0] != LT_PTR || types[2] != LT_I64 || !is_const[args[2]] || imm[args[2]] > 64)
        return false;
    bool copy = types[1] == LT_PTR && strcmp(in->callee, "memcpy") == 0;
    if (!copy && !(types[1] == LT_I32 && strcmp(in->callee, "memset") == 0))
        return false;

    unsigned size = (unsigned)imm[args[2]];
    uint32_t dst = vreg_in(cx, 9, args[0]);
    if (size) {
        uint32_t src = 0;
        if (copy) {
            src = vreg_in(cx, 10, args[1]);
        } else if (is_const[args[1]]) {
            unsigned byte = (unsigned)imm[args[1]] & 255;
            emit32(cx, 0x4F00E400u | ((byte >> 5) << 16) | ((byte & 31) << 5)); /* MOVI v0.16b */
        } else {
            uint32_t byte = vreg_in(cx, 10, args[1]);
            emit32(cx, 0x4E010C00u | (byte << 5)); /* DUP v0.16b, Wbyte */
        }

        unsigned off = 0;
        while (size - off >= 32) {
            uint32_t pair = (off / 16) << 15;
            if (copy)
                emit32(cx, 0xAD400400u | pair | (src << 5)); /* LDP q0, q1 */
            emit32(cx, 0xAD000000u | pair | ((unsigned)copy << 10) | (dst << 5));
            off += 32;
        }
        if (off < size) {
            unsigned log_width = size >= 16 ? 4 : size >= 8 ? 3 : size >= 4 ? 2 : size >= 2 ? 1 : 0;
            unsigned tail = size - (1u << log_width);
            if (off < tail)
                emit_memory_chunk(cx, dst, src, copy, log_width, off);
            emit_memory_chunk(cx, dst, src, copy, log_width, tail);
        }
    }
    if (in->dst)
        emit_store_vreg(cx, dst, in->dst);
    return true;
}

static void emit_call_inst(Arm64Cx *cx, const LirFunc *f, const LirBlock *bb,
                           uint32_t bi, uint32_t ii, uint32_t emit_len, uint32_t nblks,
                           const LirInst *in,
                           const uint32_t *saved_regs, uint32_t nsaved,
                           bool has_stack_slot_addr, bool do_shrink_wrap, const bool *is_fast_pre,
                           const bool *v_is_const, const uint64_t *v_imm_val,
                           const uint32_t *v_use_cnt, bool *did_tail_call)
{
                if (emit_fixed_memory_call(cx, f, in, v_is_const, v_imm_val))
                    return;
                /* Save any caller-saved promoted slot_regs (x1..x7) live across this call. */
                uint8_t csave_rmask = 0;
                if (cx->ncall_saves > 0) {
                    uint32_t lo = 0, hi = cx->ncall_saves;
                    while (lo < hi) {
                        uint32_t mid = lo + ((hi - lo) >> 1);
                        const CallSaveInfo *ci = &cx->call_saves[mid];
                        if (ci->bi < bi || (ci->bi == bi && ci->ii < ii)) lo = mid + 1;
                        else hi = mid;
                    }
                    if (lo < cx->ncall_saves && cx->call_saves[lo].bi == bi && cx->call_saves[lo].ii == ii)
                        csave_rmask = cx->call_saves[lo].reg_mask;
                }
                if (csave_rmask) {
                    for (uint32_t r = 1; r <= 7; r++) {
                        if (csave_rmask & (1u << r))
                            emit_fp_store64(cx, r, cx->csave_off[r]);
                    }
                }
                /* Compute AAPCS64 register & stack arg offsets for arguments past x7 / d7. */
                uint32_t gi = 0, fi = 0, stack_off = 0;
                uint32_t arg_soff[32];
                bool arg_on_stack[32];
                Arm64HfaSignature *hfas = in->arm64_hfas;
                bool hfa_result = hfas && hfas->result.count;
                for (uint32_t k = 0; k < in->nargs && k < 32; k++) {
                    uint8_t raw_at = f->call_arg_tys.items[in->first_arg + k];
                    bool align16 = (raw_at & LARG_ALIGN16) && cx->tgt && cx->tgt->align_i128_reg_pair;
                    uint8_t at = (uint8_t)(raw_at & LARG_TYPE_MASK);
                    bool is_fp = !(raw_at & LARG_GPR) && (at == LT_F32 || at == LT_F64);
                    if (hfas && hfas->args[k].count) {
                        Arm64Hfa h = hfas->args[k];
                        arg_on_stack[k] = fi + h.count > 8;
                        if (arg_on_stack[k]) {
                            fi = 8;
                            arg_soff[k] = arm64_hfa_stack(h, cx->tgt->pack_stack_args, &stack_off);
                        } else fi += h.count;
                    } else if (raw_at & LARG_STACK8) {
                        stack_off = (stack_off + 7u) & ~7u;
                        arg_on_stack[k] = true;
                        arg_soff[k] = stack_off;
                        stack_off += 8u;
                    } else if (is_fp && fi < 8) {
                        arg_on_stack[k] = false;
                        fi++;
                    } else if (!is_fp && gi < 8) {
                        if (align16 && (gi & 1u))
                            gi++;
                        if (gi < 8) {
                            arg_on_stack[k] = false;
                            gi++;
                        } else {
                            stack_off = (stack_off + 15u) & ~15u;
                            arg_on_stack[k] = true;
                            arg_soff[k] = stack_off;
                            stack_off += 8u;
                        }
                    } else {
                        uint32_t sz = (cx->tgt && cx->tgt->pack_stack_args) ? arm64_lir_type_size(at) : 8u;
                        uint32_t al = align16 ? 16u : sz;
                        stack_off = (stack_off + al - 1u) & ~(al - 1u);
                        arg_on_stack[k] = true;
                        arg_soff[k] = stack_off;
                        stack_off += sz;
                    }
                }
                uint32_t result_off = (stack_off + 7u) & ~7u;
                if (hfa_result) stack_off = result_off + 8;
                uint32_t stack_bytes = (stack_off + 15u) & ~15u;
                if (stack_bytes > 0) {
                    emit32(cx, enc_sub_imm(true, 31, 31, stack_bytes));
                    cx->sp_adjust = stack_bytes;
                }

                /* Store stack arguments first (vreg loads use FP/x29 so SP adjustment is safe). */
                for (uint32_t k = 0; k < in->nargs && k < 32; k++) {
                    if (!arg_on_stack[k]) continue;
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    uint8_t at = (uint8_t)(f->call_arg_tys.items[in->first_arg + k] & LARG_TYPE_MASK);
                    emit_load_vreg(cx, 9, av);
                    emit32(cx, enc_add_imm(true, 10, 31, arg_soff[k]));
                    if (hfas && hfas->args[k].count) {
                        Arm64Hfa h = hfas->args[k];
                        for (unsigned j = 0; j < h.count; ++j) {
                            uint32_t wide = h.width == 8 ? 0x40000000u : 0;
                            emit32(cx, 0xB9400000u | wide | (j << 10) | (9u << 5) | 11u);
                            emit32(cx, 0xB9000000u | wide | (j << 10) | (10u << 5) | 11u);
                        }
                    } else emit_mem_store(cx, at, 9, 10);
                }

                /* Load register arguments into x0..x7 and s0..s7/d0..d7. */
                gi = 0; fi = 0;
                for (uint32_t k = 0; k < in->nargs && k < 32; k++) {
                    if (arg_on_stack[k]) continue;
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    uint8_t raw_at = f->call_arg_tys.items[in->first_arg + k];
                    bool align16 = (raw_at & LARG_ALIGN16) && cx->tgt && cx->tgt->align_i128_reg_pair;
                    uint8_t at = (uint8_t)(raw_at & LARG_TYPE_MASK);
                    if (hfas && hfas->args[k].count) {
                        Arm64Hfa h = hfas->args[k];
                        emit_load_vreg(cx, 9, av);
                        emit_hfa_regs(cx, h, fi, 9, true);
                        fi += h.count;
                    } else if (!(raw_at & LARG_GPR) && (at == LT_F32 || at == LT_F64)) {
                        bool is_f64 = (at == LT_F64);
                        uint32_t fa = fp_in(cx, fi, av, is_f64);
                        if (fa != fi) emit32(cx, enc_fmov_reg(is_f64, fi, fa));
                        fi++;
                    } else {
                        if (align16 && (gi & 1u))
                            gi++;
                        emit_load_vreg(cx, gi++, av);
                    }
                }

                /* Optional C ABI indirect struct return buffer in x8. */
                if (in->b)
                    emit_load_vreg(cx, 8, in->b);
                if (hfa_result) {
                    emit32(cx, enc_add_imm(true, 10, 31, result_off));
                    emit_mem_store(cx, LT_PTR, 8, 10);
                }

                if (in->op == LI_CALL_INDIRECT) {
                    emit_load_vreg(cx, 16, in->a);
                    emit32(cx, 0xD63F0200u); /* BLR X16 */
                } else if (!f->arm64_hfas && !has_stack_slot_addr && stack_bytes == 0 && !csave_rmask &&
                           !(do_shrink_wrap && is_fast_pre[bi]) && ii + 1 == emit_len &&
                           !(in->nargs == 5 && in->callee && strcmp(in->callee, "bhop_buf_copy") == 0) &&
                           !(in->nargs == 2 && in->callee && strcmp(in->callee, "__bhop_str_eq") == 0) &&
                           !(in->callee && strncmp(in->callee, "__bhop_volatile_", 16) == 0) &&
                           ((bb->term.kind == LTERM_RET && bb->term.val2 == 0 &&
                             ((in->dst == 0 && bb->term.val == 0) ||
                              (in->dst != 0 && bb->term.val == in->dst && in->ty == f->ret_ty))) ||
                            (bb->term.kind == LTERM_JMP && bb->term.target < nblks && in->dst == 0 &&
                             f->blocks.items[bb->term.target].insts.len == 0 &&
                             f->blocks.items[bb->term.target].term.kind == LTERM_RET &&
                             f->blocks.items[bb->term.target].term.val == 0 &&
                             f->blocks.items[bb->term.target].term.val2 == 0))) {
                    /* Tail-call optimization: restore callee-saved regs + frame and B _callee! */
                    if (cx->win_frame) emit_win_epilogue(cx);
                    else {
                        for (uint32_t k = 0; k < nsaved; k += 2) {
                            uint32_t r0 = saved_regs[k];
                            int32_t off = -16 * (int32_t)(k / 2 + 1);
                            if (k + 1 < nsaved) {
                                uint32_t r1 = saved_regs[k + 1];
                                int32_t imm7 = off / 8;
                                emit32(cx, 0xA9400000u | (((uint32_t)imm7 & 0x7Fu) << 15) | (r1 << 10) | (29u << 5) | r0);
                            } else {
                                emit32(cx, 0xF8400000u | (((uint32_t)off & 0x1FFu) << 12) | (29u << 5) | r0);
                            }
                        }
                        int32_t tc_fbase = -16 * (int32_t)((nsaved + 1u) / 2u);
                        for (uint32_t k = 0; k < cx->nsaved_fregs; k += 2) {
                            uint32_t f0 = cx->saved_fregs[k];
                            int32_t off = tc_fbase - 16 * (int32_t)(k / 2 + 1);
                            if (k + 1 < cx->nsaved_fregs) {
                                uint32_t f1 = cx->saved_fregs[k + 1];
                                int32_t imm7 = off / 8;
                                emit32(cx, 0x6D400000u | (((uint32_t)imm7 & 0x7Fu) << 15) | (f1 << 10) | (29u << 5) | f0);
                            } else {
                                emit_fp_mem_ldur(cx, true, f0, 29, off);
                            }
                        }
                        emit32(cx, 0x910003BFu); /* MOV sp, x29 */
                        emit32(cx, 0xA8C17BFDu); /* LDP x29, x30, [sp], #16 */
                    }
                    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
                        .offset = cur_off(cx), .kind = NREL_ARM64_JUMP26,
                        .symbol = in->callee, .addend = 0, .is_rodata = false, .is_data = false,
                    }));
                    emit32(cx, 0x14000000u); /* B _callee */
                    *did_tail_call = true;
                    return;
                } else if (in->nargs == 5 && in->callee && strcmp(in->callee, "bhop_buf_copy") == 0 &&
                           v_is_const[f->call_args.items[in->first_arg + 4]] &&
                           v_imm_val[f->call_args.items[in->first_arg + 4]] == 1) {
                    /* Inline byte-slice bhop_buf_copy(p=x0, at=x1, src=x2, n=x3, size=1):
                     * branchless/unaligned fast path for n <= 32, direct memcpy(p+at, src, n) for n > 32. */
                    uint32_t cbz_off = cur_off(cx);
                    emit32(cx, 0xB4000003u);                        /* cbz x3, .done */
                    emit32(cx, enc_add_reg(true, 0, 0, 1));         /* add x0, x0, x1 */
                    emit32(cx, enc_subs_imm(true, 31, 3, 32));      /* cmp x3, #32 */
                    uint32_t bhi_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x8, 0));                 /* b.hi .call_memcpy */
                    emit32(cx, enc_subs_imm(true, 31, 3, 16));      /* cmp x3, #16 */
                    uint32_t blo16_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x3, 0));                 /* b.lo .lt16 */
                    /* 16 <= n <= 32: two overlapping 16-byte NEON loads/stores! */
                    emit32(cx, enc_sub_imm(true, 9, 3, 16));        /* sub x9, x3, #16 */
                    emit32(cx, 0x3DC00000u | (2u << 5) | 0u);       /* ldr q0, [x2] */
                    emit32(cx, 0x3CE06800u | (9u << 16) | (2u << 5) | 1u); /* ldr q1, [x2, x9] */
                    emit32(cx, 0x3D800000u | (0u << 5) | 0u);       /* str q0, [x0] */
                    emit32(cx, 0x3CA06800u | (9u << 16) | (0u << 5) | 1u); /* str q1, [x0, x9] */
                    uint32_t bdone0_off = cur_off(cx);
                    emit32(cx, 0x14000000u);                        /* b .done */
                    /* .lt16: */
                    uint32_t lt16_off = cur_off(cx);
                    emit32(cx, enc_subs_imm(true, 31, 3, 8));       /* cmp x3, #8 */
                    uint32_t blo8_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x3, 0));                 /* b.lo .lt8 */
                    /* 8 <= n <= 15: two overlapping 8-byte unaligned loads/stores. */
                    emit32(cx, enc_sub_imm(true, 9, 3, 8));         /* sub x9, x3, #8 */
                    emit32(cx, 0xF9400000u | (2u << 5) | 10u);      /* ldr x10, [x2] */
                    emit32(cx, 0xF8606800u | (9u << 16) | (2u << 5) | 11u); /* ldr x11, [x2, x9] */
                    emit32(cx, 0xF9000000u | (0u << 5) | 10u);      /* str x10, [x0] */
                    emit32(cx, 0xF8206800u | (9u << 16) | (0u << 5) | 11u); /* str x11, [x0, x9] */
                    uint32_t bdone1_off = cur_off(cx);
                    emit32(cx, 0x14000000u);                        /* b .done */
                    /* .lt8: */
                    uint32_t lt8_off = cur_off(cx);
                    emit32(cx, enc_subs_imm(true, 31, 3, 4));       /* cmp x3, #4 */
                    uint32_t blo4_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x3, 0));                 /* b.lo .lt4 */
                    /* 4 <= n <= 7: two overlapping 4-byte unaligned loads/stores. */
                    emit32(cx, enc_sub_imm(true, 9, 3, 4));         /* sub x9, x3, #4 */
                    emit32(cx, 0xB9400000u | (2u << 5) | 10u);      /* ldr w10, [x2] */
                    emit32(cx, 0xB8606800u | (9u << 16) | (2u << 5) | 11u); /* ldr w11, [x2, x9] */
                    emit32(cx, 0xB9000000u | (0u << 5) | 10u);      /* str w10, [x0] */
                    emit32(cx, 0xB8206800u | (9u << 16) | (0u << 5) | 11u); /* str w11, [x0, x9] */
                    uint32_t bdone2_off = cur_off(cx);
                    emit32(cx, 0x14000000u);                        /* b .done */
                    /* .lt4: 1 <= n <= 3, branchless 3-byte copy. */
                    uint32_t lt4_off = cur_off(cx);
                    emit32(cx, 0x39400000u | (2u << 5) | 10u);      /* ldrb w10, [x2] */
                    emit32(cx, 0xD341FC69u);                        /* lsr x9, x3, #1 */
                    emit32(cx, 0x38606800u | (9u << 16) | (2u << 5) | 11u); /* ldrb w11, [x2, x9] */
                    emit32(cx, enc_sub_imm(true, 16, 3, 1));        /* sub x16, x3, #1 */
                    emit32(cx, 0x38606800u | (16u << 16) | (2u << 5) | 17u); /* ldrb w17, [x2, x16] */
                    emit32(cx, 0x39000000u | (0u << 5) | 10u);      /* strb w10, [x0] */
                    emit32(cx, 0x38206800u | (9u << 16) | (0u << 5) | 11u); /* strb w11, [x0, x9] */
                    emit32(cx, 0x38206800u | (16u << 16) | (0u << 5) | 17u); /* strb w17, [x0, x16] */
                    uint32_t bdone3_off = cur_off(cx);
                    emit32(cx, 0x14000000u);                        /* b .done */
                    /* .call_memcpy: */
                    uint32_t call_off = cur_off(cx);
                    emit32(cx, enc_orr(true, 1, 31, 2));            /* mov x1, x2 */
                    emit32(cx, enc_orr(true, 2, 31, 3));            /* mov x2, x3 */
                    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
                        .offset = cur_off(cx), .kind = NREL_ARM64_BRANCH26,
                        .symbol = "memcpy", .addend = 0, .is_rodata = false, .is_data = false,
                    }));
                    emit32(cx, 0x94000000u);                        /* bl _memcpy */
                    /* .done: */
                    uint32_t done_off = cur_off(cx);
                    patch32(cx, cbz_off, 0xB4000000u | ((((int32_t)(done_off - cbz_off) / 4) & 0x7FFFFu) << 5) | 3u);
                    patch32(cx, bhi_off, enc_b_cond(0x8, (int32_t)(call_off - bhi_off) / 4));
                    patch32(cx, blo16_off, enc_b_cond(0x3, (int32_t)(lt16_off - blo16_off) / 4));
                    patch32(cx, bdone0_off, 0x14000000u | (((int32_t)(done_off - bdone0_off) / 4) & 0x03FFFFFFu));
                    patch32(cx, blo8_off, enc_b_cond(0x3, (int32_t)(lt8_off - blo8_off) / 4));
                    patch32(cx, bdone1_off, 0x14000000u | (((int32_t)(done_off - bdone1_off) / 4) & 0x03FFFFFFu));
                    patch32(cx, blo4_off, enc_b_cond(0x3, (int32_t)(lt4_off - blo4_off) / 4));
                    patch32(cx, bdone2_off, 0x14000000u | (((int32_t)(done_off - bdone2_off) / 4) & 0x03FFFFFFu));
                    patch32(cx, bdone3_off, 0x14000000u | (((int32_t)(done_off - bdone3_off) / 4) & 0x03FFFFFFu));
                } else if (in->callee && strncmp(in->callee, "__bhop_volatile_", 16) == 0) {
                    /* Inline __bhop_volatile_load(p=x0) -> w0, x0, s0 or d0, and
                     * __bhop_volatile_store(p=x0, v=w1, x1, s0 or d0) (13.1): one
                     * access of the width of the type, made at the call. */
                    bool store = strcmp(in->callee, "__bhop_volatile_store") == 0;
                    uint8_t ty = store ? f->call_arg_tys.items[in->first_arg + 1] : in->ty;
                    uint32_t op;
                    switch (ty) {
                    case LT_I8:  op = 0x39000000u; break;            /* strb / ldrb */
                    case LT_I16: op = 0x79000000u; break;            /* strh / ldrh */
                    case LT_I32: op = 0xB9000000u; break;            /* str / ldr w */
                    case LT_F32: op = 0xBD000000u; break;            /* str / ldr s */
                    case LT_F64: op = 0xFD000000u; break;            /* str / ldr d */
                    default:     op = 0xF9000000u; break;            /* str / ldr x */
                    }
                    bool fp = ty == LT_F32 || ty == LT_F64;
                    if (store)
                        emit32(cx, op | (fp ? 0u : 1u));             /* str {w1,x1,s0,d0}, [x0] */
                    else
                        emit32(cx, op | 0x00400000u);                /* ldr {w0,x0,s0,d0}, [x0] */
                } else if (in->nargs == 2 && in->callee && strcmp(in->callee, "__bhop_str_eq") == 0) {
                    /* Inline string equality __bhop_str_eq(a=x0, b=x1) -> w0 (0/1):
                     * length check -> empty -> same-ptr -> unaligned 1..16B fast path -> memcmp. */
                    emit32(cx, 0xF9400000u | (1u << 10) | (0u << 5) | 9u);  /* ldr x9, [x0, #8] */
                    emit32(cx, 0xF9400000u | (1u << 10) | (1u << 5) | 10u); /* ldr x10, [x1, #8] */
                    emit32(cx, 0xEB00001Fu | (10u << 16) | (9u << 5));      /* cmp x9, x10 */
                    uint32_t bne_len_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x1, 0));                         /* b.ne .false */
                    uint32_t cbz_len_off = cur_off(cx);
                    emit32(cx, 0xB4000009u);                                /* cbz x9, .true */
                    emit32(cx, 0xF9400000u | (0u << 5) | 0u);               /* ldr x0, [x0] */
                    emit32(cx, 0xF9400000u | (1u << 5) | 1u);               /* ldr x1, [x1] */
                    emit32(cx, 0xEB00001Fu | (1u << 16) | (0u << 5));       /* cmp x0, x1 */
                    uint32_t beq_ptr_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x0, 0));                         /* b.eq .true */
                    emit32(cx, enc_subs_imm(true, 31, 9, 16));              /* cmp x9, #16 */
                    uint32_t bhi16_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x8, 0));                         /* b.hi .call_memcmp */
                    emit32(cx, enc_subs_imm(true, 31, 9, 8));               /* cmp x9, #8 */
                    uint32_t blo8_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x3, 0));                         /* b.lo .lt8 */
                    /* 8 <= len <= 16: two overlapping 8-byte loads. */
                    emit32(cx, enc_sub_imm(true, 11, 9, 8));                /* sub x11, x9, #8 */
                    emit32(cx, 0xF9400000u | (0u << 5) | 12u);              /* ldr x12, [x0] */
                    emit32(cx, 0xF9400000u | (1u << 5) | 13u);              /* ldr x13, [x1] */
                    emit32(cx, 0xEB00001Fu | (13u << 16) | (12u << 5));     /* cmp x12, x13 */
                    uint32_t bne8_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x1, 0));                         /* b.ne .false */
                    emit32(cx, enc_ldr64_byte_index(12, 0, 11));
                    emit32(cx, enc_ldr64_byte_index(13, 1, 11));
                    emit32(cx, 0xEB00001Fu | (13u << 16) | (12u << 5));     /* cmp x12, x13 */
                    emit32(cx, 0x1A9F17E0u);                                /* cset w0, eq */
                    uint32_t bd0_off = cur_off(cx);
                    emit32(cx, 0x14000000u);                                /* b .done */
                    /* .lt8: */
                    uint32_t lt8_off = cur_off(cx);
                    emit32(cx, enc_subs_imm(true, 31, 9, 4));               /* cmp x9, #4 */
                    uint32_t blo4_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x3, 0));                         /* b.lo .lt4 */
                    /* 4 <= len <= 7: two overlapping 4-byte loads. */
                    emit32(cx, enc_sub_imm(true, 11, 9, 4));                /* sub x11, x9, #4 */
                    emit32(cx, 0xB9400000u | (0u << 5) | 12u);              /* ldr w12, [x0] */
                    emit32(cx, 0xB9400000u | (1u << 5) | 13u);              /* ldr w13, [x1] */
                    emit32(cx, 0x6B00001Fu | (13u << 16) | (12u << 5));     /* cmp w12, w13 */
                    uint32_t bne4_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x1, 0));                         /* b.ne .false */
                    emit32(cx, 0xB8606800u | (11u << 16) | (0u << 5) | 12u);/* ldr w12, [x0, x11] */
                    emit32(cx, 0xB8606800u | (11u << 16) | (1u << 5) | 13u);/* ldr w13, [x1, x11] */
                    emit32(cx, 0x6B00001Fu | (13u << 16) | (12u << 5));     /* cmp w12, w13 */
                    emit32(cx, 0x1A9F17E0u);                                /* cset w0, eq */
                    uint32_t bd1_off = cur_off(cx);
                    emit32(cx, 0x14000000u);                                /* b .done */
                    /* .lt4: 1 <= len <= 3, branchless 3-byte compare. */
                    uint32_t lt4_off = cur_off(cx);
                    emit32(cx, 0x39400000u | (0u << 5) | 12u);              /* ldrb w12, [x0] */
                    emit32(cx, 0x39400000u | (1u << 5) | 13u);              /* ldrb w13, [x1] */
                    emit32(cx, 0x6B00001Fu | (13u << 16) | (12u << 5));     /* cmp w12, w13 */
                    uint32_t bne1_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x1, 0));                         /* b.ne .false */
                    emit32(cx, 0xD341FD2Bu);                                /* lsr x11, x9, #1 */
                    emit32(cx, 0x38606800u | (11u << 16) | (0u << 5) | 12u);/* ldrb w12, [x0, x11] */
                    emit32(cx, 0x38606800u | (11u << 16) | (1u << 5) | 13u);/* ldrb w13, [x1, x11] */
                    emit32(cx, 0x6B00001Fu | (13u << 16) | (12u << 5));     /* cmp w12, w13 */
                    uint32_t bne2_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x1, 0));                         /* b.ne .false */
                    emit32(cx, enc_sub_imm(true, 11, 9, 1));                /* sub x11, x9, #1 */
                    emit32(cx, 0x38606800u | (11u << 16) | (0u << 5) | 12u);/* ldrb w12, [x0, x11] */
                    emit32(cx, 0x38606800u | (11u << 16) | (1u << 5) | 13u);/* ldrb w13, [x1, x11] */
                    emit32(cx, 0x6B00001Fu | (13u << 16) | (12u << 5));     /* cmp w12, w13 */
                    emit32(cx, 0x1A9F17E0u);                                /* cset w0, eq */
                    uint32_t bd2_off = cur_off(cx);
                    emit32(cx, 0x14000000u);                                /* b .done */
                    /* .call_memcmp: */
                    uint32_t call_off = cur_off(cx);
                    emit32(cx, enc_orr(true, 2, 31, 9));                    /* mov x2, x9 */
                    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
                        .offset = cur_off(cx), .kind = NREL_ARM64_BRANCH26,
                        .symbol = "memcmp", .addend = 0, .is_rodata = false, .is_data = false,
                    }));
                    emit32(cx, 0x94000000u);                                /* bl _memcmp */
                    emit32(cx, enc_subs_imm(false, 31, 0, 0));              /* cmp w0, #0 */
                    emit32(cx, 0x1A9F17E0u);                                /* cset w0, eq */
                    uint32_t bd3_off = cur_off(cx);
                    emit32(cx, 0x14000000u);                                /* b .done */
                    /* .false: */
                    uint32_t false_off = cur_off(cx);
                    emit32(cx, 0x52800000u);                                /* mov w0, #0 */
                    uint32_t bd4_off = cur_off(cx);
                    emit32(cx, 0x14000000u);                                /* b .done */
                    /* .true: */
                    uint32_t true_off = cur_off(cx);
                    emit32(cx, 0x52800020u);                                /* mov w0, #1 */
                    /* .done: */
                    uint32_t done_off = cur_off(cx);
                    patch32(cx, bne_len_off, enc_b_cond(0x1, (int32_t)(false_off - bne_len_off) / 4));
                    patch32(cx, cbz_len_off, 0xB4000000u | ((((int32_t)(true_off - cbz_len_off) / 4) & 0x7FFFFu) << 5) | 9u);
                    patch32(cx, beq_ptr_off, enc_b_cond(0x0, (int32_t)(true_off - beq_ptr_off) / 4));
                    patch32(cx, bhi16_off, enc_b_cond(0x8, (int32_t)(call_off - bhi16_off) / 4));
                    patch32(cx, blo8_off, enc_b_cond(0x3, (int32_t)(lt8_off - blo8_off) / 4));
                    patch32(cx, bne8_off, enc_b_cond(0x1, (int32_t)(false_off - bne8_off) / 4));
                    patch32(cx, bd0_off, 0x14000000u | (((int32_t)(done_off - bd0_off) / 4) & 0x03FFFFFFu));
                    patch32(cx, blo4_off, enc_b_cond(0x3, (int32_t)(lt4_off - blo4_off) / 4));
                    patch32(cx, bne4_off, enc_b_cond(0x1, (int32_t)(false_off - bne4_off) / 4));
                    patch32(cx, bd1_off, 0x14000000u | (((int32_t)(done_off - bd1_off) / 4) & 0x03FFFFFFu));
                    patch32(cx, bne1_off, enc_b_cond(0x1, (int32_t)(false_off - bne1_off) / 4));
                    patch32(cx, bne2_off, enc_b_cond(0x1, (int32_t)(false_off - bne2_off) / 4));
                    patch32(cx, bd2_off, 0x14000000u | (((int32_t)(done_off - bd2_off) / 4) & 0x03FFFFFFu));
                    patch32(cx, bd3_off, 0x14000000u | (((int32_t)(done_off - bd3_off) / 4) & 0x03FFFFFFu));
                    patch32(cx, bd4_off, 0x14000000u | (((int32_t)(done_off - bd4_off) / 4) & 0x03FFFFFFu));
                } else if (in->nargs == 3 && in->ty == LT_I32 && in->callee &&
                           strcmp(in->callee, "memcmp") == 0 &&
                           f->call_arg_tys.items[in->first_arg] == LT_PTR &&
                           f->call_arg_tys.items[in->first_arg + 1] == LT_PTR &&
                           f->call_arg_tys.items[in->first_arg + 2] == LT_I64 &&
                           v_is_const[f->call_args.items[in->first_arg + 2]] &&
                           v_imm_val[f->call_args.items[in->first_arg + 2]] <= 64 &&
                           only_compared_to_zero(bb, ii, in->dst, v_use_cnt, v_is_const, v_imm_val)) {
                    emit_fixed_memcmp_for_equality(cx, (uint32_t)v_imm_val[f->call_args.items[in->first_arg + 2]]);
                } else if (in->nargs == 1 && !in->dst && in->callee &&
                           (strcmp(in->callee, "bhop_ref_retain") == 0 ||
                            strcmp(in->callee, "bhop_ref_release") == 0)) {
                    /* Fast-path null guard: bhop_ref_retain(NULL) / bhop_ref_release(NULL) are no-ops. */
                    emit32(cx, 0xB4000040u); /* cbz x0, .+8 (skip the 4-byte bl) */
                    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
                        .offset = cur_off(cx), .kind = NREL_ARM64_BRANCH26,
                        .symbol = in->callee, .addend = 0, .is_rodata = false, .is_data = false,
                    }));
                    emit32(cx, 0x94000000u);
                } else {
                    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
                        .offset = cur_off(cx), .kind = NREL_ARM64_BRANCH26,
                        .symbol = in->callee, .addend = 0, .is_rodata = false, .is_data = false,
                    }));
                    emit32(cx, 0x94000000u);
                }

                if (hfa_result) {
                    emit32(cx, enc_add_imm(true, 10, 31, result_off));
                    emit_mem_load(cx, LT_PTR, 9, 10);
                    emit_hfa_regs(cx, hfas->result, 0, 9, false);
                }
                if (stack_bytes > 0) {
                    emit32(cx, enc_add_imm(true, 31, 31, stack_bytes));
                    cx->sp_adjust = 0;
                }

                if (ii + 1 < bb->insts.len && bb->insts.items[ii + 1].op == LI_GET_RET1)
                    emit32(cx, enc_orr(true, 16, 31, 1)); /* save x1 in x16 before dst store can touch x1 */
                if (in->dst) {
                    if (in->ty == LT_F32 || in->ty == LT_F64)
                        fp_commit(cx, 0, in->dst, in->ty == LT_F64);
                    else
                        emit_store_vreg(cx, 0, in->dst);
                }
                if (csave_rmask) {
                    for (uint32_t r = 1; r <= 7; r++) {
                        if (csave_rmask & (1u << r))
                            emit_fp_load64(cx, r, cx->csave_off[r]);
                    }
                }
}

/* Emits inline ARM64 LDP/STP loops for LI_MEMCPY and LI_MEMZERO. */
static void emit_memcpy_memzero_inst(Arm64Cx *cx, const LirInst *in)
{
    switch (in->op) {
            case LI_MEMCPY: {
                uint32_t rd = vreg_in(cx, 9, in->a);
                uint32_t rs = vreg_in(cx, 10, in->b);
                uint64_t rem = in->imm;
                if (rem <= 64) {
                    /* Fixed-offset loads/stores directly from rd/rs (no mov x9/x10 needed!). */
                    uint32_t off = 0;
                    while (rem >= 32) {
                        emit32(cx, 0xAD400000u | ((off / 16u) << 15) | (1u << 10) | (rs << 5) | 0u); /* LDP q0, q1, [rs, #off] */
                        emit32(cx, 0xAD000000u | ((off / 16u) << 15) | (1u << 10) | (rd << 5) | 0u); /* STP q0, q1, [rd, #off] */
                        off += 32; rem -= 32;
                    }
                    while (rem >= 16) {
                        emit32(cx, 0xA9400000u | ((off / 8u) << 15) | (17u << 10) | (rs << 5) | 16u); /* LDP x16, x17, [rs, #off] */
                        emit32(cx, 0xA9000000u | ((off / 8u) << 15) | (17u << 10) | (rd << 5) | 16u); /* STP x16, x17, [rd, #off] */
                        off += 16; rem -= 16;
                    }
                    if (rem >= 8) {
                        emit32(cx, 0xF9400000u | ((off / 8u) << 10) | (rs << 5) | 16u); /* LDR x16, [rs, #off] */
                        emit32(cx, 0xF9000000u | ((off / 8u) << 10) | (rd << 5) | 16u); /* STR x16, [rd, #off] */
                        off += 8; rem -= 8;
                    }
                    if (rem >= 4) {
                        emit32(cx, 0xB9400000u | ((off / 4u) << 10) | (rs << 5) | 16u); /* LDR w16, [rs, #off] */
                        emit32(cx, 0xB9000000u | ((off / 4u) << 10) | (rd << 5) | 16u); /* STR w16, [rd, #off] */
                        off += 4; rem -= 4;
                    }
                    while (rem > 0) {
                        emit32(cx, 0x39400000u | (off << 10) | (rs << 5) | 16u); /* LDRB w16, [rs, #off] */
                        emit32(cx, 0x39000000u | (off << 10) | (rd << 5) | 16u); /* STRB w16, [rd, #off] */
                        off++; rem--;
                    }
                    break;
                }
                if (rd != 9) emit32(cx, enc_orr(true, 9, 31, rd));
                if (rs != 10) emit32(cx, enc_orr(true, 10, 31, rs));
                uint64_t chunks = rem / 32;
                rem %= 32;
                emit_mov_imm64(cx, 11, chunks);
                emit32(cx, 0xACC10540u); /* LDP q0, q1, [x10], #32 */
                emit32(cx, 0xAC810520u); /* STP q0, q1, [x9], #32 */
                emit32(cx, 0xF100056Bu); /* SUBS x11, x11, #1 */
                emit32(cx, enc_b_cond(0x1, -3));
                if (rem >= 16) {
                    emit32(cx, 0xA8C14550u); /* LDP x16, x17, [x10], #16 */
                    emit32(cx, 0xA8814530u); /* STP x16, x17, [x9], #16 */
                    rem -= 16;
                }
                if (rem >= 8) {
                    emit32(cx, 0xF8408550u); /* LDR x16, [x10], #8 */
                    emit32(cx, 0xF8008530u); /* STR x16, [x9], #8 */
                    rem -= 8;
                }
                if (rem >= 4) {
                    emit32(cx, 0xB8404550u); /* LDR w16, [x10], #4 */
                    emit32(cx, 0xB8004530u); /* STR w16, [x9], #4 */
                    rem -= 4;
                }
                while (rem > 0) {
                    emit32(cx, 0x38401550u); /* LDRB w16, [x10], #1 */
                    emit32(cx, 0x38001530u); /* STRB w16, [x9], #1 */
                    rem--;
                }
                break;
            }
            case LI_MEMZERO: {
                uint32_t rd = vreg_in(cx, 9, in->a);
                uint64_t rem = in->imm;
                if (rem <= 64) {
                    /* Fixed-offset zero stores directly from rd (no mov x9, rd needed!). */
                    uint32_t off = 0;
                    while (rem >= 16) {
                        emit32(cx, 0xA9000000u | ((off / 8u) << 15) | (31u << 10) | (rd << 5) | 31u); /* STP xzr, xzr, [rd, #off] */
                        off += 16; rem -= 16;
                    }
                    if (rem >= 8) {
                        emit32(cx, 0xF9000000u | ((off / 8u) << 10) | (rd << 5) | 31u); /* STR xzr, [rd, #off] */
                        off += 8; rem -= 8;
                    }
                    if (rem >= 4) {
                        emit32(cx, 0xB9000000u | ((off / 4u) << 10) | (rd << 5) | 31u); /* STR wzr, [rd, #off] */
                        off += 4; rem -= 4;
                    }
                    while (rem > 0) {
                        emit32(cx, 0x39000000u | (off << 10) | (rd << 5) | 31u); /* STRB wzr, [rd, #off] */
                        off++; rem--;
                    }
                    break;
                }
                if (rd != 9) emit32(cx, enc_orr(true, 9, 31, rd));
                uint64_t chunks = rem / 16;
                rem %= 16;
                emit_mov_imm64(cx, 11, chunks);
                emit32(cx, 0xA8817D3Fu); /* STP xzr, xzr, [x9], #16 */
                emit32(cx, 0xF100056Bu); /* SUBS x11, x11, #1 */
                emit32(cx, enc_b_cond(0x1, -2));
                if (rem >= 8) { emit32(cx, 0xF800853Fu); rem -= 8; } /* STR xzr, [x9], #8 */
                if (rem >= 4) { emit32(cx, 0xB800453Fu); rem -= 4; } /* STR wzr, [x9], #4 */
                while (rem > 0) { emit32(cx, 0x3800153Fu); rem--; }  /* STRB wzr, [x9], #1 */
                break;
            }
    default: break;
    }
}

/* Patches intra-function branch displacements and emits the cold panic trap island. */
static void emit_branch_and_trap_fixups(Arm64Cx *cx, const uint32_t *bb_off,
                                        const BranchFixVec *fixes_p, const TrapFixVec *traps_p)
{
    BranchFixVec fixes = *fixes_p;
    TrapFixVec traps = *traps_p;
    for (uint32_t i = 0; i < fixes.len; i++) {
        BranchFix bf = fixes.items[i];
        int32_t diff_words = ((int32_t)bb_off[bf.target_bb] - (int32_t)bf.inst_off) / 4;
        if (bf.kind == 1)
            patch32(cx, bf.inst_off, enc_cbnz(false, bf.reg, diff_words));
        else if (bf.kind == 3)
            patch32(cx, bf.inst_off, enc_cbz(false, bf.reg, diff_words));
        else if (bf.kind == 4)
            patch32(cx, bf.inst_off, enc_cbnz(true, bf.reg, diff_words));
        else if (bf.kind == 5)
            patch32(cx, bf.inst_off, enc_cbz(true, bf.reg, diff_words));
        else if (bf.kind == 6 || bf.kind == 7) {
            uint32_t b5 = (uint32_t)(bf.bit >> 5) & 1u;
            uint32_t b40 = (uint32_t)(bf.bit & 31u);
            uint32_t op = (bf.kind == 7) ? 0x37000000u : 0x36000000u; /* TBNZ / TBZ */
            patch32(cx, bf.inst_off, (b5 << 31) | op | (b40 << 19) | (((uint32_t)diff_words & 0x3FFFu) << 5) | bf.reg);
        } else if (bf.kind == 2)
            patch32(cx, bf.inst_off, enc_b_cond(bf.reg, diff_words));
        else
            patch32(cx, bf.inst_off, enc_b(diff_words));
    }
    /* Cold trap island at end of function: keeps hot loops dense and turns checks into
     * single not-taken branches while preserving exact (file_id, line) panic debug info. */
    if (traps.len > 0) {
        typedef struct TrapLoc { uint32_t file_id, line, pc_off; const char *panic_kind; } TrapLoc;
        TrapLoc *emitted = arena_alloc(&cx->c->arena, traps.len * sizeof *emitted);
        uint32_t nemit = 0;
        for (uint32_t i = 0; i < traps.len; i++) {
            TrapFix tr = traps.items[i];
            const char *kind = tr.panic_kind ? tr.panic_kind : "explicit";
            uint32_t target_pc = UINT32_MAX;
            for (uint32_t j = 0; j < nemit; j++) {
                if (emitted[j].file_id == tr.file_id && emitted[j].line == tr.line &&
                    strcmp(emitted[j].panic_kind, kind) == 0) {
                    target_pc = emitted[j].pc_off;
                    break;
                }
            }
            if (target_pc == UINT32_MAX) {
                target_pc = cur_off(cx);
                if (tr.file_id) {
                    vec_push(&cx->c->arena, &cx->obj->debug_lines, ((NativeLineEntry){
                        .pc_off = target_pc, .file_id = tr.file_id, .line = tr.line,
                    }));
                }
                const char *file = (tr.file_id && cx->lp && tr.file_id <= cx->lp->debug_files.len)
                                   ? cx->lp->debug_files.items[tr.file_id - 1] : "<native>";
                emit_rodata_cstr(cx, 0, kind);
                emit32(cx, enc_orr(true, 1, 31, 0)); /* mov x1, x0 */
                emit_rodata_cstr(cx, 2, file);
                emit_mov_imm64(cx, 3, tr.line);
                emit_mov_imm64(cx, 4, 1);
                vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
                    .offset = cur_off(cx), .kind = NREL_ARM64_BRANCH26,
                    .symbol = "bhop_panic", .addend = 0, .is_rodata = false, .is_data = false,
                }));
                emit32(cx, 0x94000000u); /* bl bhop_panic */
                emit32(cx, enc_brk(1));
                emitted[nemit++] = (TrapLoc){
                    .file_id = tr.file_id, .line = tr.line, .pc_off = target_pc, .panic_kind = kind,
                };
            }
            int32_t diff_words = ((int32_t)target_pc - (int32_t)tr.inst_off) / 4;
            if (tr.kind == 0)
                patch32(cx, tr.inst_off, enc_b_cond(tr.cond_or_reg, diff_words));
            else if (tr.kind == 1)
                patch32(cx, tr.inst_off, enc_cbz(false, tr.cond_or_reg, diff_words));
            else if (tr.kind == 3)
                patch32(cx, tr.inst_off, enc_cbz(true, tr.cond_or_reg, diff_words));
            else
                patch32(cx, tr.inst_off, enc_cbnz(true, tr.cond_or_reg, diff_words));
        }
    }
}

static bool emit_func(Arm64Cx *cx, LirFunc *f)
{
    while (cur_off(cx) & 15u)
        emit32(cx, 0xD503201Fu); /* NOP: 16-byte function alignment */
    uint32_t fstart = cur_off(cx);
    uint32_t sym_idx = cx->obj->syms.len;
    vec_push(&cx->c->arena, &cx->obj->syms, ((NativeSym){
        .name = f->name, .offset = fstart, .size = 0, .exported = f->exported, .keep = f->keep,
    }));

    uint32_t saved_regs[10];
    uint32_t nsaved = 0;
    arm64_regalloc_func(cx, f, saved_regs, &nsaved);
    for (uint32_t i = 0; i < f->debug_vars.len; i++) {
        const LirDebugVar *dv = &f->debug_vars.items[i];
        if (dv->slot >= f->slots.len) continue;
        uint8_t lk = 0;
        int32_t lv = 0;
        if (cx->slot_reg && cx->slot_reg[dv->slot]) {
            lk = 1;
            lv = (int32_t)cx->slot_reg[dv->slot];
        } else if (cx->slot_freg && cx->slot_freg[dv->slot]) {
            lk = 2;
            lv = (int32_t)(cx->slot_freg[dv->slot] - 1u);
        } else if (f->slots.items[dv->slot].offset != 0) {
            lk = 0;
            lv = f->slots.items[dv->slot].offset;
        } else {
            continue;
        }
        vec_push(&cx->c->arena, &cx->obj->debug_vars, ((NativeDebugVar){
            .sym_idx = sym_idx,
            .name = dv->name,
            .loc_val = lv,
            .loc_kind = lk,
            .dbg_type = dv->dbg_type,
            .is_param = dv->is_param,
            .by_ptr = dv->by_ptr,
        }));
    }
    NativeWinFrame win_frame = { .start = fstart };
    cx->win_frame = NULL;
    if (cx->tgt->abi == TARGET_ABI_WINDOWS_ARM64) {
        cx->win_frame = &win_frame;
        win_frame_saves(&win_frame, saved_regs, nsaved, false);
        win_frame_saves(&win_frame, cx->saved_fregs, cx->nsaved_fregs, true);
    }
    uint32_t frame = cx->frame_size;
    int32_t *hfa_offsets = NULL;
    if (f->arm64_hfas) {
        hfa_offsets = arena_alloc(&cx->c->arena, f->param_tys.len * sizeof *hfa_offsets);
        for (uint32_t i = 0; i < f->param_tys.len; ++i) {
            Arm64Hfa h = i == 0 && f->arm64_indirect_result ? f->arm64_hfas->result : f->arm64_hfas->args[i];
            if (!h.count) continue;
            frame += (h.count * h.width + 15u) & ~15u;
            hfa_offsets[i] = -(int32_t)frame;
        }
        cx->frame_size = frame;
    }
    cx->sp_adjust = 0;

    /* Track small constant vregs (<4096) for immediate folding in ADD/SUB/CMP/MUL/SHL/SHR,
     * and base+offset address vregs for folding into LDR/STR and LDUR/STUR. */
    bool *v_is_imm = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_is_imm);
    bool *v_is_const = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_is_const);
    uint64_t *v_imm_val = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_imm_val);
    bool *v_const_needed = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_const_needed);
    uint8_t *v_addr_kind = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_addr_kind);
    LirVReg *v_addr_base = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_addr_base);
    LirVReg *v_addr_idx = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_addr_idx);
    int32_t *v_addr_off = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_addr_off);
    bool *v_addr_needed = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_addr_needed);
    memset(v_is_imm, 0, (f->nvregs + 1) * sizeof *v_is_imm);
    memset(v_is_const, 0, (f->nvregs + 1) * sizeof *v_is_const);
    memset(v_const_needed, 0, (f->nvregs + 1) * sizeof *v_const_needed);
    memset(v_addr_kind, 0, (f->nvregs + 1) * sizeof *v_addr_kind);
    memset(v_addr_base, 0, (f->nvregs + 1) * sizeof *v_addr_base);
    memset(v_addr_idx, 0, (f->nvregs + 1) * sizeof *v_addr_idx);
    memset(v_addr_off, 0, (f->nvregs + 1) * sizeof *v_addr_off);
    memset(v_addr_needed, 0, (f->nvregs + 1) * sizeof *v_addr_needed);
    bool *v_zext32 = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_zext32);
    bool *v_zext8 = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_zext8);
    memset(v_zext32, 0, (f->nvregs + 1) * sizeof *v_zext32);
    memset(v_zext8, 0, (f->nvregs + 1) * sizeof *v_zext8);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->dst) {
                if (in->op == LI_LOAD && in->ty == LT_I8) v_zext8[in->dst] = true;
                else if (in->op == LI_ICMP || in->op == LI_FCMP || in->op == LI_V16_ANY || in->op == LI_V16_ALL) v_zext8[in->dst] = true;
                else if (in->op == LI_CONST && in->imm <= 0xFF) v_zext8[in->dst] = true;
            }
            if (in->dst) {
                if ((in->op == LI_LOAD && (in->ty == LT_I8 || in->ty == LT_I16 || in->ty == LT_I32)) ||
                    ((in->op == LI_AND || in->op == LI_OR || in->op == LI_XOR ||
                      in->op == LI_ADD || in->op == LI_SUB || in->op == LI_MUL ||
                      in->op == LI_ADD_OVF || in->op == LI_SUB_OVF || in->op == LI_SELECT ||
                      in->op == LI_SHL || in->op == LI_LSHR || in->op == LI_ASHR ||
                      in->op == LI_ROR_IMM || in->op == LI_BSWAP || in->op == LI_NOT ||
                      in->op == LI_CLZ || in->op == LI_CTZ) &&
                     in->ty == LT_I32) ||
                    ((in->op == LI_ROR || in->op == LI_ROL) && in->ty == LT_I32 &&
                     (!v_is_const[in->b] || (v_imm_val[in->b] & 31u) != 0)) ||
                    (in->op == LI_CONST && in->ty == LT_I32 && in->imm <= 0xFFFFFFFFull) ||
                    in->op == LI_ICMP || in->op == LI_FCMP) {
                    v_zext32[in->dst] = true;
                }
            }
            if (in->op == LI_CONST) {
                v_is_const[in->dst] = true;
                v_imm_val[in->dst] = in->imm;
                if (in->imm < 4096 && in->ty != LT_F32 && in->ty != LT_F64) v_is_imm[in->dst] = true;
            }
            if (in->op == LI_SLOT_ADDR && cx->vreg_slot_alias[in->dst] == UINT32_MAX &&
                !(in->imm == 0 && in->slot < f->slots.len && cx->slot_base_reg[in->slot])) {
                int32_t off = f->slots.items[in->slot].offset + (int32_t)in->imm;
                int32_t sp_off = (int32_t)frame + off;
                if (off >= -256 && off <= 255) {
                    v_addr_kind[in->dst] = 2; /* LDUR/STUR [x29, #off] */
                    v_addr_off[in->dst] = off;
                } else if (sp_off >= 0 && sp_off < 32760) {
                    v_addr_kind[in->dst] = 3; /* LDR/STR [sp, #sp_off] (checked for scale at use) */
                    v_addr_off[in->dst] = sp_off;
                }
            }
        }
    }
    for (uint32_t v = 1; v <= f->nvregs; v++) {
        if (cx->vreg_is_remat_fp[v] && v_addr_kind[v] == 0) {
            int32_t off = cx->vreg_remat_fp_off[v];
            int32_t sp_off = (int32_t)frame + off;
            if (off >= -256 && off <= 255) {
                v_addr_kind[v] = 2;
                v_addr_off[v] = off;
            } else if (sp_off >= 0 && sp_off < 32760) {
                v_addr_kind[v] = 3;
                v_addr_off[v] = sp_off;
            }
        }
    }
    uint8_t *v_sh_val = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_sh_val);
    LirVReg *v_sh_src = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_sh_src);
    bool *v_sh_needed = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_sh_needed);
    memset(v_sh_val, 0, (f->nvregs + 1) * sizeof *v_sh_val);
    memset(v_sh_src, 0, (f->nvregs + 1) * sizeof *v_sh_src);
    memset(v_sh_needed, 0, (f->nvregs + 1) * sizeof *v_sh_needed);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_ADD && (in->ty == LT_PTR || in->ty == LT_I64) && !cx->vreg_is_remat_fp[in->dst]) {
                /* Scan forward in the same block for a LI_LOAD/LI_STORE consumer, stopping on calls
                 * or stores that overwrite a promoted-slot register used as base/index. */
                const LirInst *nx = NULL;
                LirVReg base_v = in->a;
                LirVReg idx_v = (ii > 0 && bb->insts.items[ii - 1].dst == in->b && v_sh_val[in->b] > 0)
                                    ? v_sh_src[in->b] : in->b;
                uint8_t base_r = (base_v && base_v <= f->nvregs) ? cx->vreg_reg[base_v] : 0;
                uint8_t idx_r = (idx_v && idx_v <= f->nvregs) ? cx->vreg_reg[idx_v] : 0;
                for (uint32_t jj = ii + 1; jj < bb->insts.len && jj <= ii + 24; jj++) {
                    const LirInst *cand = &bb->insts.items[jj];
                    if ((cand->op == LI_LOAD || cand->op == LI_STORE) && cand->a == in->dst) {
                        nx = cand;
                        break;
                    }
                    if (cand->op == LI_CALL || cand->op == LI_CALL_INDIRECT)
                        break;
                    if (cand->op == LI_STORE && cand->a && cx->vreg_slot_alias[cand->a] != UINT32_MAX) {
                        uint8_t sr = cx->slot_reg[cx->vreg_slot_alias[cand->a]];
                        if (sr && (sr == base_r || sr == idx_r)) break;
                    }
                    if (cand->dst && cand->dst <= f->nvregs && cx->vreg_reg[cand->dst]) {
                        uint8_t dr = cx->vreg_reg[cand->dst];
                        if (dr == base_r || dr == idx_r) break;
                    }
                }
                if (nx) {
                    if (v_is_imm[in->b]) {
                        uint32_t sc = arm64_lir_type_size(nx->ty);
                        uint64_t off = v_imm_val[in->b];
                        if ((off % sc) == 0 && (off / sc) < 4096) {
                            v_addr_kind[in->dst] = 1;
                            v_addr_base[in->dst] = in->a;
                            v_addr_off[in->dst] = (int32_t)off;
                        }
                    } else if ((nx->ty == LT_I8 && !v_is_const[in->b] && !v_sh_val[in->b]) ||
                               (nx->ty == LT_V128 && !v_is_const[in->b] &&
                                (ii == 0 || bb->insts.items[ii - 1].dst != in->b || !v_sh_val[in->b]))) {
                        v_addr_kind[in->dst] = 4;
                        v_addr_base[in->dst] = in->a;
                        v_addr_idx[in->dst] = in->b;
                        v_addr_off[in->dst] = 0; /* unscaled */
                    } else if (nx->ty != LT_V128 && ii > 0 && bb->insts.items[ii - 1].dst == in->b &&
                               v_sh_val[in->b] == lir_type_shift(nx->ty) && v_sh_val[in->b] > 0) {
                        v_addr_kind[in->dst] = 4;
                        v_addr_base[in->dst] = in->a;
                        v_addr_idx[in->dst] = v_sh_src[in->b];
                        v_addr_off[in->dst] = (int32_t)v_sh_val[in->b]; /* scaled */
                    }
                }
            }
            /* Detect LI_MUL(idx, pow2) / LI_SHL(idx, sh) immediately feeding LI_ADD(base, dst)
             * for single-instruction ARM64 `ADD Xd, Xbase, Xidx, LSL #sh`! */
            if (ii + 1 < bb->insts.len && (in->ty == LT_I64 || in->ty == LT_I32) && v_is_imm[in->b]) {
                uint32_t sh = 0;
                bool ok_sh = false;
                if (in->op == LI_MUL && is_pow2_shift(v_imm_val[in->b], &sh) && sh >= 1 && sh < (in->ty == LT_I64 ? 64u : 32u))
                    ok_sh = true;
                else if (in->op == LI_SHL && v_imm_val[in->b] >= 1 && v_imm_val[in->b] < (in->ty == LT_I64 ? 64u : 32u)) {
                    sh = (uint32_t)v_imm_val[in->b];
                    ok_sh = true;
                }
                if (ok_sh) {
                    const LirInst *nx = &bb->insts.items[ii + 1];
                    bool nx_sf = (nx->ty == LT_I64 || nx->ty == LT_PTR);
                    bool in_sf = (in->ty == LT_I64);
                    if (nx->op == LI_ADD && nx_sf == in_sf && nx->b == in->dst && nx->a != in->dst) {
                        v_sh_val[in->dst] = (uint8_t)sh;
                        v_sh_src[in->dst] = in->a;
                    }
                }
            }
        }
    }
    uint32_t *v_use_cnt = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_use_cnt);
    memset(v_use_cnt, 0, (f->nvregs + 1) * sizeof *v_use_cnt);
    LirVReg *v_dup_src = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_dup_src);
    bool *v_dup_needed = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_dup_needed);
    memset(v_dup_src, 0, (f->nvregs + 1) * sizeof *v_dup_src);
    memset(v_dup_needed, 0, (f->nvregs + 1) * sizeof *v_dup_needed);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_VDUP && in->dst && in->a && cx->vreg_freg[in->a]) {
                uint32_t fr = cx->vreg_freg[in->a] - 1u;
                if (in->src_ty == LT_F64 || fr < 16u)
                    v_dup_src[in->dst] = in->a;
            }
        }
    }
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            bool can_fold_dup = (in->op == LI_VFMUL || in->op == LI_VFMLA || in->op == LI_VFMLS);
            if (can_fold_dup && in->a && in->b && v_dup_src[in->a] && v_dup_src[in->b]) {
                v_dup_needed[in->a] = true;
                v_dup_needed[in->b] = true;
            }
            if (!can_fold_dup) {
                if (in->a && v_dup_src[in->a]) v_dup_needed[in->a] = true;
                if (in->b && v_dup_src[in->b]) v_dup_needed[in->b] = true;
            }
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && v_dup_src[av]) v_dup_needed[av] = true;
                }
            }
        }
    }
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->a) {
                v_use_cnt[in->a]++;
                uint32_t sh_a_tmp = 0;
                bool a_const_folded = (in->op == LI_CHECK_BOUNDS && v_is_imm[in->a] && !v_is_imm[in->b]) ||
                    (in->op == LI_ADD && v_is_imm[in->a] && !v_is_imm[in->b]) ||
                    (in->op == LI_SUB && v_is_imm[in->a] && v_imm_val[in->a] == 0) ||
                    (in->op == LI_ADD_OVF && (in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[in->a] && !v_is_imm[in->b]) ||
                    (in->op == LI_MUL && (in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[in->a] && !v_is_imm[in->b] &&
                     (is_pow2_shift(v_imm_val[in->a], &sh_a_tmp) ||
                      v_imm_val[in->a] == 3 || v_imm_val[in->a] == 5 || v_imm_val[in->a] == 7 ||
                      v_imm_val[in->a] == 9 || v_imm_val[in->a] == 10)) ||
                    (in->op == LI_SELECT && v_is_imm[in->a] &&
                     (v_imm_val[in->a] == 0 || (v_imm_val[in->a] == 1 && v_is_imm[in->b] && v_imm_val[in->b] == 0)));
                if (!a_const_folded) v_const_needed[in->a] = true;
                v_sh_needed[in->a] = true;
                bool a_folded = false;
                if ((in->op == LI_LOAD || in->op == LI_STORE) && cx->vreg_slot_alias[in->a] == UINT32_MAX) {
                    if (v_addr_kind[in->a] == 2) a_folded = true;
                    else if (v_addr_kind[in->a] == 3) {
                        uint32_t sc = arm64_lir_type_size(in->ty);
                        if (((uint32_t)v_addr_off[in->a] % sc) == 0 && ((uint32_t)v_addr_off[in->a] / sc) < 4096)
                            a_folded = true;
                    }
                    else if ((v_addr_kind[in->a] == 1 ||
                              (v_addr_kind[in->a] == 4 &&
                               (v_addr_off[in->a] == 0 ||
                                (in->ty != LT_V128 && lir_type_shift(in->ty) == (uint32_t)v_addr_off[in->a])))) &&
                             addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a],
                                                v_addr_kind[in->a] == 4 ? v_addr_idx[in->a] : 0)) a_folded = true;
                }
                if (!a_folded) v_addr_needed[in->a] = true;
            }
            if (in->b) {
                v_use_cnt[in->b]++;
                uint32_t sh_tmp = 0, and_tmp = 0;
                bool b_folded = ((in->op == LI_ADD || in->op == LI_SUB) && v_is_imm[in->b]) ||
                    ((in->op == LI_ADD_OVF || in->op == LI_SUB_OVF) && (in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[in->b]) ||
                    (in->op == LI_SUB_OVF && in->ty == LT_I8 && !in->cond && v_is_imm[in->b] && v_imm_val[in->b] <= 255) ||
                    ((in->op == LI_UDIV || in->op == LI_UREM) && (in->ty == LT_I32 || in->ty == LT_I64) && v_is_const[in->b] &&
                     (is_pow2_shift(v_imm_val[in->b], &sh_tmp) || (in->ty == LT_I64 && v_imm_val[in->b] >= 2 && v_imm_val[in->b] <= 0x7FFFFFFFFFFFFFFFULL))) ||
                    ((in->op == LI_SDIV || in->op == LI_SREM) && in->ty == LT_I64 && v_is_const[in->b] &&
                     v_imm_val[in->b] >= 2 && v_imm_val[in->b] <= 0x7FFFFFFFFFFFFFFFULL && (v_imm_val[in->b] & (v_imm_val[in->b] - 1u)) != 0) ||
                    (in->op == LI_MUL_OVF && (in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[in->b] && v_imm_val[in->b] == 2) ||
                    (in->op == LI_ICMP && v_is_imm[in->b] &&
                     (in->src_ty == LT_I32 || in->src_ty == LT_I64 || in->src_ty == LT_PTR ||
                      ((in->src_ty == LT_I8 || in->src_ty == LT_I16) &&
                       in->cond != LC_SLT && in->cond != LC_SLE && in->cond != LC_SGT && in->cond != LC_SGE))) ||
                    (in->op == LI_MUL && (in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[in->b] &&
                     (is_pow2_shift(v_imm_val[in->b], &sh_tmp) ||
                      v_imm_val[in->b] == 3 || v_imm_val[in->b] == 5 || v_imm_val[in->b] == 7 ||
                      v_imm_val[in->b] == 9 || v_imm_val[in->b] == 10)) ||
                    ((in->op == LI_SHL || in->op == LI_LSHR || in->op == LI_ASHR) && (in->ty == LT_I32 || in->ty == LT_I64) &&
                     v_is_imm[in->b] && v_imm_val[in->b] >= 1 && v_imm_val[in->b] < (in->ty == LT_I64 ? 64u : 32u)) ||
                    ((in->op == LI_ROL || in->op == LI_ROR) && (in->ty == LT_I32 || in->ty == LT_I64) && v_is_const[in->b]) ||
                    (in->op == LI_AND && (in->ty == LT_I32 || in->ty == LT_I64) && v_is_const[in->b] &&
                     enc_and_imm(in->ty == LT_I64, 0, 0, v_imm_val[in->b], &and_tmp)) ||
                    (in->op == LI_STORE && cx->vreg_slot_alias[in->a] == UINT32_MAX && v_is_imm[in->b] && v_imm_val[in->b] == 0) ||
                    (in->op == LI_STORE && cx->vreg_slot_alias[in->a] != UINT32_MAX && v_is_imm[in->b]) ||
                    (in->op == LI_CHECK_BOUNDS && v_is_imm[in->b]) ||
                    (in->op == LI_SELECT && v_is_imm[in->b] &&
                     (v_imm_val[in->b] == 0 || (v_imm_val[in->b] == 1 && v_is_imm[in->a] && v_imm_val[in->a] == 0)));
                if (!b_folded) v_const_needed[in->b] = true;
                v_addr_needed[in->b] = true;
                bool sh_folded = (in->op == LI_ADD && v_sh_val[in->b] && ii > 0 && bb->insts.items[ii - 1].dst == in->b);
                if (!sh_folded) v_sh_needed[in->b] = true;
            }
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av) {
                        v_use_cnt[av]++;
                        /* LI_V16_BINOP scalar byte constant uses MOVI V1.16B, #imm8 directly (no GPR needed). */
                        if (!(in->op == LI_V16_BINOP && in->src_ty != 0 && k == 0 &&
                              v_is_imm[av] && v_imm_val[av] <= 255))
                            v_const_needed[av] = true;
                        v_addr_needed[av] = true;
                        v_sh_needed[av] = true;
                    }
                }
            }
        }
        if (bb->term.val) { v_use_cnt[bb->term.val]++; v_const_needed[bb->term.val] = true; v_addr_needed[bb->term.val] = true; v_sh_needed[bb->term.val] = true; }
        if (bb->term.val2) { v_use_cnt[bb->term.val2]++; v_const_needed[bb->term.val2] = true; v_addr_needed[bb->term.val2] = true; v_sh_needed[bb->term.val2] = true; }
    }
    /* Multi-use 8-bit ADD/SUB: zero-extend once at definition instead of at every use.
     * Also propagate v_zext8 through 8-bit LI_AND when either operand is already 0..255. */
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if ((in->op == LI_ADD || in->op == LI_SUB) && in->ty == LT_I8 &&
                in->dst && v_use_cnt[in->dst] >= 2) {
                v_zext8[in->dst] = true;
            } else if (in->op == LI_AND && in->ty == LT_I8 && in->dst &&
                       ((in->a && v_zext8[in->a]) || (in->b && v_zext8[in->b]))) {
                v_zext8[in->dst] = true;
            }
        }
    }
    /* If a shifted index (v_sh_val) had another use and was materialized, don't fold it into v_addr_kind==4. */
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->dst && v_addr_kind[in->dst] == 4 && v_addr_idx[in->dst] != in->b && v_sh_needed[in->b])
                v_addr_needed[in->dst] = true;
        }
    }

    /* Fold single-use LI_NOT feeding LI_AND/LI_OR/LI_XOR in the same block into ARM64 bic/orn/eon. */
    LirVReg *v_not_src = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_not_src);
    bool *v_not_folded = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_not_folded);
    memset(v_not_src, 0, (f->nvregs + 1) * sizeof *v_not_src);
    memset(v_not_folded, 0, (f->nvregs + 1) * sizeof *v_not_folded);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op != LI_NOT || !in->dst || !in->a ||
                (in->ty != LT_I32 && in->ty != LT_I64) || v_use_cnt[in->dst] != 1)
                continue;
            uint8_t src_r = (in->a <= f->nvregs) ? cx->vreg_reg[in->a] : 0;
            for (uint32_t jj = ii + 1; jj < bb->insts.len && jj <= ii + 8; jj++) {
                const LirInst *cand = &bb->insts.items[jj];
                if ((cand->op == LI_AND || cand->op == LI_OR || cand->op == LI_XOR) &&
                    cand->ty == in->ty &&
                    (cand->a == in->dst || cand->b == in->dst) &&
                    !(cand->a == in->dst && cand->b == in->dst)) {
                    v_not_src[in->dst] = in->a;
                    v_not_folded[in->dst] = true;
                    break;
                }
                if (cand->op == LI_CALL || cand->op == LI_CALL_INDIRECT)
                    break;
                if (src_r) {
                    if (cand->op == LI_STORE && cand->a && cx->vreg_slot_alias[cand->a] != UINT32_MAX) {
                        if (cx->slot_reg[cx->vreg_slot_alias[cand->a]] == src_r) break;
                    }
                    if (cand->dst && cand->dst <= f->nvregs && cx->vreg_reg[cand->dst] == src_r)
                        break;
                }
            }
        }
    }

    /* Fuse single-use LI_VLSHR_I32(x, r) | LI_VSHL_I32(x, l) where r + l == 32
     * into NEON REV32.8H (for r == 16) or USHR.4S + SLI.4S. */
    bool *v_vror_skip = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_vror_skip);
    LirVReg *v_vror_src = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_vror_src);
    uint8_t *v_vror_r = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v_vror_r);
    memset(v_vror_skip, 0, (f->nvregs + 1) * sizeof *v_vror_skip);
    memset(v_vror_src, 0, (f->nvregs + 1) * sizeof *v_vror_src);
    memset(v_vror_r, 0, (f->nvregs + 1) * sizeof *v_vror_r);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii + 2 < bb->insts.len; ii++) {
            const LirInst *i0 = &bb->insts.items[ii];
            const LirInst *i1 = &bb->insts.items[ii + 1];
            const LirInst *i2 = &bb->insts.items[ii + 2];
            if (i2->op == LI_VOR && i2->dst && i0->dst && i1->dst &&
                v_use_cnt[i0->dst] == 1 && v_use_cnt[i1->dst] == 1 &&
                ((i2->a == i0->dst && i2->b == i1->dst) || (i2->a == i1->dst && i2->b == i0->dst)) &&
                i0->a == i1->a &&
                ((i0->op == LI_VLSHR_I32 && i1->op == LI_VSHL_I32 && i0->imm + i1->imm == 32) ||
                 (i0->op == LI_VSHL_I32 && i1->op == LI_VLSHR_I32 && i0->imm + i1->imm == 32))) {
                uint8_t r_amt = (uint8_t)(i0->op == LI_VLSHR_I32 ? i0->imm : i1->imm);
                v_vror_skip[i0->dst] = true;
                v_vror_skip[i1->dst] = true;
                v_vror_src[i2->dst] = i0->a;
                v_vror_r[i2->dst] = r_amt;
            }
        }
    }

    /* Check whether any unpromoted stack slot has its address taken (guards tail-call safety
     * so we never pop the frame while passing a pointer into our own stack frame). */
    bool has_stack_slot_addr = false;
    for (uint32_t bi = 0; bi < f->blocks.len && !has_stack_slot_addr; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if ((in->op == LI_SLOT_ADDR && in->slot < f->slots.len && !cx->slot_reg[in->slot]) ||
                in->op == LI_FRAME_ADDR) {
                has_stack_slot_addr = true;
                break;
            }
        }
    }

    /* Fast-path prologue shrink-wrapping:
     * If all params live in caller-saved GPRs (1..7) and a leaf prefix of blocks starting at bb0
     * uses zero callee-saved regs (x19..x28), zero stack slots, zero calls/traps, and exits via
     * LTERM_RET or a single slow_entry block, emit that prefix BEFORE the prologue with bare `ret`! */
    uint32_t nblks = f->blocks.len;
    bool *is_fast_pre = arena_alloc(&cx->c->arena, (nblks + 1) * sizeof *is_fast_pre);
    memset(is_fast_pre, 0, (nblks + 1) * sizeof *is_fast_pre);
    uint32_t slow_entry = UINT32_MAX;
    bool do_shrink_wrap = false;
    if (!cx->win_frame && (frame > 0 || nsaved > 0) && nblks >= 2) {
        bool params_caller_ok = !f->arm64_indirect_result && !f->arm64_hfas;
        uint32_t pg = 0, pf = 0, ps = (f->ret_ty != LT_VOID ? 1u : 0u);
        for (uint32_t pi = 0; pi < f->param_tys.len; pi++) {
            uint8_t pt = f->param_tys.items[pi];
            if (pt == LT_VOID) continue;
            if (pt == LT_F32 || pt == LT_F64) { params_caller_ok = false; break; }
            if (pg >= 8 || ps >= f->slots.len) { params_caller_ok = false; break; }
            uint8_t sr = cx->slot_reg[ps];
            if (sr < 1 || sr > 7) { params_caller_ok = false; break; }
            pg++; ps++;
        }
        (void)pf;
        /* Check if bb0 has any incoming edges. */
        bool bb0_pred = false;
        for (uint32_t bi = 0; bi < nblks; bi++) {
            const LirTerm *t = &f->blocks.items[bi].term;
            if ((t->kind == LTERM_JMP && t->target == 0) ||
                (t->kind == LTERM_BR && (t->target == 0 || t->other == 0))) {
                bb0_pred = true; break;
            }
        }
        if (params_caller_ok && !bb0_pred) {
            bool *blk_pure = arena_alloc(&cx->c->arena, (nblks + 1) * sizeof *blk_pure);
            for (uint32_t bi = 0; bi < nblks; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                bool pure = (bb->term.kind == LTERM_JMP || bb->term.kind == LTERM_BR || bb->term.kind == LTERM_RET);
                if (pure && bb->term.val) {
                    LirVReg tv = bb->term.val;
                    if (!v_is_const[tv] && cx->vreg_slot_alias[tv] == UINT32_MAX &&
                        (cx->vreg_reg[tv] == 0 || cx->vreg_reg[tv] >= 19 || cx->vreg_is_remat_fp[tv]))
                        pure = false;
                }
                if (pure && bb->term.val2) pure = false;
                for (uint32_t ii = 0; ii < bb->insts.len && pure; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    uint8_t op = in->op;
                    if (op == LI_CALL || op == LI_CALL_INDIRECT || op == LI_TRAP ||
                        op == LI_FRAME_ADDR || op == LI_CHECK_BOUNDS ||
                        op == LI_ADD_OVF || op == LI_SUB_OVF || op == LI_MUL_OVF ||
                        op == LI_SDIV || op == LI_UDIV || op == LI_SREM || op == LI_UREM ||
                        (op == LI_NEG && in->cond) || op == LI_MEMCPY || op == LI_MEMZERO ||
                        op == LI_V16_BINOP || op == LI_V16_ANY || op == LI_V16_ALL ||
                        op == LI_V16_BITMASK || op == LI_GET_RET1) {
                        pure = false; break;
                    }
                    if (op == LI_SLOT_ADDR && (in->slot >= f->slots.len || cx->slot_reg[in->slot] < 1 || cx->slot_reg[in->slot] > 8)) {
                        pure = false; break;
                    }
                    LirVReg vs[3] = { in->dst, in->a, in->b };
                    for (int k = 0; k < 3; k++) {
                        LirVReg v = vs[k];
                        if (!v) continue;
                        if (cx->vreg_slot_alias[v] != UINT32_MAX) {
                            uint8_t sr = cx->slot_reg[cx->vreg_slot_alias[v]];
                            if (sr < 1 || sr > 8) { pure = false; break; }
                        } else if (!v_is_const[v] || v_const_needed[v]) {
                            if (cx->vreg_is_remat_fp[v]) { pure = false; break; }
                            if (cx->vreg_reg[v] == 0 && !v_addr_kind[v]) { pure = false; break; }
                            if (cx->vreg_reg[v] >= 19) { pure = false; break; }
                        }
                    }
                    if (pure && op == LI_SELECT) {
                        for (uint32_t k = 0; k < in->nargs; k++) {
                            LirVReg av = f->call_args.items[in->first_arg + k];
                            if (av && cx->vreg_slot_alias[av] == UINT32_MAX &&
                                (cx->vreg_reg[av] == 0 || cx->vreg_reg[av] >= 19 || cx->vreg_is_remat_fp[av]))
                                pure = false;
                        }
                    }
                }
                blk_pure[bi] = pure;
            }
            if (blk_pure[0]) {
                uint32_t *fq = arena_alloc(&cx->c->arena, (nblks + 1) * sizeof *fq);
                uint32_t fh = 0, ft = 0;
                is_fast_pre[0] = true;
                fq[ft++] = 0;
                bool has_fast_ret = false;
                bool sw_ok = true;
                while (fh < ft && sw_ok) {
                    uint32_t cur = fq[fh++];
                    const LirTerm *t = &f->blocks.items[cur].term;
                    if (t->kind == LTERM_RET) { has_fast_ret = true; continue; }
                    uint32_t succs[2] = { UINT32_MAX, UINT32_MAX };
                    if (t->kind == LTERM_JMP && t->target < nblks) succs[0] = t->target;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nblks) succs[0] = t->target;
                        if (t->other < nblks && t->other != t->target) succs[1] = t->other;
                    }
                    for (int k = 0; k < 2; k++) {
                        uint32_t s = succs[k];
                        if (s == UINT32_MAX) continue;
                        if (blk_pure[s]) {
                            if (!is_fast_pre[s]) { is_fast_pre[s] = true; fq[ft++] = s; }
                        } else {
                            if (slow_entry == UINT32_MAX) slow_entry = s;
                            else if (slow_entry != s) sw_ok = false;
                        }
                    }
                }
                if (sw_ok && has_fast_ret && slow_entry != UINT32_MAX) {
                    /* Ensure no non-fast block jumps into is_fast_pre or slow_entry. */
                    for (uint32_t bi = 0; bi < nblks && sw_ok; bi++) {
                        if (is_fast_pre[bi]) continue;
                        const LirTerm *t = &f->blocks.items[bi].term;
                        uint32_t succs[2] = { UINT32_MAX, UINT32_MAX };
                        if (t->kind == LTERM_JMP && t->target < nblks) succs[0] = t->target;
                        else if (t->kind == LTERM_BR) {
                            if (t->target < nblks) succs[0] = t->target;
                            if (t->other < nblks) succs[1] = t->other;
                        }
                        for (int k = 0; k < 2; k++) {
                            uint32_t s = succs[k];
                            if (s != UINT32_MAX && (is_fast_pre[s] || s == slow_entry)) sw_ok = false;
                        }
                    }
                    if (sw_ok && cx->nsaved_fregs == 0) do_shrink_wrap = true;
                }
            }
        }
    }

    if (!do_shrink_wrap) {
        /* Windows keeps the saved register area above x29. The unwind
         * prologue ends at MOV x29,sp, so dynamic local allocations and
         * page probes in the body can always be undone through x29. */
        for (uint32_t k = 0; k < win_frame.count; ++k)
            emit_win_save(cx, win_frame.saves[k], false);
        /* Standard ARM64 frame pointer prologue. */
        emit32(cx, 0xA9BF7BFDu); /* STP x29, x30, [sp, #-16]! */
        emit32(cx, 0x910003FDu); /* MOV x29, sp */
        emit_sp_alloc(cx, frame);
        for (uint32_t k = 0; !cx->win_frame && k < nsaved; k += 2) {
            uint32_t r0 = saved_regs[k];
            int32_t off = -16 * (int32_t)(k / 2 + 1);
            if (k + 1 < nsaved) {
                uint32_t r1 = saved_regs[k + 1];
                int32_t imm7 = off / 8;
                emit32(cx, 0xA9000000u | (((uint32_t)imm7 & 0x7Fu) << 15) | (r1 << 10) | (29u << 5) | r0);
            } else {
                emit32(cx, 0xF8000000u | (((uint32_t)off & 0x1FFu) << 12) | (29u << 5) | r0); /* STUR */
            }
        }
        int32_t fsave_base = -16 * (int32_t)((nsaved + 1u) / 2u);
        for (uint32_t k = 0; !cx->win_frame && k < cx->nsaved_fregs; k += 2) {
            uint32_t f0 = cx->saved_fregs[k];
            int32_t off = fsave_base - 16 * (int32_t)(k / 2 + 1);
            if (k + 1 < cx->nsaved_fregs) {
                uint32_t f1 = cx->saved_fregs[k + 1];
                int32_t imm7 = off / 8;
                emit32(cx, 0x6D000000u | (((uint32_t)imm7 & 0x7Fu) << 15) | (f1 << 10) | (29u << 5) | f0); /* STP D0, D1 */
            } else {
                emit_fp_mem_stur(cx, true, f0, 29, off); /* STUR D0 */
            }
        }
        for (uint32_t s = 0; s < f->slots.len; s++) {
            if (cx->slot_base_reg[s])
                emit_fp_addr(cx, cx->slot_base_reg[s], f->slots.items[s].offset);
        }
    }

    /* Spill incoming AAPCS64 register & stack parameters (into promoted GPR/FP reg or stack slot). */
    uint32_t incoming_base = 16 * (1 + win_frame.count);
    uint32_t gpr_idx = 0, fp_idx = 0, stack_in_off = 0, param_slot = (f->ret_ty != LT_VOID ? 1u : 0u);
    for (uint32_t pi = 0; pi < f->param_tys.len; pi++) {
        uint8_t pt = f->param_tys.items[pi];
        if (pt == LT_VOID) continue;
        bool fp = pt == LT_F32 || pt == LT_F64;
        bool sret = pi == 0 && f->arm64_indirect_result;
        Arm64Hfa h = f->arm64_hfas ? (sret ? f->arm64_hfas->result : f->arm64_hfas->args[pi]) : (Arm64Hfa){0};
        if (h.count) {
            uint32_t slot = param_slot++;
            if (sret || fp_idx + h.count <= 8) {
                emit_fp_addr(cx, 9, hfa_offsets[pi]);
                if (!sret) {
                    emit_hfa_regs(cx, h, fp_idx, 9, false);
                    fp_idx += h.count;
                }
            } else {
                fp_idx = 8;
                uint32_t offset = arm64_hfa_stack(h, cx->tgt->pack_stack_args, &stack_in_off);
                emit_fp_addr(cx, 9, (int32_t)(incoming_base + offset));
            }
            if (cx->slot_reg[slot])
                emit32(cx, enc_orr(true, cx->slot_reg[slot], 31, 9));
            else if (f->slots.items[slot].offset) {
                emit_fp_addr(cx, 16, f->slots.items[slot].offset);
                emit_mem_store(cx, LT_PTR, 9, 16);
            }
            continue;
        }
        uint32_t reg = sret ? 8 : fp ? fp_idx++ : gpr_idx++;
        bool stacked = !sret && reg >= 8;
        uint32_t incoming_off = 0;
        if (stacked) {
            uint32_t sz = cx->tgt->pack_stack_args ? arm64_lir_type_size(pt) : 8u;
            stack_in_off = (stack_in_off + sz - 1) & ~(sz - 1);
            incoming_off = incoming_base + stack_in_off;
            stack_in_off += sz;
        }
        uint32_t slot = param_slot++;
        if (slot >= f->slots.len)
            continue;
        uint8_t sreg = cx->slot_reg[slot], sfreg = cx->slot_freg[slot];
        if (!sreg && !sfreg) {
            /* The allocator omits dead parameter slots. Offset zero holds
             * the caller's frame pointer, even for an unused stack argument. */
            if (!f->slots.items[slot].offset)
                continue;
            emit_fp_addr(cx, 16, f->slots.items[slot].offset);
        }
        if (stacked)
            emit_fp_addr(cx, 10, (int32_t)incoming_off);
        if (fp) {
            bool is_f64 = pt == LT_F64;
            if (stacked) {
                reg = sfreg ? sfreg - 1u : 0;
                emit_fp_mem_load_off(cx, is_f64, reg, 10, 0);
            }
            if (sfreg) {
                if (sfreg - 1u != reg) emit32(cx, enc_fmov_reg(is_f64, sfreg - 1u, reg));
            } else if (sreg) {
                emit32(cx, enc_fmov_from_fp(is_f64, sreg, reg));
            } else {
                emit_fp_mem_store_off(cx, is_f64, reg, 16, 0);
            }
        } else {
            if (stacked) {
                reg = sreg ? sreg : 9;
                emit_mem_load(cx, pt, reg, 10);
            }
            if (!sreg) emit_mem_store(cx, pt, reg, 16);
            else if (sreg != reg) emit32(cx, enc_orr(true, sreg, 31, reg));
        }
    }

    uint32_t *bb_off = arena_alloc(&cx->c->arena, (f->blocks.len + 1) * sizeof *bb_off);
    memset(bb_off, 0, (f->blocks.len + 1) * sizeof *bb_off);
    BranchFixVec fixes = { 0 };

    uint32_t *order = arena_alloc(&cx->c->arena, (nblks + 1) * sizeof *order);
    uint32_t nemit = lir_layout_blocks(&cx->c->arena, f, cx->loop_depth, order);

    TrapFixVec traps = {0};

    /* Identify stack slots exclusively used by LI_V16_* within a single basic block
     * (or defined in one pure block and read in one single-predecessor successor block
     * before any clobbering op, e.g. `if (any(m)) { bitmask(m) }`), so NEON masks stay
     * purely in v16..v31 with zero stack stores or reloads. */
    uint32_t *v16_pred_cnt = arena_alloc(&cx->c->arena, (f->blocks.len + 1) * sizeof *v16_pred_cnt);
    uint32_t *v16_single_pred = arena_alloc(&cx->c->arena, (f->blocks.len + 1) * sizeof *v16_single_pred);
    uint32_t *v16_bb_oi = arena_alloc(&cx->c->arena, (f->blocks.len + 1) * sizeof *v16_bb_oi);
    memset(v16_pred_cnt, 0, (f->blocks.len + 1) * sizeof *v16_pred_cnt);
    for (uint32_t bi = 0; bi <= f->blocks.len; bi++) { v16_single_pred[bi] = UINT32_MAX; v16_bb_oi[bi] = UINT32_MAX; }
    for (uint32_t oi = 0; oi < nemit; oi++) v16_bb_oi[order[oi]] = oi;
    for (uint32_t oi = 0; oi < nemit; oi++) {
        uint32_t bi = order[oi];
        const LirTerm *t = &f->blocks.items[bi].term;
        if (t->kind == LTERM_JMP && t->target < f->blocks.len) {
            v16_pred_cnt[t->target]++;
            v16_single_pred[t->target] = bi;
        } else if (t->kind == LTERM_BR) {
            if (t->target < f->blocks.len) { v16_pred_cnt[t->target]++; v16_single_pred[t->target] = bi; }
            if (t->other < f->blocks.len) { v16_pred_cnt[t->other]++; v16_single_pred[t->other] = bi; }
        }
    }
    bool *v16_slot_ok = arena_alloc(&cx->c->arena, (f->slots.len + 1) * sizeof *v16_slot_ok);
    uint32_t *v16_slot_bb = arena_alloc(&cx->c->arena, (f->slots.len + 1) * sizeof *v16_slot_bb);
    uint32_t *v16_slot_use_bb = arena_alloc(&cx->c->arena, (f->slots.len + 1) * sizeof *v16_slot_use_bb);
    uint8_t *v16_slot_q0 = arena_alloc(&cx->c->arena, (f->slots.len + 1) * sizeof *v16_slot_q0);
    uint8_t *v16_slot_q1 = arena_alloc(&cx->c->arena, (f->slots.len + 1) * sizeof *v16_slot_q1);
    uint8_t *v16_slot_nc = arena_alloc(&cx->c->arena, (f->slots.len + 1) * sizeof *v16_slot_nc);
    uint32_t *v16_vslot = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v16_vslot);
    bool *bb_v16_pure = arena_alloc(&cx->c->arena, (f->blocks.len + 1) * sizeof *bb_v16_pure);
    memset(v16_slot_ok, 1, (f->slots.len + 1) * sizeof *v16_slot_ok);
    memset(v16_slot_q0, 0, (f->slots.len + 1) * sizeof *v16_slot_q0);
    memset(v16_slot_q1, 0, (f->slots.len + 1) * sizeof *v16_slot_q1);
    memset(v16_slot_nc, 0, (f->slots.len + 1) * sizeof *v16_slot_nc);
    for (uint32_t s = 0; s <= f->slots.len; s++) { v16_slot_bb[s] = UINT32_MAX; v16_slot_use_bb[s] = UINT32_MAX; }
    for (uint32_t v = 0; v <= f->nvregs; v++) v16_vslot[v] = UINT32_MAX;
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        bool pure = true;
        uint32_t max_qregs = 0;
        LirVReg sim_qptr[16];
        uint32_t sim_nq = 0;
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < f->slots.len) {
                v16_vslot[in->dst] = in->slot;
            } else if (in->op == LI_SLOT_ADDR && in->slot < f->slots.len) {
                v16_slot_ok[in->slot] = false;
            } else if (in->op == LI_V16_BINOP) {
                uint32_t nc = (in->imm == 32) ? 2u : 1u;
                LirVReg qvs[3] = {
                    in->b,
                    (in->src_ty == 0 && in->nargs > 0) ? f->call_args.items[in->first_arg] : 0,
                    in->a,
                };
                for (int qk = 0; qk < 3; qk++) {
                    if (!qvs[qk]) continue;
                    bool hit = false;
                    for (uint32_t m = 0; m < sim_nq; m++) {
                        if (sim_qptr[m] == qvs[qk]) { hit = true; break; }
                    }
                    if (!hit) {
                        max_qregs += nc;
                        if (sim_nq < 16) sim_qptr[sim_nq++] = qvs[qk];
                        else max_qregs = 99;
                    }
                }
            } else if ((in->op == LI_STORE && cx->vreg_slot_alias[in->a] == UINT32_MAX) ||
                       in->op == LI_CALL || in->op == LI_CALL_INDIRECT ||
                       in->op == LI_MEMCPY || in->op == LI_MEMZERO) {
                pure = false;
            }
        }
        bb_v16_pure[bi] = (pure && max_qregs <= 16);
    }
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        bool seen_clobber = false;
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_V16_BINOP) {
                if (in->a && v16_vslot[in->a] != UINT32_MAX) {
                    uint32_t s = v16_vslot[in->a];
                    if (v16_slot_bb[s] == UINT32_MAX) v16_slot_bb[s] = bi;
                    else if (v16_slot_bb[s] != bi) v16_slot_ok[s] = false;
                }
                if (in->b && v16_vslot[in->b] != UINT32_MAX) {
                    uint32_t s = v16_vslot[in->b];
                    if (v16_slot_bb[s] != bi) v16_slot_ok[s] = false;
                }
                if (in->src_ty == 0 && in->nargs > 0) {
                    LirVReg av = f->call_args.items[in->first_arg];
                    if (av && v16_vslot[av] != UINT32_MAX && v16_slot_bb[v16_vslot[av]] != bi)
                        v16_slot_ok[v16_vslot[av]] = false;
                }
                seen_clobber = true;
                continue;
            }
            if (in->op == LI_V16_ANY || in->op == LI_V16_ALL || in->op == LI_V16_BITMASK) {
                if (in->a && v16_vslot[in->a] != UINT32_MAX) {
                    uint32_t s = v16_vslot[in->a];
                    if (v16_slot_bb[s] != bi) {
                        if (seen_clobber) v16_slot_ok[s] = false;
                        else if (v16_slot_use_bb[s] == UINT32_MAX) v16_slot_use_bb[s] = bi;
                        else if (v16_slot_use_bb[s] != bi) v16_slot_ok[s] = false;
                    }
                }
                continue;
            }
            if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT ||
                in->op == LI_MEMCPY || in->op == LI_MEMZERO)
                seen_clobber = true;
            if (in->a && v16_vslot[in->a] != UINT32_MAX) v16_slot_ok[v16_vslot[in->a]] = false;
            if (in->b && v16_vslot[in->b] != UINT32_MAX) v16_slot_ok[v16_vslot[in->b]] = false;
            if (lir_has_call_args(in->op) && in->op != LI_V16_BINOP) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && v16_vslot[av] != UINT32_MAX) v16_slot_ok[v16_vslot[av]] = false;
                }
            }
        }
        if (bb->term.val && v16_vslot[bb->term.val] != UINT32_MAX)
            v16_slot_ok[v16_vslot[bb->term.val]] = false;
    }
    for (uint32_t s = 0; s < f->slots.len; s++) {
        uint32_t db = v16_slot_bb[s], ub = v16_slot_use_bb[s];
        if (db == UINT32_MAX || !bb_v16_pure[db]) {
            v16_slot_ok[s] = false;
        } else if (ub != UINT32_MAX) {
            if (v16_pred_cnt[ub] != 1 || v16_single_pred[ub] != db ||
                v16_bb_oi[db] == UINT32_MAX || v16_bb_oi[ub] == UINT32_MAX ||
                v16_bb_oi[db] >= v16_bb_oi[ub]) {
                v16_slot_ok[s] = false;
            }
        }
    }
    /* Identify v16_slot_ok comparison masks whose ONLY consumers are LI_V16_BITMASK and
     * branch-only LI_V16_ANY/ALL, so we can keep raw 0x00/0xFF lanes (skipping USHR #7 & NEG). */
    bool *v16_raw_mask = arena_alloc(&cx->c->arena, (f->slots.len + 1) * sizeof *v16_raw_mask);
    for (uint32_t s = 0; s <= f->slots.len; s++) v16_raw_mask[s] = (s < f->slots.len) ? v16_slot_ok[s] : false;
    /* Fixed-point raw 0x00/0xFF NEON mask propagation:
     * Comparisons (cond >= 5) produce raw 0x00/0xFF masks; bitwise AND/OR/XOR (cond <= 2)
     * preserve 0x00/0xFF masks when both inputs are raw masks and output is only consumed by
     * raw-mask AND/OR/XOR, LI_V16_BITMASK, or branch-only LI_V16_ANY/ALL. */
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_V16_BINOP) {
                uint32_t ds = (in->a && v16_vslot[in->a] != UINT32_MAX) ? v16_vslot[in->a] : UINT32_MAX;
                uint32_t bs = (in->b && v16_vslot[in->b] != UINT32_MAX) ? v16_vslot[in->b] : UINT32_MAX;
                uint32_t cs = (in->src_ty == 0 && in->nargs > 0 && f->call_args.items[in->first_arg] &&
                               v16_vslot[f->call_args.items[in->first_arg]] != UINT32_MAX)
                              ? v16_vslot[f->call_args.items[in->first_arg]] : UINT32_MAX;
                if (in->cond == 3 || in->cond == 4) { /* ADD / SUB: neither dst nor inputs can be raw masks */
                    if (ds != UINT32_MAX) v16_raw_mask[ds] = false;
                    if (bs != UINT32_MAX) v16_raw_mask[bs] = false;
                    if (cs != UINT32_MAX) v16_raw_mask[cs] = false;
                } else if (in->cond >= 5) { /* CMP: inputs cannot be raw masks; dst can */
                    if (bs != UINT32_MAX) v16_raw_mask[bs] = false;
                    if (cs != UINT32_MAX) v16_raw_mask[cs] = false;
                } else if (in->src_ty != 0) { /* scalar-broadcast AND/OR/XOR: not raw mask */
                    if (ds != UINT32_MAX) v16_raw_mask[ds] = false;
                    if (bs != UINT32_MAX) v16_raw_mask[bs] = false;
                }
            } else if (in->op == LI_V16_ANY || in->op == LI_V16_ALL) {
                if (in->a && v16_vslot[in->a] != UINT32_MAX) {
                    if (!(v_use_cnt[in->dst] == 1 && bb->term.kind == LTERM_BR && bb->term.val == in->dst))
                        v16_raw_mask[v16_vslot[in->a]] = false;
                }
            }
        }
    }
    for (int iter = 0; iter < 6; iter++) {
        bool ch = false;
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op != LI_V16_BINOP || in->cond > 2 || in->src_ty != 0) continue;
                uint32_t ds = (in->a && v16_vslot[in->a] != UINT32_MAX) ? v16_vslot[in->a] : UINT32_MAX;
                uint32_t bs = (in->b && v16_vslot[in->b] != UINT32_MAX) ? v16_vslot[in->b] : UINT32_MAX;
                uint32_t cs = (in->nargs > 0 && f->call_args.items[in->first_arg] &&
                               v16_vslot[f->call_args.items[in->first_arg]] != UINT32_MAX)
                              ? v16_vslot[f->call_args.items[in->first_arg]] : UINT32_MAX;
                bool d_raw = (ds != UINT32_MAX && v16_raw_mask[ds]);
                bool b_raw = (bs != UINT32_MAX && v16_raw_mask[bs]);
                bool c_raw = (cs != UINT32_MAX && v16_raw_mask[cs]);
                if (d_raw && (!b_raw || !c_raw)) {
                    v16_raw_mask[ds] = false; ch = true;
                } else if (!d_raw) {
                    if (b_raw) { v16_raw_mask[bs] = false; ch = true; }
                    if (c_raw) { v16_raw_mask[cs] = false; ch = true; }
                }
            }
        }
        if (!ch) break;
    }

    /* Hoist loop-invariant scalar NEON broadcasts (`DUP Vd.16B, Ws`) into caller-saved v3..v7
     * for pure integer/SIMD leaf functions (no calls, no FP ops) when a single-write promoted
     * scalar slot feeds LI_V16_BINOP's scalar operand. */
    uint8_t *v16_dup_vreg = NULL;
    uint32_t *v16_vreg_src_slot = NULL;
    {
        bool leaf_no_fp = true;
        bool has_v16_scalar = false;
        for (uint32_t bi = 0; bi < f->blocks.len && leaf_no_fp; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT ||
                    in->ty == LT_F32 || in->ty == LT_F64 ||
                    in->src_ty == LT_F32 || in->src_ty == LT_F64) {
                    leaf_no_fp = false; break;
                }
                if (in->op == LI_V16_BINOP && in->src_ty != 0) has_v16_scalar = true;
            }
        }
        if (leaf_no_fp && has_v16_scalar) {
            v16_dup_vreg = arena_alloc(&cx->c->arena, (f->slots.len + 1) * sizeof *v16_dup_vreg);
            memset(v16_dup_vreg, 0, (f->slots.len + 1) * sizeof *v16_dup_vreg);
            v16_vreg_src_slot = arena_alloc(&cx->c->arena, (f->nvregs + 1) * sizeof *v16_vreg_src_slot);
            for (uint32_t v = 0; v <= f->nvregs; v++) v16_vreg_src_slot[v] = UINT32_MAX;
            uint32_t *s_wr = arena_alloc(&cx->c->arena, (f->slots.len + 1) * sizeof *s_wr);
            memset(s_wr, 0, (f->slots.len + 1) * sizeof *s_wr);
            for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_STORE && in->a && cx->vreg_slot_alias[in->a] != UINT32_MAX)
                        s_wr[cx->vreg_slot_alias[in->a]]++;
                    if (in->op == LI_LOAD && in->dst && in->a && cx->vreg_slot_alias[in->a] != UINT32_MAX)
                        v16_vreg_src_slot[in->dst] = cx->vreg_slot_alias[in->a];
                }
            }
            uint8_t next_dv = 3;
            for (uint32_t bi = 0; bi < f->blocks.len && next_dv <= 7; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len && next_dv <= 7; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_V16_BINOP && in->src_ty != 0 && in->nargs > 0) {
                        LirVReg av = f->call_args.items[in->first_arg];
                        uint32_t s = (av && av <= f->nvregs) ? v16_vreg_src_slot[av] : UINT32_MAX;
                        if (s != UINT32_MAX && cx->slot_reg[s] && s_wr[s] == 1 && !v16_dup_vreg[s])
                            v16_dup_vreg[s] = next_dv++;
                    }
                }
            }
        }
    }

    typedef struct QCacheEnt { LirVReg ptr; uint8_t q0, q1, nchunks; } QCacheEnt;
    QCacheEnt qcache[16];
    uint32_t nqcache = 0;
    uint8_t qnext = 16;

    uint32_t last_dbg_file = 0, last_dbg_line = 0, last_dbg_col = 0;
    for (uint32_t oi = 0; oi < nemit; oi++) {
        uint32_t bi = order[oi];
        uint32_t next_bb = (oi + 1 < nemit) ? order[oi + 1] : UINT32_MAX;
        if (!cx->c->opt_debug && cx->loop_headers[bi] && (cur_off(cx) & 7u))
            emit32(cx, 0xD503201Fu); /* NOP before the backedge destination. */
        bb_off[bi] = cur_off(cx);
        if (do_shrink_wrap && bi == slow_entry) {
            /* Emit deferred ARM64 frame pointer prologue at slow_entry! */
            emit32(cx, 0xA9BF7BFDu); /* STP x29, x30, [sp, #-16]! */
            emit32(cx, 0x910003FDu); /* MOV x29, sp */
            emit_sp_alloc(cx, frame);
            for (uint32_t k = 0; k < nsaved; k += 2) {
                uint32_t r0 = saved_regs[k];
                int32_t off = -16 * (int32_t)(k / 2 + 1);
                if (k + 1 < nsaved) {
                    uint32_t r1 = saved_regs[k + 1];
                    int32_t imm7 = off / 8;
                    emit32(cx, 0xA9000000u | (((uint32_t)imm7 & 0x7Fu) << 15) | (r1 << 10) | (29u << 5) | r0);
                } else {
                    emit32(cx, 0xF8000000u | (((uint32_t)off & 0x1FFu) << 12) | (29u << 5) | r0); /* STUR */
                }
            }
            for (uint32_t s = 0; s < f->slots.len; s++) {
                if (cx->slot_base_reg[s])
                    emit_fp_addr(cx, cx->slot_base_reg[s], f->slots.items[s].offset);
            }
        }
        const LirBlock *bb = &f->blocks.items[bi];
        nqcache = 0; qnext = 16;

        /* Check if last instruction is LI_ICMP directly feeding LTERM_BR (compare-and-branch fusion),
         * and whether the preceding single-use LI_AND with bitmask immediate fuses into TST + B.EQ/B.NE. */
        bool fused_cmp_br = false;
        bool fused_tst_br = false;
        bool reuse_cmp_flags = false;
        uint8_t reuse_cmp_cond = 0;
        uint32_t tst_idx = UINT32_MAX;
        if (bb->term.kind == LTERM_BR && bb->insts.len > 0) {
            const LirInst *last = &bb->insts.items[bb->insts.len - 1];
            if (last->op == LI_ICMP && last->dst == bb->term.val) {
                fused_cmp_br = true;
                if (bb->insts.len >= 2 && (last->cond == LC_EQ || last->cond == LC_NE) &&
                    v_is_imm[last->b] && v_imm_val[last->b] == 0) {
                    int32_t pi = (int32_t)bb->insts.len - 2;
                    while (pi >= 0 && bb->insts.items[pi].op == LI_CONST &&
                           !v_const_needed[bb->insts.items[pi].dst]) pi--;
                    if (pi >= 0) {
                        const LirInst *prev = &bb->insts.items[pi];
                        uint32_t tst_tmp = 0;
                        if (prev->op == LI_AND && prev->dst == last->a && prev->ty == last->src_ty &&
                            (prev->ty == LT_I32 || prev->ty == LT_I64) && v_use_cnt[prev->dst] == 1 &&
                            v_is_const[prev->b] &&
                            enc_and_imm(prev->ty == LT_I64, 31, 0, v_imm_val[prev->b], &tst_tmp)) {
                            fused_tst_br = true;
                            tst_idx = (uint32_t)pi;
                        }
                    }
                }
            } else if (last->op == LI_STORE && last->ty == LT_I8 && last->b == bb->term.val &&
                       last->a && cx->vreg_slot_alias[last->a] != UINT32_MAX &&
                       cx->slot_reg[cx->vreg_slot_alias[last->a]] != 0 &&
                       !(v16_dup_vreg && v16_dup_vreg[cx->vreg_slot_alias[last->a]])) {
                /* Multi-use `v = LI_ICMP; store promoted_slot = v; br v`: CSET and register MOV
                 * do not modify NZCV flags, so LTERM_BR can branch directly with B.cond! */
                int32_t pi = (int32_t)bb->insts.len - 2;
                if (pi >= 0 && bb->insts.items[pi].op == LI_SLOT_ADDR &&
                    bb->insts.items[pi].dst == last->a) pi--;
                if (pi >= 0 && bb->insts.items[pi].op == LI_ICMP &&
                    bb->insts.items[pi].dst == bb->term.val) {
                    reuse_cmp_flags = true;
                    reuse_cmp_cond = bb->insts.items[pi].cond;
                }
            }
        }
        uint32_t emit_len = fused_tst_br ? tst_idx : (fused_cmp_br ? bb->insts.len - 1 : bb->insts.len);
        bool did_tail_call = false;
        LirVReg sel_fused_v = 0;
        uint32_t sel_fused_cond = 0;
        uint32_t sched_start = cur_off(cx);
        uint32_t sched_relocs = cx->obj->relocs.len;
        uint32_t sched_fixes = fixes.len;
        uint32_t sched_traps = traps.len;

        for (uint32_t ii = 0; ii < emit_len; ii++) {
            uint32_t inst_start_off = cur_off(cx);
            const LirInst *in = &bb->insts.items[ii];
            if (in->file_id && (in->file_id != last_dbg_file || in->line != last_dbg_line || in->col != last_dbg_col)) {
                vec_push(&cx->c->arena, &cx->obj->debug_lines, ((NativeLineEntry){
                    .pc_off = cur_off(cx), .file_id = in->file_id, .line = in->line, .col = in->col,
                }));
                last_dbg_file = in->file_id;
                last_dbg_line = in->line;
                last_dbg_col = in->col;
            }
            bool sf = (in->ty == LT_I64 || in->ty == LT_PTR);
            /* General nested-select critical-path shortening via ARM64 CCMP:
             *   i0: c_in  = icmp(A, B, cc_in)
             *   i1: inner = select(c_in, A, B)  [or select(c_in, B, A)]
             *   i2: c_out = icmp(P, Q, cc_out)
             *   i3: dst   = select(c_out, X, inner) [or select(c_out, inner, X)]
             * Lowered as: cmp P, Q; csel x11, X, B, cc_x; ccmp A, B, #false(cc_in), !cc_x; csel dst, A, x11, cc_in.
             * Reduces the latency chain through A from 3 cycles (cmp->csel->csel) to 2 cycles (ccmp->csel). */
            if (!sel_fused_v && in->op == LI_ICMP &&
                (in->src_ty == LT_I32 || in->src_ty == LT_I64) &&
                in->dst && v_use_cnt[in->dst] == 1 && !v_is_imm[in->a] && !v_is_imm[in->b]) {
                uint32_t k1 = ii + 1;
                while (k1 < emit_len &&
                       ((bb->insts.items[k1].op == LI_SLOT_ADDR && v_use_cnt[bb->insts.items[k1].dst] == 0) ||
                        (bb->insts.items[k1].op == LI_CONST && v_is_const[bb->insts.items[k1].dst] && !v_const_needed[bb->insts.items[k1].dst])))
                    k1++;
                uint32_t k2 = k1 + 1;
                while (k2 < emit_len &&
                       ((bb->insts.items[k2].op == LI_SLOT_ADDR && v_use_cnt[bb->insts.items[k2].dst] == 0) ||
                        (bb->insts.items[k2].op == LI_CONST && v_is_const[bb->insts.items[k2].dst] && !v_const_needed[bb->insts.items[k2].dst])))
                    k2++;
                uint32_t k3 = k2 + 1;
                while (k3 < emit_len &&
                       ((bb->insts.items[k3].op == LI_SLOT_ADDR && v_use_cnt[bb->insts.items[k3].dst] == 0) ||
                        (bb->insts.items[k3].op == LI_CONST && v_is_const[bb->insts.items[k3].dst] && !v_const_needed[bb->insts.items[k3].dst])))
                    k3++;
                if (k3 < emit_len) {
                    const LirInst *i1 = &bb->insts.items[k1];
                    const LirInst *i2 = &bb->insts.items[k2];
                    const LirInst *i3 = &bb->insts.items[k3];
                    bool i1_direct = (i1->a == in->a && i1->b == in->b);
                    bool i1_swapped = (i1->a == in->b && i1->b == in->a);
                    bool i3_b_inner = (i3->b == i1->dst && i3->a != i1->dst);
                    bool i3_a_inner = (i3->a == i1->dst && i3->b != i1->dst);
                    LirVReg x_reg = i3_b_inner ? i3->a : i3->b;
                    if (i1->op == LI_SELECT && i1->ty == in->src_ty && i1->nargs == 1 &&
                        f->call_args.items[i1->first_arg] == in->dst &&
                        (i1_direct || i1_swapped) && i1->dst && v_use_cnt[i1->dst] == 1 &&
                        i2->op == LI_ICMP &&
                        (i2->src_ty == LT_I8 || i2->src_ty == LT_I16 || i2->src_ty == LT_I32 ||
                         i2->src_ty == LT_I64 || i2->src_ty == LT_PTR) &&
                        i2->dst && v_use_cnt[i2->dst] == 1 &&
                        i2->a != i1->dst && i2->b != i1->dst &&
                        i3->op == LI_SELECT && i3->ty == i1->ty && i3->nargs == 1 &&
                        f->call_args.items[i3->first_arg] == i2->dst &&
                        (i3_b_inner || i3_a_inner) && !v_is_imm[x_reg]) {
                        bool sf_in = (in->src_ty == LT_I64);
                        bool sf_out = (i2->src_ty == LT_I64 || i2->src_ty == LT_PTR);
                        bool sgn_out = (i2->cond == LC_SLT || i2->cond == LC_SLE ||
                                        i2->cond == LC_SGT || i2->cond == LC_SGE);
                        uint32_t cc_in = lir_cond_to_arm64(in->cond) ^ (i1_swapped ? 1u : 0u);
                        uint32_t cc_x = lir_cond_to_arm64(i2->cond) ^ (i3_a_inner ? 1u : 0u);
                        uint32_t rp = vreg_in(cx, 9, i2->a);
                        if ((i2->src_ty == LT_I32 || i2->src_ty == LT_I64 || i2->src_ty == LT_PTR) && v_is_imm[i2->b]) {
                            emit32(cx, enc_subs_imm(sf_out, 31, rp, (uint32_t)v_imm_val[i2->b]));
                        } else if ((i2->src_ty == LT_I8 || i2->src_ty == LT_I16) && !sgn_out && v_is_imm[i2->b]) {
                            if (!(i2->src_ty == LT_I8 && v_zext8[i2->a])) {
                                emit_ext(cx, 9, rp, i2->src_ty, false);
                                rp = 9;
                            }
                            uint32_t imm = (uint32_t)(v_imm_val[i2->b] & (i2->src_ty == LT_I8 ? 0xFFu : 0xFFFFu));
                            emit32(cx, enc_subs_imm(false, 31, rp, imm));
                        } else {
                            uint32_t rq = vreg_in(cx, 10, i2->b);
                            if (i2->src_ty == LT_I8 || i2->src_ty == LT_I16) {
                                if (!(!sgn_out && i2->src_ty == LT_I8 && v_zext8[i2->a])) {
                                    emit_ext(cx, 9, rp, i2->src_ty, sgn_out);
                                    rp = 9;
                                }
                                if (!(!sgn_out && i2->src_ty == LT_I8 && v_zext8[i2->b])) {
                                    emit_ext(cx, 10, rq, i2->src_ty, sgn_out);
                                    rq = 10;
                                }
                            }
                            emit32(cx, enc_subs_reg(sf_out, 31, rp, rq));
                        }
                        uint32_t rx = vreg_in(cx, 9, x_reg);
                        uint32_t rb = vreg_in(cx, 10, in->b);
                        emit32(cx, enc_csel(sf_in, 11, rx, rb, cc_x));
                        uint32_t ra = vreg_in(cx, 9, in->a);
                        uint32_t rb2 = vreg_in(cx, 10, in->b);
                        emit32(cx, enc_ccmp_reg(sf_in, ra, rb2, arm64_nzcv_false(cc_in), cc_x ^ 1u));
                        uint32_t rd = vreg_dst(cx, 9, i3->dst);
                        emit32(cx, enc_csel(sf_in, rd, ra, 11, cc_in));
                        vreg_commit(cx, rd, i3->dst);
                        ii = k3;
                        continue;
                    }
                }
            }
            switch (in->op) {
            case LI_CONST: {
                if (v_is_const[in->dst] && !v_const_needed[in->dst])
                    break;
                if (in->ty == LT_F32 || in->ty == LT_F64) {
                    bool is_f64 = (in->ty == LT_F64);
                    uint32_t fd = fp_dst(cx, 0, in->dst);
                    if (in->imm == 0) {
                        emit32(cx, enc_fmov_to_fp(is_f64, fd, 31));
                    } else {
                        emit_mov_imm64(cx, 9, in->imm);
                        emit32(cx, enc_fmov_to_fp(is_f64, fd, 9));
                    }
                    fp_commit(cx, fd, in->dst, is_f64);
                    break;
                }
                if (cx->vreg_is_remat_const[in->dst])
                    break;
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                emit_mov_imm64(cx, rd, in->imm);
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_RODATA_ADDR:
            case LI_DATA_ADDR:
            case LI_SYM_ADDR: {
                bool is_ro = (in->op == LI_RODATA_ADDR);
                bool is_da = (in->op == LI_DATA_ADDR);
                const char *sym = (in->op == LI_SYM_ADDR) ? in->callee : NULL;
                bool use_got = (in->op == LI_SYM_ADDR) && cx->tgt && cx->tgt->use_got_for_ext &&
                               !is_defined_func(cx, sym);
                if (use_got) {
                    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
                        .offset = cur_off(cx), .kind = NREL_ARM64_GOT_PAGE21,
                        .symbol = sym, .addend = 0, .is_rodata = false, .is_data = false,
                    }));
                    emit32(cx, 0x90000009u); /* ADRP x9, sym@GOTPAGE */
                    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
                        .offset = cur_off(cx), .kind = NREL_ARM64_GOT_PAGEOFF12,
                        .symbol = sym, .addend = 0, .is_rodata = false, .is_data = false,
                    }));
                    emit32(cx, 0xF9400129u); /* LDR x9, [x9, sym@GOTPAGEOFF] */
                } else {
                    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
                        .offset = cur_off(cx), .kind = NREL_ARM64_PAGE21,
                        .symbol = sym, .addend = 0, .is_rodata = is_ro, .is_data = is_da,
                    }));
                    emit32(cx, 0x90000009u); /* ADRP x9, sym@PAGE */
                    vec_push(&cx->c->arena, &cx->obj->relocs, ((NativeReloc){
                        .offset = cur_off(cx), .kind = NREL_ARM64_PAGEOFF12,
                        .symbol = sym, .addend = 0, .is_rodata = is_ro, .is_data = is_da,
                    }));
                    emit32(cx, 0x91000129u); /* ADD x9, x9, sym@PAGEOFF */
                }
                if (in->imm > 0) {
                    if (in->imm < 4096) {
                        emit32(cx, enc_add_imm(true, 9, 9, (uint32_t)in->imm));
                    } else {
                        emit_mov_imm64(cx, 10, in->imm);
                        emit32(cx, enc_add_reg(true, 9, 9, 10));
                    }
                }
                emit_store_vreg(cx, 9, in->dst);
                break;
            }
            case LI_FRAME_ADDR:
                emit_store_vreg(cx, 29, in->dst);
                break;
            case LI_SLOT_ADDR:
                if (cx->vreg_slot_alias[in->dst] != UINT32_MAX)
                    break;
                if (in->imm == 0 && in->slot < f->slots.len && cx->slot_base_reg[in->slot])
                    break;
                if (cx->vreg_is_remat_fp[in->dst])
                    break;
                if (in->imm == 0 && in->slot < f->slots.len && v16_slot_ok[in->slot])
                    break;
                if ((v_addr_kind[in->dst] == 2 || v_addr_kind[in->dst] == 3) && !v_addr_needed[in->dst])
                    break;
                {
                    uint32_t rd = vreg_dst(cx, 9, in->dst);
                    emit_fp_addr(cx, rd, f->slots.items[in->slot].offset + (int32_t)in->imm);
                    vreg_commit(cx, rd, in->dst);
                }
                break;
            case LI_LOAD:
                if (in->ty == LT_V128) {
                    if (cx->vreg_slot_alias[in->a] != UINT32_MAX && cx->slot_freg[cx->vreg_slot_alias[in->a]]) {
                        uint32_t sf = cx->slot_freg[cx->vreg_slot_alias[in->a]] - 1u;
                        v128_commit(cx, sf, in->dst);
                        break;
                    }
                    /* Pair consecutive adjacent LT_V128 loads into a single ARM64 `LDP Qt1, Qt2, [Xn, #off]`!
                     * Skip folded LI_CONST / LI_ADD address-calc instructions between the two loads. */
                    if (cx->vreg_freg && cx->vreg_freg[in->dst]) {
                        LirVReg b1 = 0; int32_t o1 = 0; bool ok1 = false;
                        if (v_addr_kind[in->a] == 1 && !v_addr_needed[in->a] &&
                            addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], 0)) {
                            b1 = v_addr_base[in->a]; o1 = v_addr_off[in->a]; ok1 = true;
                        } else if (v_addr_kind[in->a] == 0 && cx->vreg_reg[in->a]) {
                            b1 = in->a; o1 = 0; ok1 = true;
                        }
                        if (ok1 && cx->vreg_reg[b1]) {
                            uint32_t jj = ii + 1;
                            while (jj < bb->insts.len) {
                                const LirInst *sk = &bb->insts.items[jj];
                                if ((sk->op == LI_CONST && sk->dst && v_is_const[sk->dst] && !v_const_needed[sk->dst]) ||
                                    (sk->op == LI_ADD && sk->dst && v_addr_kind[sk->dst] == 1 && !v_addr_needed[sk->dst])) {
                                    jj++;
                                } else break;
                            }
                            if (jj < bb->insts.len) {
                                const LirInst *nx = &bb->insts.items[jj];
                                if (nx->op == LI_LOAD && nx->ty == LT_V128 && nx->dst &&
                                    cx->vreg_freg[nx->dst] && cx->vreg_freg[nx->dst] != cx->vreg_freg[in->dst] &&
                                    cx->vreg_slot_alias[nx->a] == UINT32_MAX) {
                                    LirVReg b2 = 0; int32_t o2 = 0; bool ok2 = false;
                                    if (v_addr_kind[nx->a] == 1 && !v_addr_needed[nx->a] &&
                                        addr_def_is_recent(cx, bb, jj, nx->a, v_addr_base[nx->a], 0)) {
                                        b2 = v_addr_base[nx->a]; o2 = v_addr_off[nx->a]; ok2 = true;
                                    } else if (v_addr_kind[nx->a] == 0 && cx->vreg_reg[nx->a]) {
                                        b2 = nx->a; o2 = 0; ok2 = true;
                                    }
                                    if (ok2 && b2 == b1 && (o2 == o1 + 16 || o1 == o2 + 16)) {
                                        int32_t omin = o1 < o2 ? o1 : o2;
                                        if (omin >= 0 && (omin & 15) == 0 && omin <= 1008) {
                                            uint32_t qlo = (o1 < o2 ? cx->vreg_freg[in->dst] : cx->vreg_freg[nx->dst]) - 1u;
                                            uint32_t qhi = (o1 < o2 ? cx->vreg_freg[nx->dst] : cx->vreg_freg[in->dst]) - 1u;
                                            uint32_t rb = cx->vreg_reg[b1];
                                            /* LDP Qlo, Qhi, [Xb, #omin] */
                                            emit32(cx, 0xAD400000u | (((uint32_t)omin / 16u) << 15) | (qhi << 10) | (rb << 5) | qlo);
                                            ii = jj;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    uint32_t qd = v128_dst(cx, 0, in->dst);
                    if (v_addr_kind[in->a] == 2) {
                        emit_q_ldur(cx, qd, 29, v_addr_off[in->a]);
                    } else if (v_addr_kind[in->a] == 3 &&
                               ((uint32_t)v_addr_off[in->a] % 16u) == 0 &&
                               ((uint32_t)v_addr_off[in->a] / 16u) < 4096) {
                        emit_q_load_off(cx, qd, 31, (uint32_t)v_addr_off[in->a]);
                    } else if (v_addr_kind[in->a] == 1 && !v_addr_needed[in->a] &&
                               addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], 0)) {
                        uint32_t rb = vreg_in(cx, 9, v_addr_base[in->a]);
                        emit_q_load_off(cx, qd, rb, (uint32_t)v_addr_off[in->a]);
                    } else if (v_addr_kind[in->a] == 4 && !v_addr_needed[in->a] &&
                               addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], v_addr_idx[in->a])) {
                        uint32_t rb = vreg_in(cx, 9, v_addr_base[in->a]);
                        uint32_t ri = vreg_in(cx, 11, v_addr_idx[in->a]);
                        emit_q_load_idx(cx, qd, rb, ri);
                    } else {
                        uint32_t ra = vreg_in(cx, 9, in->a);
                        emit_q_load_off(cx, qd, ra, 0);
                    }
                    v128_commit(cx, qd, in->dst);
                    break;
                }
                if (in->ty == LT_F32 || in->ty == LT_F64) {
                    bool is_f64 = (in->ty == LT_F64);
                    if (cx->vreg_slot_alias[in->a] != UINT32_MAX && cx->slot_freg[cx->vreg_slot_alias[in->a]]) {
                        uint32_t sf = cx->slot_freg[cx->vreg_slot_alias[in->a]] - 1u;
                        fp_commit(cx, sf, in->dst, is_f64);
                    } else if (cx->vreg_slot_alias[in->a] != UINT32_MAX) {
                        uint8_t sr = cx->slot_reg[cx->vreg_slot_alias[in->a]];
                        uint32_t fd = fp_dst(cx, 0, in->dst);
                        emit32(cx, enc_fmov_to_fp(is_f64, fd, sr));
                        fp_commit(cx, fd, in->dst, is_f64);
                    } else if (v_addr_kind[in->a] == 2) {
                        uint32_t fd = fp_dst(cx, 0, in->dst);
                        emit_fp_mem_ldur(cx, is_f64, fd, 29, v_addr_off[in->a]);
                        fp_commit(cx, fd, in->dst, is_f64);
                    } else if (v_addr_kind[in->a] == 3 &&
                               ((uint32_t)v_addr_off[in->a] % arm64_lir_type_size(in->ty)) == 0 &&
                               ((uint32_t)v_addr_off[in->a] / arm64_lir_type_size(in->ty)) < 4096) {
                        uint32_t fd = fp_dst(cx, 0, in->dst);
                        emit_fp_mem_load_off(cx, is_f64, fd, 31, (uint32_t)v_addr_off[in->a]);
                        fp_commit(cx, fd, in->dst, is_f64);
                    } else if (v_addr_kind[in->a] == 1 && !v_addr_needed[in->a] &&
                               addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], 0)) {
                        uint32_t rb = vreg_in(cx, 9, v_addr_base[in->a]);
                        uint32_t fd = fp_dst(cx, 0, in->dst);
                        emit_fp_mem_load_off(cx, is_f64, fd, rb, (uint32_t)v_addr_off[in->a]);
                        fp_commit(cx, fd, in->dst, is_f64);
                    } else if (v_addr_kind[in->a] == 4 && !v_addr_needed[in->a] &&
                               addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], v_addr_idx[in->a])) {
                        uint32_t rb = vreg_in(cx, 9, v_addr_base[in->a]);
                        uint32_t ri = vreg_in(cx, 11, v_addr_idx[in->a]);
                        uint32_t fd = fp_dst(cx, 0, in->dst);
                        emit_fp_mem_load_idx(cx, is_f64, fd, rb, ri);
                        fp_commit(cx, fd, in->dst, is_f64);
                    } else {
                        uint32_t ra = vreg_in(cx, 9, in->a);
                        uint32_t fd = fp_dst(cx, 0, in->dst);
                        emit_fp_mem_load_off(cx, is_f64, fd, ra, 0);
                        fp_commit(cx, fd, in->dst, is_f64);
                    }
                    break;
                }
                if (cx->vreg_slot_alias[in->a] != UINT32_MAX) {
                    uint8_t sr = cx->slot_reg[cx->vreg_slot_alias[in->a]];
                    vreg_commit(cx, sr, in->dst);
                } else if ((in->ty == LT_I64 || in->ty == LT_PTR) && cx->vreg_reg[in->dst] &&
                           ii + 1 < bb->insts.len) {
                    /* Pair consecutive adjacent 64-bit loads into a single ARM64 `LDP Xt1, Xt2, [Xn, #off]`! */
                    bool paired = false;
                    LirVReg b1 = 0; int32_t o1 = 0; bool ok1 = false;
                    if (v_addr_kind[in->a] == 1 && !v_addr_needed[in->a] &&
                        addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], 0)) {
                        b1 = v_addr_base[in->a]; o1 = v_addr_off[in->a]; ok1 = true;
                    } else if (v_addr_kind[in->a] == 0 && cx->vreg_reg[in->a]) {
                        b1 = in->a; o1 = 0; ok1 = true;
                    }
                    if (ok1 && cx->vreg_reg[b1]) {
                        uint32_t jj = ii + 1;
                        while (jj < bb->insts.len) {
                            const LirInst *sk = &bb->insts.items[jj];
                            if ((sk->op == LI_CONST && sk->dst && v_is_const[sk->dst] && !v_const_needed[sk->dst]) ||
                                (sk->op == LI_ADD && sk->dst && v_addr_kind[sk->dst] == 1 && !v_addr_needed[sk->dst])) {
                                jj++;
                            } else break;
                        }
                        if (jj < bb->insts.len) {
                            const LirInst *nx = &bb->insts.items[jj];
                            if (nx->op == LI_LOAD && (nx->ty == LT_I64 || nx->ty == LT_PTR) && nx->dst &&
                                cx->vreg_reg[nx->dst] && cx->vreg_reg[nx->dst] != cx->vreg_reg[in->dst] &&
                                cx->vreg_slot_alias[nx->a] == UINT32_MAX) {
                                LirVReg b2 = 0; int32_t o2 = 0; bool ok2 = false;
                                if (v_addr_kind[nx->a] == 1 && !v_addr_needed[nx->a] &&
                                    addr_def_is_recent(cx, bb, jj, nx->a, v_addr_base[nx->a], 0)) {
                                    b2 = v_addr_base[nx->a]; o2 = v_addr_off[nx->a]; ok2 = true;
                                } else if (v_addr_kind[nx->a] == 0 && cx->vreg_reg[nx->a]) {
                                    b2 = nx->a; o2 = 0; ok2 = true;
                                }
                                uint32_t rb = cx->vreg_reg[b1];
                                uint32_t r1 = cx->vreg_reg[in->dst];
                                uint32_t r2 = cx->vreg_reg[nx->dst];
                                if (ok2 && b2 == b1 && r1 != rb && r2 != rb && (o2 == o1 + 8 || o1 == o2 + 8)) {
                                    int32_t omin = o1 < o2 ? o1 : o2;
                                    if (omin >= 0 && (omin & 7) == 0 && omin <= 504) {
                                        uint32_t rlo = (o1 < o2) ? r1 : r2;
                                        uint32_t rhi = (o1 < o2) ? r2 : r1;
                                        /* LDP Xlo, Xhi, [Xb, #omin] */
                                        emit32(cx, 0xA9400000u | (((uint32_t)omin / 8u) << 15) | (rhi << 10) | (rb << 5) | rlo);
                                        ii = jj;
                                        paired = true;
                                    }
                                }
                            }
                        }
                    }
                    if (!paired) {
                        if (v_addr_kind[in->a] == 2) {
                            uint32_t rd = vreg_dst(cx, 10, in->dst);
                            emit_mem_ldur(cx, in->ty, rd, 29, v_addr_off[in->a]);
                            vreg_commit(cx, rd, in->dst);
                        } else if (v_addr_kind[in->a] == 3 &&
                                   ((uint32_t)v_addr_off[in->a] % arm64_lir_type_size(in->ty)) == 0 &&
                                   ((uint32_t)v_addr_off[in->a] / arm64_lir_type_size(in->ty)) < 4096) {
                            uint32_t rd = vreg_dst(cx, 10, in->dst);
                            emit_mem_load_off(cx, in->ty, rd, 31, (uint32_t)v_addr_off[in->a]);
                            vreg_commit(cx, rd, in->dst);
                        } else if (v_addr_kind[in->a] == 1 && !v_addr_needed[in->a] &&
                                   addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], 0)) {
                            uint32_t rb = vreg_in(cx, 9, v_addr_base[in->a]);
                            uint32_t rd = vreg_dst(cx, 10, in->dst);
                            emit_mem_load_off(cx, in->ty, rd, rb, (uint32_t)v_addr_off[in->a]);
                            vreg_commit(cx, rd, in->dst);
                        } else if (v_addr_kind[in->a] == 4 && !v_addr_needed[in->a] &&
                                   addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], v_addr_idx[in->a])) {
                            uint32_t rb = vreg_in(cx, 9, v_addr_base[in->a]);
                            uint32_t ri = vreg_in(cx, 11, v_addr_idx[in->a]);
                            uint32_t rd = vreg_dst(cx, 10, in->dst);
                            emit_mem_load_idx(cx, in->ty, rd, rb, ri, v_addr_off[in->a] != 0);
                            vreg_commit(cx, rd, in->dst);
                        } else if (cx->vreg_is_remat_add[in->a] &&
                                   (cx->vreg_remat_add_imm[in->a] % arm64_lir_type_size(in->ty)) == 0 &&
                                   (cx->vreg_remat_add_imm[in->a] / arm64_lir_type_size(in->ty)) < 4096) {
                            uint32_t rd = vreg_dst(cx, 10, in->dst);
                            emit_mem_load_off(cx, in->ty, rd, cx->vreg_remat_add_reg[in->a], cx->vreg_remat_add_imm[in->a]);
                            vreg_commit(cx, rd, in->dst);
                        } else {
                            uint32_t ra = vreg_in(cx, 9, in->a);
                            uint32_t rd = vreg_dst(cx, 10, in->dst);
                            emit_mem_load_off(cx, in->ty, rd, ra, 0);
                            vreg_commit(cx, rd, in->dst);
                        }
                    }
                } else if (v_addr_kind[in->a] == 2) {
                    uint32_t rd = vreg_dst(cx, 10, in->dst);
                    emit_mem_ldur(cx, in->ty, rd, 29, v_addr_off[in->a]);
                    vreg_commit(cx, rd, in->dst);
                } else if (v_addr_kind[in->a] == 3 &&
                           ((uint32_t)v_addr_off[in->a] % arm64_lir_type_size(in->ty)) == 0 &&
                           ((uint32_t)v_addr_off[in->a] / arm64_lir_type_size(in->ty)) < 4096) {
                    uint32_t rd = vreg_dst(cx, 10, in->dst);
                    emit_mem_load_off(cx, in->ty, rd, 31, (uint32_t)v_addr_off[in->a]);
                    vreg_commit(cx, rd, in->dst);
                } else if (v_addr_kind[in->a] == 1 && !v_addr_needed[in->a] &&
                           addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], 0)) {
                    uint32_t rb = vreg_in(cx, 9, v_addr_base[in->a]);
                    uint32_t rd = vreg_dst(cx, 10, in->dst);
                    emit_mem_load_off(cx, in->ty, rd, rb, (uint32_t)v_addr_off[in->a]);
                    vreg_commit(cx, rd, in->dst);
                } else if (v_addr_kind[in->a] == 4 && !v_addr_needed[in->a] &&
                           addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], v_addr_idx[in->a])) {
                    uint32_t rb = vreg_in(cx, 9, v_addr_base[in->a]);
                    uint32_t ri = vreg_in(cx, 11, v_addr_idx[in->a]);
                    uint32_t rd = vreg_dst(cx, 10, in->dst);
                    emit_mem_load_idx(cx, in->ty, rd, rb, ri, v_addr_off[in->a] != 0);
                    vreg_commit(cx, rd, in->dst);
                } else if (cx->vreg_is_remat_add[in->a] &&
                           (cx->vreg_remat_add_imm[in->a] % arm64_lir_type_size(in->ty)) == 0 &&
                           (cx->vreg_remat_add_imm[in->a] / arm64_lir_type_size(in->ty)) < 4096) {
                    uint32_t rd = vreg_dst(cx, 10, in->dst);
                    emit_mem_load_off(cx, in->ty, rd, cx->vreg_remat_add_reg[in->a], cx->vreg_remat_add_imm[in->a]);
                    vreg_commit(cx, rd, in->dst);
                } else {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    uint32_t rd = vreg_dst(cx, 10, in->dst);
                    emit_mem_load(cx, in->ty, rd, ra);
                    vreg_commit(cx, rd, in->dst);
                }
                break;
            case LI_STORE:
                if (cx->vreg_slot_alias[in->a] == UINT32_MAX) { nqcache = 0; qnext = 16; }
                if (in->ty == LT_V128) {
                    uint32_t qb = v128_in(cx, 0, in->b);
                    if (cx->vreg_slot_alias[in->a] != UINT32_MAX && cx->slot_freg[cx->vreg_slot_alias[in->a]]) {
                        uint32_t sf = cx->slot_freg[cx->vreg_slot_alias[in->a]] - 1u;
                        if (sf != qb) emit_q_mov(cx, sf, qb);
                        break;
                    }
                    if (v_addr_kind[in->a] == 2) {
                        emit_q_stur(cx, qb, 29, v_addr_off[in->a]);
                    } else if (v_addr_kind[in->a] == 3 &&
                               ((uint32_t)v_addr_off[in->a] % 16u) == 0 &&
                               ((uint32_t)v_addr_off[in->a] / 16u) < 4096) {
                        emit_q_store_off(cx, qb, 31, (uint32_t)v_addr_off[in->a]);
                    } else if (v_addr_kind[in->a] == 1 && !v_addr_needed[in->a] &&
                               addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], 0)) {
                        uint32_t rbase = vreg_in(cx, 9, v_addr_base[in->a]);
                        emit_q_store_off(cx, qb, rbase, (uint32_t)v_addr_off[in->a]);
                    } else if (v_addr_kind[in->a] == 4 && !v_addr_needed[in->a] &&
                               addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], v_addr_idx[in->a])) {
                        uint32_t rbase = vreg_in(cx, 9, v_addr_base[in->a]);
                        uint32_t ridx = vreg_in(cx, 11, v_addr_idx[in->a]);
                        emit_q_store_idx(cx, qb, rbase, ridx);
                    } else {
                        uint32_t ra = vreg_in(cx, 9, in->a);
                        emit_q_store_off(cx, qb, ra, 0);
                    }
                    break;
                }
                if (in->ty == LT_F32 || in->ty == LT_F64) {
                    bool is_f64 = (in->ty == LT_F64);
                    uint32_t fb = fp_in(cx, 0, in->b, is_f64);
                    if (cx->vreg_slot_alias[in->a] != UINT32_MAX && cx->slot_freg[cx->vreg_slot_alias[in->a]]) {
                        uint32_t sf = cx->slot_freg[cx->vreg_slot_alias[in->a]] - 1u;
                        if (sf != fb) emit32(cx, enc_fmov_reg(is_f64, sf, fb));
                    } else if (cx->vreg_slot_alias[in->a] != UINT32_MAX) {
                        uint8_t sr = cx->slot_reg[cx->vreg_slot_alias[in->a]];
                        emit32(cx, enc_fmov_from_fp(is_f64, sr, fb));
                    } else if (v_addr_kind[in->a] == 2) {
                        emit_fp_mem_stur(cx, is_f64, fb, 29, v_addr_off[in->a]);
                    } else if (v_addr_kind[in->a] == 3 &&
                               ((uint32_t)v_addr_off[in->a] % arm64_lir_type_size(in->ty)) == 0 &&
                               ((uint32_t)v_addr_off[in->a] / arm64_lir_type_size(in->ty)) < 4096) {
                        emit_fp_mem_store_off(cx, is_f64, fb, 31, (uint32_t)v_addr_off[in->a]);
                    } else if (v_addr_kind[in->a] == 1 && !v_addr_needed[in->a] &&
                               addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], 0)) {
                        uint32_t rbase = vreg_in(cx, 9, v_addr_base[in->a]);
                        emit_fp_mem_store_off(cx, is_f64, fb, rbase, (uint32_t)v_addr_off[in->a]);
                    } else if (v_addr_kind[in->a] == 4 && !v_addr_needed[in->a] &&
                               addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], v_addr_idx[in->a])) {
                        uint32_t rbase = vreg_in(cx, 9, v_addr_base[in->a]);
                        uint32_t ridx = vreg_in(cx, 11, v_addr_idx[in->a]);
                        emit_fp_mem_store_idx(cx, is_f64, fb, rbase, ridx);
                    } else {
                        uint32_t ra = vreg_in(cx, 9, in->a);
                        emit_fp_mem_store_off(cx, is_f64, fb, ra, 0);
                    }
                    break;
                }
                if (cx->vreg_slot_alias[in->a] != UINT32_MAX) {
                    uint8_t sr = cx->slot_reg[cx->vreg_slot_alias[in->a]];
                    if (v_is_imm[in->b]) {
                        uint64_t val = v_imm_val[in->b];
                        if (in->ty == LT_I8) val &= 0xFFu;
                        else if (in->ty == LT_I16) val &= 0xFFFFu;
                        else if (in->ty == LT_I32) val &= 0xFFFFFFFFu;
                        emit_mov_imm64(cx, sr, val);
                    } else {
                        uint32_t rb = vreg_in(cx, 10, in->b);
                        if ((in->ty == LT_I8 && v_zext8[in->b]) || (in->ty == LT_I32 && v_zext32[in->b])) {
                            if (sr != rb) emit32(cx, enc_orr(true, sr, 31, rb));
                        } else if (in->ty == LT_I8 || in->ty == LT_I16 || in->ty == LT_I32)
                            emit_ext(cx, sr, rb, in->ty, false);
                        else if (sr != rb)
                            emit32(cx, enc_orr(true, sr, 31, rb));
                    }
                    uint32_t st_s = cx->vreg_slot_alias[in->a];
                    if (v16_dup_vreg && v16_dup_vreg[st_s])
                        emit32(cx, 0x4E010C00u | ((uint32_t)sr << 5) | v16_dup_vreg[st_s]); /* DUP Vd.16B, Wsr */
                } else if (v_addr_kind[in->a] == 2) {
                    uint32_t rb = (v_is_imm[in->b] && v_imm_val[in->b] == 0) ? 31u : vreg_in(cx, 10, in->b);
                    emit_mem_stur(cx, in->ty, rb, 29, v_addr_off[in->a]);
                } else if (v_addr_kind[in->a] == 3 &&
                           ((uint32_t)v_addr_off[in->a] % arm64_lir_type_size(in->ty)) == 0 &&
                           ((uint32_t)v_addr_off[in->a] / arm64_lir_type_size(in->ty)) < 4096) {
                    uint32_t rb = (v_is_imm[in->b] && v_imm_val[in->b] == 0) ? 31u : vreg_in(cx, 10, in->b);
                    emit_mem_store_off(cx, in->ty, rb, 31, (uint32_t)v_addr_off[in->a]);
                } else if (v_addr_kind[in->a] == 1 && !v_addr_needed[in->a] &&
                           addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], 0)) {
                    uint32_t rbase = vreg_in(cx, 9, v_addr_base[in->a]);
                    uint32_t rb = (v_is_imm[in->b] && v_imm_val[in->b] == 0) ? 31u : vreg_in(cx, 10, in->b);
                    emit_mem_store_off(cx, in->ty, rb, rbase, (uint32_t)v_addr_off[in->a]);
                } else if (v_addr_kind[in->a] == 4 && !v_addr_needed[in->a] &&
                           addr_def_is_recent(cx, bb, ii, in->a, v_addr_base[in->a], v_addr_idx[in->a])) {
                    uint32_t rbase = vreg_in(cx, 9, v_addr_base[in->a]);
                    uint32_t ridx = vreg_in(cx, 11, v_addr_idx[in->a]);
                    uint32_t rb = (v_is_imm[in->b] && v_imm_val[in->b] == 0) ? 31u : vreg_in(cx, 10, in->b);
                    emit_mem_store_idx(cx, in->ty, rb, rbase, ridx, v_addr_off[in->a] != 0);
                } else if (cx->vreg_is_remat_add[in->a] &&
                           (cx->vreg_remat_add_imm[in->a] % arm64_lir_type_size(in->ty)) == 0 &&
                           (cx->vreg_remat_add_imm[in->a] / arm64_lir_type_size(in->ty)) < 4096) {
                    uint32_t rb = (v_is_imm[in->b] && v_imm_val[in->b] == 0) ? 31u : vreg_in(cx, 10, in->b);
                    emit_mem_store_off(cx, in->ty, rb, cx->vreg_remat_add_reg[in->a], cx->vreg_remat_add_imm[in->a]);
                } else {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    uint32_t rb = (v_is_imm[in->b] && v_imm_val[in->b] == 0) ? 31u : vreg_in(cx, 10, in->b);
                    emit_mem_store(cx, in->ty, rb, ra);
                }
                break;
            case LI_ADD: {
                if (cx->vreg_is_remat_add[in->dst] || cx->vreg_is_remat_fp[in->dst])
                    break;
                if ((v_addr_kind[in->dst] == 1 || v_addr_kind[in->dst] == 4) && !v_addr_needed[in->dst])
                    break;
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                if (v_is_imm[in->b]) {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    emit32(cx, enc_add_imm(sf, rd, ra, (uint32_t)v_imm_val[in->b]));
                } else if (v_is_imm[in->a]) {
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    emit32(cx, enc_add_imm(sf, rd, rb, (uint32_t)v_imm_val[in->a]));
                } else if (v_sh_val[in->b] && !v_sh_needed[in->b] && ii > 0 && bb->insts.items[ii - 1].dst == in->b) {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    uint32_t ridx = vreg_in(cx, 10, v_sh_src[in->b]);
                    emit32(cx, enc_add_lsl(sf, rd, ra, ridx, v_sh_val[in->b]));
                } else {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    emit32(cx, enc_add_reg(sf, rd, ra, rb));
                }
                if (in->ty == LT_I8 && v_zext8[in->dst])
                    emit_ext(cx, rd, rd, LT_I8, false);
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_SUB: {
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                if (v_is_imm[in->a] && v_imm_val[in->a] == 0 && !v_is_imm[in->b]) {
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    emit32(cx, enc_sub_reg(sf, rd, 31, rb));
                } else {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    if (v_is_imm[in->b]) {
                        emit32(cx, enc_sub_imm(sf, rd, ra, (uint32_t)v_imm_val[in->b]));
                    } else {
                        uint32_t rb = vreg_in(cx, 10, in->b);
                        emit32(cx, enc_sub_reg(sf, rd, ra, rb));
                    }
                }
                if (in->ty == LT_I8 && v_zext8[in->dst])
                    emit_ext(cx, rd, rd, LT_I8, false);
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_MUL: {
                if (v_sh_val[in->dst] && !v_sh_needed[in->dst])
                    break;
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                /* Helper: find the next real instruction after skipping zero-cost promoted-slot/const/zext no-ops. */
                uint32_t fuse_jj = ii + 1;
                if (v_use_cnt[in->dst] == 1) {
                    while (fuse_jj < emit_len) {
                        const LirInst *jn = &bb->insts.items[fuse_jj];
                        if (jn->op == LI_SLOT_ADDR && cx->vreg_slot_alias[jn->dst] != UINT32_MAX) {
                            fuse_jj++;
                        } else if (jn->op == LI_LOAD && cx->vreg_slot_alias[jn->a] != UINT32_MAX &&
                                   cx->vreg_reg[jn->dst] != 0 &&
                                   cx->vreg_reg[jn->dst] == cx->slot_reg[cx->vreg_slot_alias[jn->a]]) {
                            fuse_jj++;
                        } else if (jn->op == LI_CONST && v_is_imm[jn->dst] && !v_const_needed[jn->dst]) {
                            fuse_jj++;
                        } else if (jn->op == LI_ZEXT &&
                                   ((jn->src_ty == LT_I8 && v_zext8[jn->a]) ||
                                    (jn->src_ty == LT_I32 && v_zext32[jn->a])) &&
                                   cx->vreg_reg[jn->dst] != 0 &&
                                   cx->vreg_reg[jn->dst] == cx->vreg_reg[jn->a]) {
                            fuse_jj++;
                        } else {
                            break;
                        }
                    }
                }
                uint32_t sh = 0;
                bool mul_a_imm = (!v_is_imm[in->b] && v_is_imm[in->a]);
                LirVReg mul_x = mul_a_imm ? in->b : in->a;
                LirVReg mul_k = mul_a_imm ? in->a : in->b;
                if ((in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[mul_k] && is_pow2_shift(v_imm_val[mul_k], &sh)) {
                    uint32_t rx = vreg_in(cx, 9, mul_x);
                    if (sh == 0) {
                        if (rd != rx) emit32(cx, enc_orr(sf, rd, 31, rx));
                    } else {
                        emit32(cx, enc_lsl_imm(sf, rd, rx, sh));
                    }
                } else if ((in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[mul_k] &&
                           (v_imm_val[mul_k] == 3 || v_imm_val[mul_k] == 5 || v_imm_val[mul_k] == 7 ||
                            v_imm_val[mul_k] == 9 || v_imm_val[mul_k] == 10)) {
                    uint32_t rx = vreg_in(cx, 9, mul_x);
                    uint64_t mv = v_imm_val[mul_k];
                    if (mv == 3) emit32(cx, enc_add_lsl(sf, rd, rx, rx, 1));
                    else if (mv == 5) emit32(cx, enc_add_lsl(sf, rd, rx, rx, 2));
                    else if (mv == 7) {
                        emit32(cx, enc_lsl_imm(sf, 10, rx, 3));
                        emit32(cx, enc_sub_reg(sf, rd, 10, rx));
                    } else if (mv == 9) emit32(cx, enc_add_lsl(sf, rd, rx, rx, 3));
                    else { /* 10 = (x * 5) << 1; fuse single-use `x * 10 + y` -> `add tmp, x, x, lsl #2; add dst, y, tmp, lsl #1` */
                        uint32_t ra = rx;
                        if (fuse_jj < emit_len && v_use_cnt[in->dst] == 1) {
                            const LirInst *nx = &bb->insts.items[fuse_jj];
                            if (nx->op == LI_ADD && nx->ty == in->ty &&
                                ((nx->a == in->dst) != (nx->b == in->dst)) &&
                                !((v_addr_kind[nx->dst] == 1 || v_addr_kind[nx->dst] == 4) && !v_addr_needed[nx->dst])) {
                                LirVReg other = (nx->a == in->dst) ? nx->b : nx->a;
                                if (!v_is_imm[other] || v_const_needed[other]) {
                                    uint32_t ro = vreg_in(cx, 10, other);
                                    uint32_t nrd = vreg_dst(cx, 9, nx->dst);
                                    uint32_t tmp = 11; /* scratch register distinct from ro (x10) and ra (x9) */
                                    emit32(cx, enc_add_lsl(sf, tmp, ra, ra, 2));
                                    emit32(cx, enc_add_lsl(sf, nrd, ro, tmp, 1));
                                    vreg_commit(cx, nrd, nx->dst);
                                    ii = fuse_jj;
                                    break;
                                }
                            }
                        }
                        emit32(cx, enc_add_lsl(sf, rd, ra, ra, 2));
                        emit32(cx, enc_lsl_imm(sf, rd, rd, 1));
                    }
                } else {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    /* Fuse single-use LI_MUL followed by LI_ADD/LI_SUB (skipping zero-cost no-ops) into MADD/MSUB. */
                    if (fuse_jj < emit_len && (in->ty == LT_I32 || in->ty == LT_I64) &&
                        v_use_cnt[in->dst] == 1) {
                        const LirInst *nx = &bb->insts.items[fuse_jj];
                        bool is_madd = (nx->op == LI_ADD &&
                                        (nx->ty == in->ty || (in->ty == LT_I64 && nx->ty == LT_PTR)) &&
                                        ((nx->a == in->dst) != (nx->b == in->dst)) &&
                                        !((v_addr_kind[nx->dst] == 1 || v_addr_kind[nx->dst] == 4) && !v_addr_needed[nx->dst]));
                        bool is_msub = (nx->op == LI_SUB && nx->ty == in->ty &&
                                        nx->b == in->dst && nx->a != in->dst);
                        if (is_madd || is_msub) {
                            LirVReg acc_v = is_msub ? nx->a : (nx->a == in->dst ? nx->b : nx->a);
                            if (!v_is_imm[acc_v] || v_const_needed[acc_v]) {
                                uint32_t rb = vreg_in(cx, 10, in->b);
                                uint32_t racc = vreg_in(cx, 11, acc_v);
                                uint32_t nrd = vreg_dst(cx, 9, nx->dst);
                                emit32(cx, is_msub ? enc_msub(sf, nrd, ra, rb, racc)
                                                   : enc_madd(sf, nrd, ra, rb, racc));
                                vreg_commit(cx, nrd, nx->dst);
                                ii = fuse_jj;
                                break;
                            }
                        }
                    }
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    emit32(cx, enc_mul(sf, rd, ra, rb));
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_SMULH: {
                uint32_t ra = vreg_in(cx, 9, in->a), rb = vreg_in(cx, 10, in->b);
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                emit32(cx, enc_smulh(rd, ra, rb));
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_UMULH: {
                uint32_t ra = vreg_in(cx, 9, in->a), rb = vreg_in(cx, 10, in->b);
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                emit32(cx, enc_umulh(rd, ra, rb));
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_ADD_OVF: {
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                if (in->ty == LT_I32 || in->ty == LT_I64) {
                    if (v_is_imm[in->b]) {
                        uint32_t ra = vreg_in(cx, 9, in->a);
                        emit32(cx, enc_adds_imm(sf, rd, ra, (uint32_t)v_imm_val[in->b]));
                    } else if (v_is_imm[in->a]) {
                        uint32_t rb = vreg_in(cx, 10, in->b);
                        emit32(cx, enc_adds_imm(sf, rd, rb, (uint32_t)v_imm_val[in->a]));
                    } else {
                        uint32_t ra = vreg_in(cx, 9, in->a);
                        uint32_t rb = vreg_in(cx, 10, in->b);
                        emit32(cx, enc_adds_reg(sf, rd, ra, rb));
                    }
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = in->cond ? 0x6 : 0x2,
                        .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                    }));
                    emit32(cx, enc_b_cond(in->cond ? 0x6 : 0x2, 0));
                    vreg_commit(cx, rd, in->dst);
                } else {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    emit_ext(cx, 9, ra, in->ty, in->cond != 0);
                    emit_ext(cx, 10, rb, in->ty, in->cond != 0);
                    emit32(cx, enc_add_reg(true, 9, 9, 10));
                    emit_ext(cx, 11, 9, in->ty, in->cond != 0);
                    emit32(cx, enc_subs_reg(true, 31, 9, 11));
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x1,
                        .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                    }));
                    emit32(cx, enc_b_cond(0x1, 0));
                    emit_store_vreg(cx, 9, in->dst);
                }
                break;
            }
            case LI_SUB_OVF: {
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                if (in->ty == LT_I32 || in->ty == LT_I64) {
                    if (v_is_imm[in->b]) {
                        emit32(cx, enc_subs_imm(sf, rd, ra, (uint32_t)v_imm_val[in->b]));
                    } else {
                        uint32_t rb = vreg_in(cx, 10, in->b);
                        emit32(cx, enc_subs_reg(sf, rd, ra, rb));
                    }
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = in->cond ? 0x6 : 0x3,
                        .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                    }));
                    emit32(cx, enc_b_cond(in->cond ? 0x6 : 0x3, 0));
                    vreg_commit(cx, rd, in->dst);
                } else if (in->ty == LT_I8 && !in->cond && v_is_imm[in->b] && v_imm_val[in->b] <= 255) {
                    if (!v_zext8[in->a]) { emit_ext(cx, 9, ra, LT_I8, false); ra = 9; }
                    emit32(cx, enc_subs_imm(false, rd, ra, (uint32_t)v_imm_val[in->b]));
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x3,
                        .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                    }));
                    emit32(cx, enc_b_cond(0x3, 0)); /* B.LO .Ltrap (ra < imm => u8 underflow) */
                    vreg_commit(cx, rd, in->dst);
                } else {
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    emit_ext(cx, 9, ra, in->ty, in->cond != 0);
                    emit_ext(cx, 10, rb, in->ty, in->cond != 0);
                    emit32(cx, enc_sub_reg(true, 9, 9, 10));
                    emit_ext(cx, 11, 9, in->ty, in->cond != 0);
                    emit32(cx, enc_subs_reg(true, 31, 9, 11));
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x1,
                        .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                    }));
                    emit32(cx, enc_b_cond(0x1, 0));
                    emit_store_vreg(cx, 9, in->dst);
                }
                break;
            }
            case LI_MUL_OVF:
                if ((in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[in->b] && v_imm_val[in->b] == 2) {
                    uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                    emit32(cx, enc_adds_reg(sf, rd, ra, ra));
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = in->cond ? 0x6 : 0x2,
                        .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                    }));
                    emit32(cx, enc_b_cond(in->cond ? 0x6 : 0x2, 0));
                    vreg_commit(cx, rd, in->dst);
                } else if (in->ty == LT_I64) {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    uint32_t rd = vreg_dst(cx, 11, in->dst);
                    uint32_t pr = (rd == ra || rd == rb) ? 11u : rd;
                    emit32(cx, enc_mul(true, pr, ra, rb));
                    if (in->cond) {
                        emit32(cx, enc_smulh(16, ra, rb));
                        /* CMP X16, Xpr, ASR #63 */
                        emit32(cx, 0xEB80FC00u | (pr << 16) | (16u << 5) | 31u);
                        vec_push(&cx->c->arena, &traps, ((TrapFix){
                            .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x1,
                            .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                        }));
                        emit32(cx, enc_b_cond(0x1, 0));
                    } else {
                        emit32(cx, enc_umulh(16, ra, rb));
                        vec_push(&cx->c->arena, &traps, ((TrapFix){
                            .inst_off = cur_off(cx), .kind = 2, .cond_or_reg = 16,
                            .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                        }));
                        emit32(cx, enc_cbnz(true, 16, 0));
                    }
                    vreg_commit(cx, pr, in->dst);
                } else if (in->ty == LT_I32) {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    uint32_t pr = vreg_dst(cx, 11, in->dst);
                    if (in->cond) {
                        /* SMULL Xpr, Wra, Wrb; CMP Xpr, Wpr, SXTW; B.NE trap */
                        emit32(cx, 0x9B207C00u | (rb << 16) | (ra << 5) | pr);
                        emit32(cx, 0xEB20C01Fu | (pr << 16) | (pr << 5));
                    } else {
                        /* UMULL Xpr, Wra, Wrb; CMP Xpr, Wpr, UXTW; B.NE trap */
                        emit32(cx, 0x9BA07C00u | (rb << 16) | (ra << 5) | pr);
                        emit32(cx, 0xEB20401Fu | (pr << 16) | (pr << 5));
                    }
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x1,
                        .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                    }));
                    emit32(cx, enc_b_cond(0x1, 0));
                    vreg_commit(cx, pr, in->dst);
                } else {
                    emit_load_vreg(cx, 9, in->a);
                    emit_load_vreg(cx, 10, in->b);
                    emit_ext(cx, 9, 9, in->ty, in->cond != 0);
                    emit_ext(cx, 10, 10, in->ty, in->cond != 0);
                    emit32(cx, enc_mul(true, 9, 9, 10));
                    emit_ext(cx, 11, 9, in->ty, in->cond != 0);
                    emit32(cx, enc_subs_reg(true, 31, 9, 11));
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x1,
                        .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                    }));
                    emit32(cx, enc_b_cond(0x1, 0));
                    emit_store_vreg(cx, 9, in->dst);
                }
                break;
            case LI_SDIV: case LI_UDIV: case LI_SREM: case LI_UREM: {
                bool sgn = (in->op == LI_SDIV || in->op == LI_SREM);
                bool is_rem = (in->op == LI_SREM || in->op == LI_UREM);
                uint32_t sh = 0;
                /* Strength-reduce constant power-of-2 unsigned div/rem and general Granlund-Montgomery 64-bit div/rem! */
                if (!sgn && (in->ty == LT_I32 || in->ty == LT_I64) && v_is_const[in->b] &&
                    is_pow2_shift(v_imm_val[in->b], &sh)) {
                    uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                    if (sh == 0) {
                        if (is_rem) emit_mov_imm64(cx, rd, 0);
                        else if (rd != ra) emit32(cx, enc_orr(sf, rd, 31, ra));
                    } else if (!is_rem) {
                        emit32(cx, enc_lsr_imm(sf, rd, ra, sh));
                    } else {
                        uint32_t enc = 0;
                        if (enc_and_imm(sf, rd, ra, (1ULL << sh) - 1ULL, &enc)) {
                            emit32(cx, enc);
                        } else {
                            emit_mov_imm64(cx, 10, (1ULL << sh) - 1ULL);
                            emit32(cx, enc_and(sf, rd, ra, 10));
                        }
                    }
                    vreg_commit(cx, rd, in->dst);
                    break;
                }
                if (in->ty == LT_I64 && v_is_const[in->b]) {
                    uint64_t div_c = v_imm_val[in->b];
                    LirMagicU64 mu; LirMagicS64 ms;
                    if (!sgn && lir_magic_u64(div_c, &mu)) {
                        uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 11, in->dst);
                        uint32_t qr = is_rem ? 11u : rd;
                        uint32_t xp = ra;
                        if (mu.pre_shift > 0) {
                            emit32(cx, enc_lsr_imm(true, 16, ra, mu.pre_shift));
                            xp = 16;
                        }
                        emit_mov_imm64(cx, 10, mu.mul);
                        emit32(cx, enc_umulh(11, xp, 10));
                        if (mu.add_ind) {
                            emit32(cx, enc_sub_reg(true, 10, xp, 11));
                            emit32(cx, enc_lsr_imm(true, 10, 10, 1));
                            emit32(cx, enc_add_reg(true, 11, 10, 11));
                            if (mu.post_shift > 1)
                                emit32(cx, enc_lsr_imm(true, qr, 11, (uint32_t)(mu.post_shift - 1u)));
                            else if (qr != 11)
                                emit32(cx, enc_orr(true, qr, 31, 11));
                        } else if (mu.post_shift > 0) {
                            emit32(cx, enc_lsr_imm(true, qr, 11, mu.post_shift));
                        } else if (qr != 11) {
                            emit32(cx, enc_orr(true, qr, 31, 11));
                        }
                        if (is_rem) {
                            emit_mov_imm64(cx, 10, div_c);
                            emit32(cx, enc_msub(true, rd, 11, 10, ra));
                        }
                        vreg_commit(cx, rd, in->dst);
                        break;
                    }
                    if (sgn && lir_magic_s64(div_c, &ms)) {
                        uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 11, in->dst);
                        uint32_t qr = is_rem ? 11u : rd;
                        emit_mov_imm64(cx, 10, ms.mul);
                        emit32(cx, enc_smulh(11, ra, 10));
                        if (ms.add_self)
                            emit32(cx, enc_add_reg(true, 11, 11, ra));
                        if (ms.shift > 0)
                            emit32(cx, enc_asr_imm(true, 11, 11, ms.shift));
                        /* ADD q, x11, ra, LSR #63 (truncate toward zero for negative dividends). */
                        emit32(cx, 0x8B400000u | (ra << 16) | (63u << 10) | (11u << 5) | qr);
                        if (is_rem) {
                            emit_mov_imm64(cx, 10, div_c);
                            emit32(cx, enc_msub(true, rd, 11, 10, ra));
                        }
                        vreg_commit(cx, rd, in->dst);
                        break;
                    }
                }
                emit_load_vreg(cx, 9, in->a);
                emit_load_vreg(cx, 10, in->b);
                if (in->ty == LT_I8 || in->ty == LT_I16) {
                    emit_ext(cx, 9, 9, in->ty, sgn);
                    emit_ext(cx, 10, 10, in->ty, sgn);
                }
                vec_push(&cx->c->arena, &traps, ((TrapFix){
                    .inst_off = cur_off(cx), .kind = sf ? 3 : 1, .cond_or_reg = 10,
                    .file_id = in->file_id, .line = in->line, .panic_kind = "division-by-zero",
                }));
                emit32(cx, enc_cbz(sf, 10, 0));
                if (sgn) {
                    /* Trap on MIN / -1 and MIN % -1 (spec 5.3: integer-overflow). */
                    emit32(cx, enc_adds_imm(sf, 31, 10, 1)); /* CMN W10/X10, #1 */
                    uint32_t skip_off = cur_off(cx);
                    emit32(cx, enc_b_cond(0x1, 0));          /* B.NE .div_ok */
                    uint64_t min_v = (in->ty == LT_I64) ? 0x8000000000000000ULL :
                                     (in->ty == LT_I32) ? 0x80000000ULL :
                                     (in->ty == LT_I16) ? (uint64_t)(uint32_t)-32768 :
                                                          (uint64_t)(uint32_t)-128;
                    emit_mov_imm64(cx, 11, min_v);
                    emit32(cx, enc_subs_reg(sf, 31, 9, 11)); /* CMP W9/X9, W11/X11 */
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x0,
                        .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                    }));
                    emit32(cx, enc_b_cond(0x0, 0));          /* B.EQ .Ltrap */
                    patch32(cx, skip_off, enc_b_cond(0x1, (int32_t)(cur_off(cx) - skip_off) / 4));
                }
                emit32(cx, sgn ? enc_sdiv(sf, 11, 9, 10) : enc_udiv(sf, 11, 9, 10));
                if (is_rem)
                    emit32(cx, enc_msub(sf, 11, 11, 10, 9));
                emit_store_vreg(cx, 11, in->dst);
                break;
            }
            case LI_AND: {
                uint32_t rd = vreg_dst(cx, 9, in->dst), enc = 0;
                if (v_not_folded[in->b]) {
                    uint32_t ra = vreg_in(cx, 9, in->a), rb = vreg_in(cx, 10, v_not_src[in->b]);
                    emit32(cx, enc_bic(sf, rd, ra, rb));
                } else if (v_not_folded[in->a]) {
                    uint32_t ra = vreg_in(cx, 9, in->b), rb = vreg_in(cx, 10, v_not_src[in->a]);
                    emit32(cx, enc_bic(sf, rd, ra, rb));
                } else {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    if ((in->ty == LT_I32 || in->ty == LT_I64) && v_is_const[in->b] &&
                        enc_and_imm(sf, rd, ra, v_imm_val[in->b], &enc)) {
                        emit32(cx, enc);
                    } else {
                        uint32_t rb = vreg_in(cx, 10, in->b);
                        emit32(cx, enc_and(sf, rd, ra, rb));
                    }
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_ROR_IMM: {
                uint32_t rn = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                uint32_t base = sf ? 0x93C00000u : 0x13800000u;
                emit32(cx, base | (rn << 16) | ((uint32_t)in->imm << 10) | (rn << 5) | rd);
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_BSWAP: {
                uint32_t rn = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                emit32(cx, (sf ? 0xDAC00C00u : 0x5AC00800u) | (rn << 5) | rd); /* REV Xd/Wd, Xn/Wn */
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_ROL:
            case LI_ROR: {
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                uint32_t bits = sf ? 64u : 32u;
                if (v_is_const[in->b]) {
                    uint32_t amt = (uint32_t)(v_imm_val[in->b] & (bits - 1));
                    if (in->op == LI_ROL) amt = (bits - amt) & (bits - 1);
                    if (amt == 0) {
                        if (rd != ra) emit32(cx, enc_orr(sf, rd, 31, ra));
                    } else {
                        uint32_t base = sf ? 0x93C00000u : 0x13800000u;
                        emit32(cx, base | (ra << 16) | (amt << 10) | (ra << 5) | rd);
                    }
                } else {
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    if (in->op == LI_ROL) {
                        emit32(cx, enc_sub_reg(false, 10, 31, rb));
                        rb = 10;
                    }
                    emit32(cx, enc_rorv(sf, rd, ra, rb));
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_OR: {
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                if (v_not_folded[in->b]) {
                    uint32_t ra = vreg_in(cx, 9, in->a), rb = vreg_in(cx, 10, v_not_src[in->b]);
                    emit32(cx, enc_orn(sf, rd, ra, rb));
                } else if (v_not_folded[in->a]) {
                    uint32_t ra = vreg_in(cx, 9, in->b), rb = vreg_in(cx, 10, v_not_src[in->a]);
                    emit32(cx, enc_orn(sf, rd, ra, rb));
                } else {
                    uint32_t ra = vreg_in(cx, 9, in->a), rb = vreg_in(cx, 10, in->b);
                    emit32(cx, enc_orr(sf, rd, ra, rb));
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_XOR: {
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                if (v_not_folded[in->b]) {
                    uint32_t ra = vreg_in(cx, 9, in->a), rb = vreg_in(cx, 10, v_not_src[in->b]);
                    emit32(cx, enc_eon(sf, rd, ra, rb));
                } else if (v_not_folded[in->a]) {
                    uint32_t ra = vreg_in(cx, 9, in->b), rb = vreg_in(cx, 10, v_not_src[in->a]);
                    emit32(cx, enc_eon(sf, rd, ra, rb));
                } else {
                    uint32_t ra = vreg_in(cx, 9, in->a), rb = vreg_in(cx, 10, in->b);
                    emit32(cx, enc_eor(sf, rd, ra, rb));
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_SHL: {
                if (v_sh_val[in->dst] && !v_sh_needed[in->dst])
                    break;
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                if ((in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[in->b] &&
                    v_imm_val[in->b] >= 1 && v_imm_val[in->b] < (sf ? 64u : 32u)) {
                    emit32(cx, enc_lsl_imm(sf, rd, ra, (uint32_t)v_imm_val[in->b]));
                } else {
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    emit32(cx, enc_lslv(sf, rd, ra, rb));
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_ASHR: {
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                if ((in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[in->b] &&
                    v_imm_val[in->b] >= 1 && v_imm_val[in->b] < (sf ? 64u : 32u)) {
                    emit32(cx, enc_asr_imm(sf, rd, ra, (uint32_t)v_imm_val[in->b]));
                } else {
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    if (in->ty == LT_I8 || in->ty == LT_I16) { emit_ext(cx, 9, ra, in->ty, true); ra = 9; }
                    emit32(cx, enc_asrv(sf, rd, ra, rb));
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_LSHR: {
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                if ((in->ty == LT_I32 || in->ty == LT_I64) && v_is_imm[in->b] &&
                    v_imm_val[in->b] >= 1 && v_imm_val[in->b] < (sf ? 64u : 32u)) {
                    emit32(cx, enc_lsr_imm(sf, rd, ra, (uint32_t)v_imm_val[in->b]));
                } else {
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    if (in->ty == LT_I8 || in->ty == LT_I16) { emit_ext(cx, 9, ra, in->ty, false); ra = 9; }
                    emit32(cx, enc_lsrv(sf, rd, ra, rb));
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_NEG: {
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                if (in->cond) {
                    if (in->ty == LT_I8 || in->ty == LT_I16) {
                        emit_ext(cx, 9, ra, in->ty, true);
                        emit32(cx, enc_sub_reg(true, 9, 31, 9));
                        emit_ext(cx, 11, 9, in->ty, true);
                        emit32(cx, enc_subs_reg(true, 31, 9, 11));
                        vec_push(&cx->c->arena, &traps, ((TrapFix){
                            .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x1,
                            .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                        }));
                        emit32(cx, enc_b_cond(0x1, 0));
                        emit_store_vreg(cx, 9, in->dst);
                        break;
                    }
                    emit32(cx, enc_subs_reg(sf, rd, 31, ra));
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x6,
                        .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                    }));
                    emit32(cx, enc_b_cond(0x6, 0));
                } else {
                    emit32(cx, enc_sub_reg(sf, rd, 31, ra));
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_NOT: {
                if (v_not_folded[in->dst]) break;
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                emit32(cx, enc_orn(sf, rd, 31, ra));
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_CLZ: {
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                if (in->src_ty == LT_I64) {
                    emit32(cx, 0xDAC01000u | (ra << 5) | rd); /* CLZ Xd, Xn */
                } else if (in->src_ty == LT_I32) {
                    emit32(cx, 0x5AC01000u | (ra << 5) | rd); /* CLZ Wd, Wn */
                } else {
                    emit_ext(cx, 9, ra, in->src_ty, false);
                    emit32(cx, 0x5AC01000u | (9u << 5) | rd);
                    emit32(cx, enc_sub_imm(false, rd, rd, in->src_ty == LT_I16 ? 16u : 24u));
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_CTZ: {
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                if (in->src_ty == LT_I64) {
                    emit32(cx, 0xDAC00000u | (ra << 5) | 9u); /* RBIT X9, Xn */
                    emit32(cx, 0xDAC01000u | (9u << 5) | rd); /* CLZ Xd, X9 */
                } else if (in->src_ty == LT_I32) {
                    emit32(cx, 0x5AC00000u | (ra << 5) | 9u); /* RBIT W9, Wn */
                    emit32(cx, 0x5AC01000u | (9u << 5) | rd); /* CLZ Wd, W9 */
                } else {
                    emit_mov_imm64(cx, 10, in->src_ty == LT_I16 ? 0x10000u : 0x100u);
                    emit32(cx, enc_orr(false, 9, ra, 10));
                    emit32(cx, 0x5AC00000u | (9u << 5) | 9u); /* RBIT W9, W9 */
                    emit32(cx, 0x5AC01000u | (9u << 5) | rd); /* CLZ Wd, W9 */
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_ICMP: {
                bool op_sf = (in->src_ty == LT_I64 || in->src_ty == LT_PTR);
                bool sgn = (in->cond == LC_SLT || in->cond == LC_SLE ||
                            in->cond == LC_SGT || in->cond == LC_SGE);
                uint32_t ra = vreg_in(cx, 9, in->a);
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                if ((in->src_ty == LT_I32 || in->src_ty == LT_I64 || in->src_ty == LT_PTR) && v_is_imm[in->b]) {
                    emit32(cx, enc_subs_imm(op_sf, 31, ra, (uint32_t)v_imm_val[in->b]));
                } else if ((in->src_ty == LT_I8 || in->src_ty == LT_I16) && !sgn && v_is_imm[in->b]) {
                    if (!(in->src_ty == LT_I8 && v_zext8[in->a])) {
                        emit_ext(cx, 9, ra, in->src_ty, false);
                        ra = 9;
                    }
                    uint32_t imm = (uint32_t)(v_imm_val[in->b] & (in->src_ty == LT_I8 ? 0xFFu : 0xFFFFu));
                    emit32(cx, enc_subs_imm(false, 31, ra, imm));
                } else {
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    if (in->src_ty == LT_I8 || in->src_ty == LT_I16) {
                        if (!(!sgn && in->src_ty == LT_I8 && v_zext8[in->a])) { emit_ext(cx, 9, ra, in->src_ty, sgn); ra = 9; }
                        if (!(!sgn && in->src_ty == LT_I8 && v_zext8[in->b])) { emit_ext(cx, 10, rb, in->src_ty, sgn); rb = 10; }
                    }
                    emit32(cx, enc_subs_reg(op_sf, 31, ra, rb));
                }
                if (v_use_cnt[in->dst] == 1) {
                    uint32_t sj = ii + 1;
                    while (sj < emit_len && bb->insts.items[sj].op == LI_CONST) sj++;
                    if (sj < emit_len && bb->insts.items[sj].op == LI_SELECT &&
                        bb->insts.items[sj].nargs == 1 &&
                        f->call_args.items[bb->insts.items[sj].first_arg] == in->dst) {
                        sel_fused_v = in->dst;
                        sel_fused_cond = lir_cond_to_arm64(in->cond);
                        break;
                    }
                }
                emit32(cx, enc_cset(rd, lir_cond_to_arm64(in->cond)));
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_SEXT: {
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                emit_ext(cx, rd, ra, in->src_ty, true);
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_ZEXT: {
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                if ((in->src_ty == LT_I32 && v_zext32[in->a]) ||
                    (in->src_ty == LT_I8 && v_zext8[in->a])) {
                    if (rd != ra) emit32(cx, enc_orr(true, rd, 31, ra));
                } else {
                    emit_ext(cx, rd, ra, in->src_ty, false);
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_TRUNC: {
                uint32_t ra = vreg_in(cx, 9, in->a), rd = vreg_dst(cx, 9, in->dst);
                emit_ext(cx, rd, ra, in->ty, false);
                vreg_commit(cx, rd, in->dst);
                break;
            }
            /* ---- Floating-point operations (f32 / f64) directly in FP registers ---- */
            case LI_FADD: case LI_FSUB: case LI_FMUL: case LI_FDIV: {
                bool f64 = (in->ty == LT_F64);
                uint32_t fa = fp_in(cx, 0, in->a, f64);
                uint32_t fb = fp_in(cx, 1, in->b, f64);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                uint32_t base = in->op == LI_FADD ? (f64 ? 0x1E602800u : 0x1E202800u)
                              : in->op == LI_FSUB ? (f64 ? 0x1E603800u : 0x1E203800u)
                              : in->op == LI_FMUL ? (f64 ? 0x1E600800u : 0x1E200800u)
                                                  : (f64 ? 0x1E601800u : 0x1E201800u);
                emit32(cx, base | (fb << 16) | (fa << 5) | fd);
                fp_commit(cx, fd, in->dst, f64);
                break;
            }
            case LI_FNEG: {
                bool f64 = (in->ty == LT_F64);
                uint32_t fa = fp_in(cx, 0, in->a, f64);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                emit32(cx, (f64 ? 0x1E614000u : 0x1E214000u) | (fa << 5) | fd);
                fp_commit(cx, fd, in->dst, f64);
                break;
            }
            case LI_FSQRT: {
                bool f64 = (in->ty == LT_F64);
                uint32_t fa = fp_in(cx, 0, in->a, f64);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                emit32(cx, (f64 ? 0x1E61C000u : 0x1E21C000u) | (fa << 5) | fd);
                fp_commit(cx, fd, in->dst, f64);
                break;
            }
            case LI_FRINT: {
                bool f64 = (in->ty == LT_F64);
                uint32_t fa = fp_in(cx, 0, in->a, f64);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                uint32_t op = in->cond == 0 ? 0x1E254000u /* FRINTM (floor) */
                            : in->cond == 1 ? 0x1E24C000u /* FRINTP (ceil) */
                            : in->cond == 2 ? 0x1E25C000u /* FRINTZ (trunc) */
                                            : 0x1E264000u;/* FRINTA (round) */
                if (f64) op |= 0x00400000u;
                emit32(cx, op | (fa << 5) | fd);
                fp_commit(cx, fd, in->dst, f64);
                break;
            }
            case LI_FABS: {
                bool f64 = (in->ty == LT_F64);
                uint32_t fa = fp_in(cx, 0, in->a, f64);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                emit32(cx, (f64 ? 0x1E60C000u : 0x1E20C000u) | (fa << 5) | fd);
                fp_commit(cx, fd, in->dst, f64);
                break;
            }
            case LI_FMIN:
            case LI_FMAX: {
                bool f64 = (in->ty == LT_F64);
                uint32_t fa = fp_in(cx, 0, in->a, f64);
                uint32_t fb = fp_in(cx, 1, in->b, f64);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                uint32_t op = (in->op == LI_FMIN) ? (f64 ? 0x1E605800u : 0x1E205800u)
                                                  : (f64 ? 0x1E604800u : 0x1E204800u);
                emit32(cx, op | (fb << 16) | (fa << 5) | fd);
                fp_commit(cx, fd, in->dst, f64);
                break;
            }
            case LI_FMA: {
                bool f64 = (in->ty == LT_F64);
                LirVReg cv = f->call_args.items[in->first_arg];
                uint32_t fa = fp_in(cx, 0, in->a, f64);
                uint32_t fb = fp_in(cx, 1, in->b, f64);
                uint32_t fc = fp_in(cx, 2, cv, f64);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                uint32_t op = f64 ? 0x1F400000u : 0x1F000000u; /* FMADD Dd, Da, Db, Dc */
                emit32(cx, op | (fb << 16) | (fc << 10) | (fa << 5) | fd);
                fp_commit(cx, fd, in->dst, f64);
                break;
            }
            case LI_FCMP: {
                bool f64 = (in->src_ty == LT_F64);
                uint32_t fa = fp_in(cx, 0, in->a, f64);
                uint32_t fb = fp_in(cx, 1, in->b, f64);
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                emit32(cx, (f64 ? 0x1E602000u : 0x1E202000u) | (fb << 16) | (fa << 5));
                emit32(cx, enc_cset(rd, lir_fcond_to_arm64(in->cond)));
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_ITOF: {
                bool f64 = (in->ty == LT_F64);
                uint32_t ra = vreg_in(cx, 9, in->a);
                if (in->src_ty != LT_I64 && in->src_ty != LT_PTR) {
                    emit_ext(cx, 9, ra, in->src_ty, in->cond != 0);
                    ra = 9;
                }
                uint32_t fd = fp_dst(cx, 0, in->dst);
                uint32_t op = in->cond ? (f64 ? 0x9E620000u : 0x9E220000u)
                                       : (f64 ? 0x9E630000u : 0x9E230000u);
                emit32(cx, op | (ra << 5) | fd);
                fp_commit(cx, fd, in->dst, f64);
                break;
            }
            case LI_FTOI: {
                bool f64 = (in->src_ty == LT_F64);
                uint32_t fa = fp_in(cx, 0, in->a, f64);
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                uint32_t op = in->cond ? (f64 ? 0x9E780000u : 0x9E380000u)
                                       : (f64 ? 0x9E790000u : 0x9E390000u);
                emit32(cx, op | (fa << 5) | rd);
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_FEXT: {
                uint32_t fa = fp_in(cx, 0, in->a, false);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                emit32(cx, 0x1E22C000u | (fa << 5) | fd); /* FCVT Dd, Sa */
                fp_commit(cx, fd, in->dst, true);
                break;
            }
            case LI_FTRUNC: {
                uint32_t fa = fp_in(cx, 0, in->a, true);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                emit32(cx, 0x1E624000u | (fa << 5) | fd); /* FCVT Sd, Da */
                fp_commit(cx, fd, in->dst, false);
                break;
            }
            case LI_F16_TO_F32: {
                uint32_t ra = vreg_in(cx, 9, in->a);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                if (cx->tgt && (cx->tgt->cpu_features & TARGET_CPUF_ARM64_FP16))
                    emit32(cx, 0x1EE70000u | (ra << 5) | fd); /* FMOV Hd, Wa (FEAT_FP16) */
                else
                    emit32(cx, 0x4E021C00u | (ra << 5) | fd); /* INS Vd.H[0], Wa (ARMv8.0-A) */
                emit32(cx, 0x1EE24000u | (fd << 5) | fd); /* FCVT Sd, Hd */
                fp_commit(cx, fd, in->dst, false);
                break;
            }
            case LI_F32_TO_F16: {
                uint32_t fa = fp_in(cx, 0, in->a, false);
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                emit32(cx, 0x1E23C000u | (fa << 5) | 0u); /* FCVT H0, Sa */
                if (cx->tgt && (cx->tgt->cpu_features & TARGET_CPUF_ARM64_FP16))
                    emit32(cx, 0x1EE60000u | (0u << 5) | rd); /* FMOV Wd, H0 (FEAT_FP16) */
                else
                    emit32(cx, 0x0E023C00u | (0u << 5) | rd); /* UMOV Wd, V0.H[0] (ARMv8.0-A) */
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_BF16_TO_F32: {
                uint32_t ra = vreg_in(cx, 9, in->a);
                uint32_t fd = fp_dst(cx, 0, in->dst);
                emit32(cx, 0x53103C00u | (ra << 5) | 10u); /* LSL W10, Wa, #16 */
                emit32(cx, 0x1E270000u | (10u << 5) | fd); /* FMOV Sd, W10 */
                fp_commit(cx, fd, in->dst, false);
                break;
            }
            case LI_F32_TO_BF16: {
                uint32_t fa = fp_in(cx, 0, in->a, false);
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                emit32(cx, 0x1E260000u | (fa << 5) | 10u); /* FMOV W10, Sa */
                emit32(cx, 0x1200794Bu);                   /* AND W11, W10, #0x7FFFFFFF */
                emit32(cx, 0x52AFF010u);                   /* MOVZ W16, #0x7F80, LSL #16 */
                emit32(cx, 0x6B10017Fu);                   /* CMP W11, W16 (NaN if HI) */
                emit32(cx, 0x5310414Bu);                   /* UBFX W11, W10, #16, #1 */
                emit32(cx, 0x528FFFF0u);                   /* MOVZ W16, #0x7FFF */
                emit32(cx, 0x0B10016Bu);                   /* ADD W11, W11, W16 */
                emit32(cx, 0x0B0B014Bu);                   /* ADD W11, W10, W11 */
                emit32(cx, 0x53107D6Bu);                   /* LSR W11, W11, #16 */
                emit32(cx, 0x53107D50u);                   /* LSR W16, W10, #16 */
                emit32(cx, 0x321A0210u);                   /* ORR W16, W16, #0x40 (quiet NaN) */
                emit32(cx, 0x1A8B8200u | rd);              /* CSEL Wd, W16, W11, HI */
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_BITCAST: {
                bool dst_fp = (in->ty == LT_F32 || in->ty == LT_F64);
                bool f64 = (in->ty == LT_F64 || in->src_ty == LT_F64);
                if (dst_fp) {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    uint32_t fd = fp_dst(cx, 0, in->dst);
                    emit32(cx, (f64 ? 0x9E670000u : 0x1E270000u) | (ra << 5) | fd); /* FMOV Dd/Sd, Xa/Wa */
                    fp_commit(cx, fd, in->dst, f64);
                } else {
                    uint32_t fa = fp_in(cx, 0, in->a, f64);
                    uint32_t rd = vreg_dst(cx, 9, in->dst);
                    emit32(cx, (f64 ? 0x9E660000u : 0x1E260000u) | (fa << 5) | rd); /* FMOV Xd/Wd, Da/Sa */
                    vreg_commit(cx, rd, in->dst);
                }
                break;
            }
            case LI_CALL:
            case LI_CALL_INDIRECT:
                emit_call_inst(cx, f, bb, bi, ii, emit_len, nblks, in,
                               saved_regs, nsaved, has_stack_slot_addr, do_shrink_wrap,
                               is_fast_pre, v_is_const, v_imm_val, v_use_cnt, &did_tail_call);
                nqcache = 0; qnext = 16;
                break;
            case LI_GET_RET1:
                if (in->dst)
                    emit_store_vreg(cx, 16, in->dst);
                break;
            case LI_MEMCPY:
            case LI_MEMZERO:
                nqcache = 0; qnext = 16;
                emit_memcpy_memzero_inst(cx, in);
                break;
            case LI_VZERO: {
                uint32_t qd = v128_dst(cx, 0, in->dst);
                emit32(cx, 0x4F00E400u | qd); /* MOVI Vd.16B, #0 */
                v128_commit(cx, qd, in->dst);
                break;
            }
            case LI_VADD:
            case LI_VSUB:
            case LI_VMUL:
            case LI_VAND:
            case LI_VOR:
            case LI_VXOR:
            case LI_VSMIN:
            case LI_VSMAX: {
                if (in->op == LI_VOR && v_vror_src[in->dst]) {
                    uint32_t qa = v128_in(cx, 0, v_vror_src[in->dst]);
                    uint32_t qd = v128_dst(cx, 1, in->dst);
                    uint32_t r = v_vror_r[in->dst];
                    if (r == 16) {
                        emit32(cx, 0x6E600800u | (qa << 5) | qd); /* REV32 Vd.8H, Va.8H */
                    } else {
                        uint32_t qt = (qd == qa) ? 2u : qd;
                        emit32(cx, 0x6F000400u | ((64u - r) << 16) | (qa << 5) | qt); /* USHR Vt.4S, Va.4S, #r */
                        emit32(cx, 0x6F005400u | ((32u + (32u - r)) << 16) | (qa << 5) | qt); /* SLI Vt.4S, Va.4S, #(32-r) */
                        qd = qt;
                    }
                    v128_commit(cx, qd, in->dst);
                    break;
                }
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t qb = v128_in(cx, 1, in->b);
                uint32_t qd = v128_dst(cx, 0, in->dst);
                uint32_t sz = (in->src_ty == LT_I8) ? 0u : (in->src_ty == LT_I16) ? 1u
                            : (in->src_ty == LT_I32) ? 2u : 3u;
                uint32_t vop = in->op == LI_VADD  ? (0x4E208400u | (sz << 22))
                             : in->op == LI_VSUB  ? (0x6E208400u | (sz << 22))
                             : in->op == LI_VMUL  ? (0x4E209C00u | (sz << 22))
                             : in->op == LI_VAND  ? 0x4E201C00u
                             : in->op == LI_VOR   ? 0x4EA01C00u
                             : in->op == LI_VSMIN ? 0x4EA06C00u
                             : in->op == LI_VSMAX ? 0x4EA06400u
                                                  : 0x6E201C00u;
                emit32(cx, vop | (qb << 16) | (qa << 5) | qd);
                v128_commit(cx, qd, in->dst);
                break;
            }
            case LI_VSHL_I32:
            case LI_VLSHR_I32: {
                if (v_vror_skip[in->dst]) break;
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t qd = v128_dst(cx, 0, in->dst);
                uint32_t k = (uint32_t)(in->imm & 31u);
                if (in->op == LI_VSHL_I32)
                    emit32(cx, 0x4F005400u | ((32u + k) << 16) | (qa << 5) | qd); /* SHL Vd.4S, Va.4S, #k */
                else
                    emit32(cx, 0x6F000400u | ((64u - k) << 16) | (qa << 5) | qd); /* USHR Vd.4S, Va.4S, #k */
                v128_commit(cx, qd, in->dst);
                break;
            }
            case LI_VADD_OVF: {
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t qb = v128_in(cx, 1, in->b);
                uint32_t qd = v128_dst(cx, 2, in->dst);
                uint32_t pr = (qd == qa || qd == qb) ? 2u : qd;
                emit32(cx, 0x4EA08400u | (qb << 16) | (qa << 5) | pr); /* ADD Vpr.4S, Va.4S, Vb.4S */
                emit32(cx, 0x4EA00C00u | (qb << 16) | (qa << 5) | 3u); /* SQADD V3.4S, Va.4S, Vb.4S */
                emit32(cx, 0x6EA08C00u | (3u << 16) | (pr << 5) | 3u); /* CMEQ V3.4S, Vpr.4S, V3.4S */
                emit32(cx, 0x6EB1A800u | (3u << 5) | 3u);              /* UMINV S3, V3.4S */
                emit32(cx, 0x1E260000u | (3u << 5) | 9u);              /* FMOV W9, S3 */
                vec_push(&cx->c->arena, &traps, ((TrapFix){
                    .inst_off = cur_off(cx), .kind = 1, .cond_or_reg = 9,
                    .file_id = in->file_id, .line = in->line, .panic_kind = "integer-overflow",
                }));
                emit32(cx, enc_cbz(false, 9, 0));
                v128_commit(cx, pr, in->dst);
                break;
            }
            case LI_VCMEQ_U8: {
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t qb = v128_in(cx, 1, in->b);
                uint32_t qd = v128_dst(cx, 0, in->dst);
                emit32(cx, 0x6E208C00u | (qb << 16) | (qa << 5) | qd); /* CMEQ Vd.16B, Va.16B, Vb.16B */
                if (in->cond)
                    emit32(cx, 0x6E205800u | (qd << 5) | qd);          /* NOT Vd.16B, Vd.16B */
                emit32(cx, 0x6F090400u | (qd << 5) | qd);              /* USHR Vd.16B, Vd.16B, #7 */
                v128_commit(cx, qd, in->dst);
                break;
            }
            case LI_VSMINV: {
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                emit32(cx, (in->cond ? 0x4EB0A800u : 0x4EB1A800u) | (qa << 5) | 0u); /* SMAXV/SMINV S0, Va.4S */
                emit32(cx, 0x1E260000u | (0u << 5) | rd); /* FMOV Wd, S0 */
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_VGATHER4_I32: {
                uint32_t rbase = vreg_in(cx, 9, in->a);
                uint32_t qd = v128_dst(cx, 0, in->dst);
                uint64_t st = in->imm;
                if ((st & 3u) == 0 && st * 3u < 16384u) {
                    emit32(cx, 0xBD400000u | (rbase << 5) | 0u);
                    emit32(cx, 0xBD400000u | ((((uint32_t)st / 4u) & 0xFFFu) << 10) | (rbase << 5) | 1u);
                    emit32(cx, 0xBD400000u | ((((uint32_t)(st * 2u) / 4u) & 0xFFFu) << 10) | (rbase << 5) | 2u);
                    emit32(cx, 0xBD400000u | ((((uint32_t)(st * 3u) / 4u) & 0xFFFu) << 10) | (rbase << 5) | 3u);
                } else {
                    emit32(cx, 0xBD400000u | (rbase << 5) | 0u);
                    emit_mov_imm64(cx, 10, st);
                    emit32(cx, enc_add_reg(true, 11, rbase, 10));
                    emit32(cx, 0xBD400000u | (11u << 5) | 1u);
                    emit32(cx, enc_add_reg(true, 11, 11, 10));
                    emit32(cx, 0xBD400000u | (11u << 5) | 2u);
                    emit32(cx, enc_add_reg(true, 11, 11, 10));
                    emit32(cx, 0xBD400000u | (11u << 5) | 3u);
                }
                emit32(cx, 0x4E803800u | (1u << 16) | (0u << 5) | 0u); /* ZIP1 V0.4S, V0.4S, V1.4S */
                emit32(cx, 0x4E803800u | (3u << 16) | (2u << 5) | 2u); /* ZIP1 V2.4S, V2.4S, V3.4S */
                emit32(cx, 0x4EC03800u | (2u << 16) | (0u << 5) | qd); /* ZIP1 Vd.2D, V0.2D, V2.2D */
                v128_commit(cx, qd, in->dst);
                break;
            }
            case LI_VADDV: {
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                if (in->ty == LT_I64) {
                    emit32(cx, 0x5EF1B800u | (qa << 5) | 0u); /* ADDP D0, Va.2D */
                    emit32(cx, 0x9E660000u | (0u << 5) | rd); /* FMOV Xd, D0 */
                } else if (in->ty == LT_I32) {
                    emit32(cx, 0x4EB1B800u | (qa << 5) | 0u); /* ADDV S0, Va.4S */
                    emit32(cx, 0x1E260000u | (0u << 5) | rd); /* FMOV Wd, S0 */
                } else if (in->ty == LT_I16) {
                    emit32(cx, 0x4E71B800u | (qa << 5) | 0u); /* ADDV H0, Va.8H */
                    emit32(cx, 0x0E023C00u | (0u << 5) | rd); /* UMOV Wd, V0.H[0] */
                } else {
                    emit32(cx, 0x4E31B800u | (qa << 5) | 0u); /* ADDV B0, Va.16B */
                    emit32(cx, 0x0E013C00u | (0u << 5) | rd); /* UMOV Wd, V0.B[0] */
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_VDUP: {
                if (v_dup_src[in->dst] && !v_dup_needed[in->dst]) break;
                uint32_t qd = v128_dst(cx, 0, in->dst);
                if (in->src_ty == LT_I32) {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    emit32(cx, 0x4E040C00u | (ra << 5) | qd); /* DUP Vd.4S, Wn */
                } else if (in->src_ty == LT_I8) {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    emit32(cx, 0x4E010C00u | (ra << 5) | qd); /* DUP Vd.16B, Wn */
                } else {
                    bool is_f64 = (in->src_ty == LT_F64);
                    uint32_t fa = fp_in(cx, 0, in->a, is_f64);
                    emit32(cx, (is_f64 ? 0x4E080400u : 0x4E040400u) | (fa << 5) | qd);
                }
                v128_commit(cx, qd, in->dst);
                break;
            }
            case LI_VFSQRT:
            case LI_VFABS:
            case LI_VFFLOOR: {
                bool is_f64 = (in->src_ty == LT_F64);
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t qd = v128_dst(cx, 0, in->dst);
                uint32_t vop = in->op == LI_VFSQRT  ? (is_f64 ? 0x6EE1F800u : 0x6EA1F800u)
                             : in->op == LI_VFABS   ? (is_f64 ? 0x4EE0F800u : 0x4EA0F800u)
                                                    : (is_f64 ? 0x4E619800u : 0x4E219800u);
                emit32(cx, vop | (qa << 5) | qd);
                v128_commit(cx, qd, in->dst);
                break;
            }
            case LI_VFADD:
            case LI_VFSUB:
            case LI_VFMUL:
            case LI_VFDIV:
            case LI_VZIP1:
            case LI_VZIP2:
            case LI_VFMIN:
            case LI_VFMAX: {
                bool is_f64 = (in->src_ty == LT_F64);
                if (in->op == LI_VFMUL &&
                    ((v_dup_src[in->a] && !v_dup_needed[in->a]) ||
                     (v_dup_src[in->b] && !v_dup_needed[in->b]))) {
                    bool a_sc = (v_dup_src[in->a] && !v_dup_needed[in->a]);
                    uint32_t fm = cx->vreg_freg[a_sc ? v_dup_src[in->a] : v_dup_src[in->b]] - 1u;
                    uint32_t qn = v128_in(cx, 0, a_sc ? in->b : in->a);
                    uint32_t qd = v128_dst(cx, 0, in->dst);
                    /* FMUL Vd.4S, Vn.4S, Vm.S[0] (0x4F809000) / .2D, Vm.D[0] (0x4FC09000) */
                    emit32(cx, (is_f64 ? 0x4FC09000u : 0x4F809000u) | (fm << 16) | (qn << 5) | qd);
                    v128_commit(cx, qd, in->dst);
                    break;
                }
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t qb = v128_in(cx, 1, in->b);
                uint32_t qd = v128_dst(cx, 0, in->dst);
                uint32_t vop = in->op == LI_VFADD ? (is_f64 ? 0x4E60D400u : 0x4E20D400u)
                             : in->op == LI_VFSUB ? (is_f64 ? 0x4EE0D400u : 0x4EA0D400u)
                             : in->op == LI_VFMUL ? (is_f64 ? 0x6E60DC00u : 0x6E20DC00u)
                             : in->op == LI_VFDIV ? (is_f64 ? 0x6E60FC00u : 0x6E20FC00u)
                             : in->op == LI_VZIP1 ? (is_f64 ? 0x4EC03800u : 0x4E803800u)
                             : in->op == LI_VZIP2 ? (is_f64 ? 0x4EC07800u : 0x4E807800u)
                             : in->op == LI_VFMIN ? (is_f64 ? 0x4EE0F400u : 0x4EA0F400u)
                                                  : (is_f64 ? 0x4E60F400u : 0x4E20F400u);
                emit32(cx, vop | (qb << 16) | (qa << 5) | qd);
                v128_commit(cx, qd, in->dst);
                break;
            }
            case LI_VFMLA:
            case LI_VFMLS: {
                bool is_f64 = (in->src_ty == LT_F64);
                LirVReg cv = f->call_args.items[in->first_arg];
                if ((v_dup_src[in->a] && !v_dup_needed[in->a]) ||
                    (v_dup_src[in->b] && !v_dup_needed[in->b])) {
                    bool a_sc = (v_dup_src[in->a] && !v_dup_needed[in->a]);
                    uint32_t fm = cx->vreg_freg[a_sc ? v_dup_src[in->a] : v_dup_src[in->b]] - 1u;
                    uint32_t qn = v128_in(cx, 1, a_sc ? in->b : in->a);
                    uint32_t qc = v128_in(cx, 0, cv);
                    uint32_t qd = v128_dst(cx, 0, in->dst);
                    uint32_t out_q = (qd == qn || qd == fm) ? 3u : qd;
                    if (out_q != qc) emit_q_mov(cx, out_q, qc);
                    uint32_t vop = (in->op == LI_VFMLA)
                        ? (is_f64 ? 0x4FC01000u : 0x4F801000u)
                        : (is_f64 ? 0x4FC05000u : 0x4F805000u);
                    emit32(cx, vop | (fm << 16) | (qn << 5) | out_q);
                    v128_commit(cx, out_q, in->dst);
                    break;
                }
                uint32_t qa = v128_in(cx, 1, in->a);
                uint32_t qb = v128_in(cx, 2, in->b);
                uint32_t qc = v128_in(cx, 0, cv);
                uint32_t qd = v128_dst(cx, 0, in->dst);
                uint32_t out_q = (qd == qa || qd == qb) ? 3u : qd;
                if (out_q != qc) emit_q_mov(cx, out_q, qc);
                uint32_t vop = (in->op == LI_VFMLA)
                    ? (is_f64 ? 0x4E60CC00u : 0x4E20CC00u)
                    : (is_f64 ? 0x4EE0CC00u : 0x4EA0CC00u);
                emit32(cx, vop | (qb << 16) | (qa << 5) | out_q);
                v128_commit(cx, out_q, in->dst);
                break;
            }
            case LI_SHA256H:
            case LI_SHA256H2:
            case LI_SHA256SU1:
            case LI_SHA512H:
            case LI_SHA512H2:
            case LI_SHA512SU1: {
                LirVReg cv = f->call_args.items[in->first_arg];
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t qb = v128_in(cx, 1, in->b);
                uint32_t qc = v128_in(cx, 2, cv);
                uint32_t qd = v128_dst(cx, 0, in->dst);
                uint32_t out_q = (qd == qb || qd == qc) ? 3u : qd;
                if (out_q != qa) emit_q_mov(cx, out_q, qa);
                uint32_t vop = in->op == LI_SHA256H   ? 0x5E004000u
                             : in->op == LI_SHA256H2  ? 0x5E005000u
                             : in->op == LI_SHA256SU1 ? 0x5E006000u
                             : in->op == LI_SHA512H   ? 0xCE608000u
                             : in->op == LI_SHA512H2  ? 0xCE608400u
                                                      : 0xCE608800u;
                emit32(cx, vop | (qc << 16) | (qb << 5) | out_q);
                v128_commit(cx, out_q, in->dst);
                break;
            }
            case LI_SHA256SU0:
            case LI_SHA512SU0: {
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t qb = v128_in(cx, 1, in->b);
                uint32_t qd = v128_dst(cx, 0, in->dst);
                uint32_t out_q = (qd == qb) ? 3u : qd;
                if (out_q != qa) emit_q_mov(cx, out_q, qa);
                uint32_t vop = (in->op == LI_SHA256SU0) ? 0x5E282800u : 0xCEC08000u;
                emit32(cx, vop | (qb << 5) | out_q);
                v128_commit(cx, out_q, in->dst);
                break;
            }
            case LI_VEXT8: {
                uint32_t qa = v128_in(cx, 0, in->a);
                uint32_t qb = v128_in(cx, 1, in->b);
                uint32_t qd = v128_dst(cx, 0, in->dst);
                emit32(cx, 0x6E004000u | (qb << 16) | (qa << 5) | qd); /* EXT Vd.16B, Va.16B, Vb.16B, #8 */
                v128_commit(cx, qd, in->dst);
                break;
            }
            case LI_VF_BINOP: {
                LirVReg arg_b = f->call_args.items[in->first_arg];
                bool is_f64 = (in->ty == LT_F64);
                bool b_scalar = (in->src_ty != 0);
                uint32_t nchunks = (!is_f64 && in->imm == 8) ? 2u : 1u;
                uint32_t ra = vreg_in(cx, 10, in->b);
                if (nchunks == 2) {
                    emit32(cx, 0xAD400000u | (1u << 10) | (ra << 5) | 0u); /* LDP Q0, Q1, [Xa] */
                } else {
                    emit32(cx, 0x3DC00000u | (ra << 5) | 0u); /* LDR Q0, [Xa] */
                }
                if (b_scalar) {
                    uint32_t fb = fp_in(cx, 2, arg_b, is_f64);
                    /* DUP V2.2D, Vb.D[0] (0x4E080400) or DUP V2.4S, Vb.S[0] (0x4E040400) */
                    emit32(cx, (is_f64 ? 0x4E080400u : 0x4E040400u) | (fb << 5) | 2u);
                    if (nchunks == 2)
                        emit32(cx, (is_f64 ? 0x4E080400u : 0x4E040400u) | (fb << 5) | 3u);
                } else {
                    uint32_t rb = vreg_in(cx, 11, arg_b);
                    if (nchunks == 2)
                        emit32(cx, 0xAD400000u | (3u << 10) | (rb << 5) | 2u); /* LDP Q2, Q3, [Xb] */
                    else
                        emit32(cx, 0x3DC00000u | (rb << 5) | 2u); /* LDR Q2, [Xb] */
                }
                uint32_t vop = in->cond == 0 ? (is_f64 ? 0x4E60D400u : 0x4E20D400u) /* FADD.2D/4S */
                             : in->cond == 1 ? (is_f64 ? 0x4EE0D400u : 0x4EA0D400u) /* FSUB.2D/4S */
                             : in->cond == 2 ? (is_f64 ? 0x6E60DC00u : 0x6E20DC00u) /* FMUL.2D/4S */
                                             : (is_f64 ? 0x6E60FC00u : 0x6E20FC00u);/* FDIV.2D/4S */
                for (uint32_t c = 0; c < nchunks; c++)
                    emit32(cx, vop | ((2u + c) << 16) | (c << 5) | c);
                uint32_t rd = vreg_in(cx, 9, in->a);
                if (nchunks == 2)
                    emit32(cx, 0xAD000000u | (1u << 10) | (rd << 5) | 0u); /* STP Q0, Q1, [Xd] */
                else
                    emit32(cx, 0x3D800000u | (rd << 5) | 0u); /* STR Q0, [Xd] */
                break;
            }
            case LI_V16_BINOP: {
                LirVReg arg_b = f->call_args.items[in->first_arg];
                bool b_scalar = (in->src_ty != 0);
                uint32_t nchunks = (in->imm == 32) ? 2u : 1u;
                bool skip_store = (in->a && v16_vslot[in->a] != UINT32_MAX && v16_slot_ok[v16_vslot[in->a]]);
                /* Look up operand A in qcache, else load into v16..v31 and cache it. */
                uint8_t aq[2] = { 0, 0 };
                bool a_hit = false;
                for (uint32_t k = 0; k < nqcache; k++) {
                    if (qcache[k].ptr == in->b && qcache[k].nchunks == nchunks) {
                        aq[0] = qcache[k].q0; aq[1] = qcache[k].q1; a_hit = true; break;
                    }
                }
                if (!a_hit) {
                    uint32_t ra_ptr = vreg_in(cx, 10, in->b);
                    if (qnext + nchunks <= 32 && nqcache < 16) {
                        aq[0] = qnext++; aq[1] = (nchunks == 2) ? qnext++ : 0;
                        qcache[nqcache++] = (QCacheEnt){ .ptr = in->b, .q0 = aq[0], .q1 = aq[1], .nchunks = (uint8_t)nchunks };
                    } else {
                        aq[0] = 0; aq[1] = 0;
                    }
                    if (nchunks == 2 && aq[0] != aq[1]) {
                        emit32(cx, 0xAD400000u | ((uint32_t)aq[1] << 10) | (ra_ptr << 5) | aq[0]); /* LDP Q0, Q1, [Xa] */
                    } else {
                        for (uint32_t c = 0; c < nchunks; c++)
                            emit32(cx, 0x3DC00000u | (c << 10) | (ra_ptr << 5) | aq[c]); /* LDR Qt, [Xa, #c*16] */
                    }
                }
                /* Operand B: scalar DUP into V1, or vector lookup/load. */
                uint8_t bq[2] = { 1, 1 };
                if (b_scalar) {
                    uint8_t hd = (v16_dup_vreg && v16_vreg_src_slot && arg_b && arg_b <= f->nvregs &&
                                  v16_vreg_src_slot[arg_b] != UINT32_MAX)
                                 ? v16_dup_vreg[v16_vreg_src_slot[arg_b]] : 0;
                    if (hd) {
                        bq[0] = hd; bq[1] = hd;
                    } else if (v_is_imm[arg_b] && v_imm_val[arg_b] <= 255) {
                        uint32_t imm8 = (uint32_t)v_imm_val[arg_b];
                        /* MOVI V1.16B, #imm8 (no GPR materialization or cross-domain DUP!). */
                        emit32(cx, 0x4F00E401u | ((imm8 >> 5) << 16) | ((imm8 & 0x1Fu) << 5));
                    } else {
                        uint32_t rb = vreg_in(cx, 11, arg_b);
                        emit32(cx, 0x4E010C01u | (rb << 5)); /* DUP V1.16B, Wb */
                    }
                } else {
                    bool b_hit = false;
                    for (uint32_t k = 0; k < nqcache; k++) {
                        if (qcache[k].ptr == arg_b && qcache[k].nchunks == nchunks) {
                            bq[0] = qcache[k].q0; bq[1] = qcache[k].q1; b_hit = true; break;
                        }
                    }
                    if (!b_hit) {
                        uint32_t rb = vreg_in(cx, 11, arg_b);
                        if (qnext + nchunks <= 32 && nqcache < 16) {
                            bq[0] = qnext++; bq[1] = (nchunks == 2) ? qnext++ : 1;
                            qcache[nqcache++] = (QCacheEnt){ .ptr = arg_b, .q0 = bq[0], .q1 = bq[1], .nchunks = (uint8_t)nchunks };
                        } else {
                            bq[0] = 1; bq[1] = 1;
                        }
                        for (uint32_t c = 0; c < nchunks; c++)
                            emit32(cx, 0x3DC00000u | (c << 10) | (rb << 5) | bq[c]); /* LDR Qt, [Xb, #c*16] */
                    }
                }
                /* Allocate destination NEON register(s) in v16..v31 and cache them. */
                uint8_t dq[2] = { 0, 0 };
                bool d_cached = false;
                for (uint32_t k = 0; k < nqcache; k++) {
                    if (qcache[k].ptr == in->a && qcache[k].nchunks == nchunks) {
                        dq[0] = qcache[k].q0; dq[1] = qcache[k].q1; d_cached = true; break;
                    }
                }
                if (!d_cached && qnext + nchunks <= 32 && nqcache < 16) {
                    dq[0] = qnext++; dq[1] = (nchunks == 2) ? qnext++ : 0;
                    qcache[nqcache++] = (QCacheEnt){ .ptr = in->a, .q0 = dq[0], .q1 = dq[1], .nchunks = (uint8_t)nchunks };
                } else if (!d_cached) {
                    skip_store = false; /* no free reg in v16..v31; must store via V0 */
                }
                if (skip_store && in->a && v16_vslot[in->a] != UINT32_MAX) {
                    uint32_t ds = v16_vslot[in->a];
                    v16_slot_q0[ds] = dq[0];
                    v16_slot_q1[ds] = dq[1];
                    v16_slot_nc[ds] = (uint8_t)nchunks;
                }
                bool raw_m = (skip_store && in->a && v16_vslot[in->a] != UINT32_MAX && v16_raw_mask[v16_vslot[in->a]]);
                uint32_t rd_ptr = skip_store ? 0 : vreg_in(cx, 9, in->a);
                for (uint32_t c = 0; c < nchunks; c++) {
                    uint32_t vn = aq[c], vm = bq[c], vd = dq[c];
                    switch (in->cond) {
                    case 0: emit32(cx, 0x4E201C00u | (vm << 16) | (vn << 5) | vd); break; /* AND */
                    case 1: emit32(cx, 0x4EA01C00u | (vm << 16) | (vn << 5) | vd); break; /* ORR */
                    case 2: emit32(cx, 0x6E201C00u | (vm << 16) | (vn << 5) | vd); break; /* EOR */
                    case 3: emit32(cx, 0x4E208400u | (vm << 16) | (vn << 5) | vd); break; /* ADD */
                    case 4: emit32(cx, 0x6E208400u | (vm << 16) | (vn << 5) | vd); break; /* SUB */
                    case 5: emit32(cx, 0x6E208C00u | (vm << 16) | (vn << 5) | vd); if (!raw_m) emit32(cx, 0x6F090400u | (vd << 5) | vd); break; /* CMEQ */
                    case 6: emit32(cx, 0x6E208C00u | (vm << 16) | (vn << 5) | vd); emit32(cx, 0x6E205800u | (vd << 5) | vd); if (!raw_m) emit32(cx, 0x6F090400u | (vd << 5) | vd); break;
                    case 7: emit32(cx, 0x6E203C00u | (vm << 16) | (vn << 5) | vd); if (!raw_m) emit32(cx, 0x6F090400u | (vd << 5) | vd); break; /* CMHS */
                    case 8: emit32(cx, 0x6E203400u | (vm << 16) | (vn << 5) | vd); if (!raw_m) emit32(cx, 0x6F090400u | (vd << 5) | vd); break; /* CMHI */
                    case 9: emit32(cx, 0x6E203C00u | (vn << 16) | (vm << 5) | vd); if (!raw_m) emit32(cx, 0x6F090400u | (vd << 5) | vd); break; /* CMHS(b,a) */
                    case 10: emit32(cx, 0x6E203400u | (vn << 16) | (vm << 5) | vd); if (!raw_m) emit32(cx, 0x6F090400u | (vd << 5) | vd); break; /* CMHI(b,a) */
                    default: break;
                    }
                    if (!skip_store)
                        emit32(cx, 0x3D800000u | (c << 10) | (rd_ptr << 5) | vd); /* STR Qt, [Xd, #c*16] */
                }
                break;
            }
            case LI_V16_ANY:
            case LI_V16_ALL: {
                uint32_t nchunks = (in->imm == 32) ? 2u : 1u;
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                uint8_t aq[2] = { 0, 1 };
                bool a_hit = false;
                for (uint32_t k = 0; k < nqcache; k++) {
                    if (qcache[k].ptr == in->a && qcache[k].nchunks == nchunks) {
                        aq[0] = qcache[k].q0; aq[1] = qcache[k].q1; a_hit = true; break;
                    }
                }
                if (!a_hit && in->a && v16_vslot[in->a] != UINT32_MAX &&
                    v16_slot_ok[v16_vslot[in->a]] && v16_slot_nc[v16_vslot[in->a]] == nchunks) {
                    uint32_t ss = v16_vslot[in->a];
                    aq[0] = v16_slot_q0[ss]; aq[1] = v16_slot_q1[ss]; a_hit = true;
                }
                if (!a_hit) {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    emit32(cx, 0x3DC00000u | (ra << 5) | 0u); /* LDR Q0, [Xa] */
                    if (nchunks == 2)
                        emit32(cx, 0x3DC00400u | (ra << 5) | 1u); /* LDR Q1, [Xa, #16] */
                }
                uint32_t vn = aq[0];
                if (nchunks == 2) {
                    emit32(cx, (in->op == LI_V16_ANY ? 0x4EA01C00u : 0x4E201C00u) | ((uint32_t)aq[1] << 16) | (vn << 5) | 0u);
                    vn = 0;
                }
                emit32(cx, (in->op == LI_V16_ANY ? 0x6E30A800u : 0x6E31A800u) | (vn << 5) | 0u); /* UMAXV / UMINV B0, Vn.16B */
                emit32(cx, 0x1E260000u | rd); /* FMOV Wd, S0 */
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_V16_BITMASK: {
                uint32_t nchunks = (in->imm == 32) ? 2u : 1u;
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                uint8_t aq[2] = { 0, 0 };
                bool a_hit = false;
                for (uint32_t k = 0; k < nqcache; k++) {
                    if (qcache[k].ptr == in->a && qcache[k].nchunks == nchunks) {
                        aq[0] = qcache[k].q0; aq[1] = qcache[k].q1; a_hit = true; break;
                    }
                }
                if (!a_hit && in->a && v16_vslot[in->a] != UINT32_MAX &&
                    v16_slot_ok[v16_vslot[in->a]] && v16_slot_nc[v16_vslot[in->a]] == nchunks) {
                    uint32_t ss = v16_vslot[in->a];
                    aq[0] = v16_slot_q0[ss]; aq[1] = v16_slot_q1[ss]; a_hit = true;
                }
                bool raw_m = (a_hit && in->a && v16_vslot[in->a] != UINT32_MAX && v16_raw_mask[v16_vslot[in->a]]);
                uint32_t ra = a_hit ? 0 : vreg_in(cx, 9, in->a);
                emit_mov_imm64(cx, 16, 0x8040201008040201ULL);
                emit32(cx, 0x4E080E02u); /* DUP V2.2D, X16 */
                /* Chunk 0: bytes 0..15 */
                if (raw_m) {
                    emit32(cx, 0x4E221C00u | ((uint32_t)aq[0] << 5) | 0u); /* AND V0.16B, Vaq0.16B, V2.16B */
                } else {
                    if (a_hit) emit32(cx, 0x6E20B800u | ((uint32_t)aq[0] << 5) | 0u); /* NEG V0, Vaq0 */
                    else {
                        emit32(cx, 0x3DC00000u | (ra << 5) | 0u); /* LDR Q0, [Xa] */
                        emit32(cx, 0x6E20B800u); /* NEG V0, V0 */
                    }
                    emit32(cx, 0x4E221C00u); /* AND V0.16B, V0.16B, V2.16B */
                }
                emit32(cx, 0x0E31B801u); /* ADDV B1, V0.8B */
                emit32(cx, 0x6E004000u); /* EXT V0.16B, V0.16B, V0.16B, #8 */
                emit32(cx, 0x0E31B800u); /* ADDV B0, V0.8B */
                emit32(cx, 0x0E013C2Au); /* UMOV W10, V1.B[0] */
                emit32(cx, 0x0E013C0Bu); /* UMOV W11, V0.B[0] */
                if (nchunks == 2) {
                    emit32(cx, 0xAA0B2150u); /* ORR X16, X10, X11, LSL #8 */
                    if (raw_m) {
                        emit32(cx, 0x4E221C00u | ((uint32_t)aq[1] << 5) | 0u); /* AND V0.16B, Vaq1.16B, V2.16B */
                    } else {
                        if (a_hit) emit32(cx, 0x6E20B800u | ((uint32_t)aq[1] << 5) | 0u); /* NEG V0, Vaq1 */
                        else {
                            emit32(cx, 0x3DC00400u | (ra << 5) | 0u); /* LDR Q0, [Xa, #16] */
                            emit32(cx, 0x6E20B800u); /* NEG V0, V0 */
                        }
                        emit32(cx, 0x4E221C00u); /* AND V0.16B, V0.16B, V2.16B */
                    }
                    emit32(cx, 0x0E31B801u); /* ADDV B1, V0.8B */
                    emit32(cx, 0x6E004000u); /* EXT V0.16B, V0.16B, V0.16B, #8 */
                    emit32(cx, 0x0E31B800u); /* ADDV B0, V0.8B */
                    emit32(cx, 0x0E013C2Au); /* UMOV W10, V1.B[0] */
                    emit32(cx, 0x0E013C0Bu); /* UMOV W11, V0.B[0] */
                    emit32(cx, 0xAA0B214Au); /* ORR X10, X10, X11, LSL #8 */
                    emit32(cx, 0xAA0A4200u | rd); /* ORR Xd, X16, X10, LSL #16 */
                } else {
                    emit32(cx, 0xAA0B2140u | rd); /* ORR Xd, X10, X11, LSL #8 */
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_CHECK_BOUNDS: {
                if (v_is_imm[in->a] && !v_is_imm[in->b]) {
                    uint32_t rb = vreg_in(cx, 10, in->b);
                    emit32(cx, enc_subs_imm(true, 31, rb, (uint32_t)v_imm_val[in->a]));
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x9, /* B.LS .Ltrap (rb <= imm) */
                        .file_id = in->file_id, .line = in->line, .panic_kind = "index-out-of-bounds",
                    }));
                    emit32(cx, enc_b_cond(0x9, 0));
                } else {
                    uint32_t ra = vreg_in(cx, 9, in->a);
                    if (v_is_imm[in->b]) {
                        emit32(cx, enc_subs_imm(true, 31, ra, (uint32_t)v_imm_val[in->b]));
                    } else {
                        uint32_t rb = vreg_in(cx, 10, in->b);
                        emit32(cx, enc_subs_reg(true, 31, ra, rb));
                    }
                    vec_push(&cx->c->arena, &traps, ((TrapFix){
                        .inst_off = cur_off(cx), .kind = 0, .cond_or_reg = 0x2, /* B.HS .Ltrap (ra >= rb) */
                        .file_id = in->file_id, .line = in->line, .panic_kind = "index-out-of-bounds",
                    }));
                    emit32(cx, enc_b_cond(0x2, 0));
                }
                break;
            }
            case LI_CHECK_SOME: {
                uint32_t ra = vreg_in(cx, 9, in->a);
                vec_push(&cx->c->arena, &traps, ((TrapFix){
                    .inst_off = cur_off(cx), .kind = 1, .cond_or_reg = (uint8_t)ra, /* CBZ Wa, .Ltrap */
                    .file_id = in->file_id, .line = in->line, .panic_kind = "unwrap-null",
                }));
                emit32(cx, enc_cbz(false, ra, 0));
                break;
            }
            case LI_SELECT: {
                LirVReg cv = f->call_args.items[in->first_arg];
                uint32_t sel_cond = 0x1; /* NE */
                if (sel_fused_v && cv == sel_fused_v) {
                    sel_cond = sel_fused_cond;
                    sel_fused_v = 0;
                } else {
                    sel_fused_v = 0;
                    uint32_t rc = vreg_in(cx, 11, cv);
                    if (v_zext8[cv]) {
                        emit32(cx, enc_subs_imm(false, 31, rc, 0));
                    } else {
                        uint32_t enc = 0;
                        enc_and_imm(false, 31, rc, 0xFFu, &enc);
                        emit32(cx, enc | 0x60000000u); /* TST Wc, #0xFF */
                    }
                }
                if (in->ty == LT_F32 || in->ty == LT_F64) {
                    bool is_f64 = (in->ty == LT_F64);
                    uint32_t fa = fp_in(cx, 0, in->a, is_f64);
                    uint32_t fb = fp_in(cx, 1, in->b, is_f64);
                    uint32_t fd = fp_dst(cx, 0, in->dst);
                    emit32(cx, (is_f64 ? 0x1E600C00u : 0x1E200C00u) | (fb << 16) | (sel_cond << 12) | (fa << 5) | fd); /* FCSEL */
                    fp_commit(cx, fd, in->dst, is_f64);
                    break;
                }
                uint32_t rd = vreg_dst(cx, 9, in->dst);
                if (v_is_imm[in->a] && v_imm_val[in->a] == 1 && v_is_imm[in->b] && v_imm_val[in->b] == 0) {
                    emit32(cx, enc_cset(rd, sel_cond));
                } else if (v_is_imm[in->a] && v_imm_val[in->a] == 0 && v_is_imm[in->b] && v_imm_val[in->b] == 1) {
                    emit32(cx, enc_cset(rd, sel_cond ^ 1u));
                } else {
                    uint32_t ra = (v_is_imm[in->a] && v_imm_val[in->a] == 0) ? 31u : vreg_in(cx, 9, in->a);
                    uint32_t rb = (v_is_imm[in->b] && v_imm_val[in->b] == 0) ? 31u : vreg_in(cx, 10, in->b);
                    emit32(cx, enc_csel(sf, rd, ra, rb, sel_cond));
                }
                vreg_commit(cx, rd, in->dst);
                break;
            }
            case LI_TRAP:
                emit32(cx, enc_brk(1));
                break;
            default:
                return false;
            }
            if (cx->obj->relocs.len != sched_relocs || fixes.len != sched_fixes || traps.len != sched_traps) {
                arm64_sched_region(cx, sched_start, inst_start_off);
                sched_start = cur_off(cx);
                sched_relocs = cx->obj->relocs.len;
                sched_fixes = fixes.len;
                sched_traps = traps.len;
            }
        }
        arm64_sched_region(cx, sched_start, cur_off(cx));

        if (did_tail_call) continue;
        const LirTerm *t = &bb->term;
        switch (t->kind) {
        case LTERM_JMP:
            if (t->target != next_bb) {
                vec_push(&cx->c->arena, &fixes, ((BranchFix){
                    .inst_off = cur_off(cx), .target_bb = t->target, .kind = 0, .reg = 0,
                }));
                emit32(cx, 0x14000000u);
            }
            break;
        case LTERM_BR: {
            if (fused_cmp_br) {
                const LirInst *cmp = &bb->insts.items[bb->insts.len - 1];
                bool op_sf = (cmp->src_ty == LT_I64 || cmp->src_ty == LT_PTR);
                bool sgn = (cmp->cond == LC_SLT || cmp->cond == LC_SLE ||
                            cmp->cond == LC_SGT || cmp->cond == LC_SGE);
                if (fused_tst_br) {
                    const LirInst *prev = &bb->insts.items[tst_idx];
                    uint32_t ra = vreg_in(cx, 9, prev->a);
                    uint64_t mask = v_imm_val[prev->b];
                    if (mask != 0 && (mask & (mask - 1u)) == 0 && nblks < 128) {
                        uint8_t bit = (uint8_t)__builtin_ctzll(mask);
                        bool br_z = (cmp->cond == LC_EQ);
                        if (t->target == next_bb) {
                            uint8_t k = (!br_z) ? 6u : 7u; /* TBZ / TBNZ */
                            vec_push(&cx->c->arena, &fixes, ((BranchFix){
                                .inst_off = cur_off(cx), .target_bb = t->other, .kind = k, .reg = (uint8_t)ra, .bit = bit,
                            }));
                            emit32(cx, 0x36000000u | ra);
                        } else {
                            uint8_t k = br_z ? 6u : 7u;
                            vec_push(&cx->c->arena, &fixes, ((BranchFix){
                                .inst_off = cur_off(cx), .target_bb = t->target, .kind = k, .reg = (uint8_t)ra, .bit = bit,
                            }));
                            emit32(cx, 0x36000000u | ra);
                            if (t->other != next_bb) {
                                vec_push(&cx->c->arena, &fixes, ((BranchFix){
                                    .inst_off = cur_off(cx), .target_bb = t->other, .kind = 0, .reg = 0,
                                }));
                                emit32(cx, 0x14000000u);
                            }
                        }
                        break;
                    }
                    uint32_t enc = 0;
                    enc_and_imm(op_sf, 31, ra, mask, &enc);
                    emit32(cx, enc | 0x60000000u); /* TST Xa, #mask (ANDS XZR, Xa, #mask) */
                } else if ((cmp->cond == LC_EQ || cmp->cond == LC_NE) &&
                           v_is_imm[cmp->b] && v_imm_val[cmp->b] == 0 &&
                           (cmp->src_ty == LT_I64 || cmp->src_ty == LT_PTR ||
                            cmp->src_ty == LT_I32 || (cmp->src_ty == LT_I8 && v_zext8[cmp->a]))) {
                    uint32_t ra = vreg_in(cx, 9, cmp->a);
                    bool br_z = (cmp->cond == LC_EQ);
                    if (t->target == next_bb) {
                        uint8_t k = (!br_z) ? (op_sf ? 5 : 3) : (op_sf ? 4 : 1);
                        vec_push(&cx->c->arena, &fixes, ((BranchFix){
                            .inst_off = cur_off(cx), .target_bb = t->other, .kind = k, .reg = (uint8_t)ra,
                        }));
                        emit32(cx, 0x34000000u | ra);
                    } else {
                        uint8_t k = br_z ? (op_sf ? 5 : 3) : (op_sf ? 4 : 1);
                        vec_push(&cx->c->arena, &fixes, ((BranchFix){
                            .inst_off = cur_off(cx), .target_bb = t->target, .kind = k, .reg = (uint8_t)ra,
                        }));
                        emit32(cx, 0x35000000u | ra);
                        if (t->other != next_bb) {
                            vec_push(&cx->c->arena, &fixes, ((BranchFix){
                                .inst_off = cur_off(cx), .target_bb = t->other, .kind = 0, .reg = 0,
                            }));
                            emit32(cx, 0x14000000u);
                        }
                    }
                    break;
                } else {
                    uint32_t ra = vreg_in(cx, 9, cmp->a);
                    if ((cmp->src_ty == LT_I32 || cmp->src_ty == LT_I64 || cmp->src_ty == LT_PTR) && v_is_imm[cmp->b]) {
                        emit32(cx, enc_subs_imm(op_sf, 31, ra, (uint32_t)v_imm_val[cmp->b]));
                    } else if ((cmp->src_ty == LT_I8 || cmp->src_ty == LT_I16) && !sgn && v_is_imm[cmp->b]) {
                        if (!(cmp->src_ty == LT_I8 && v_zext8[cmp->a])) {
                            emit_ext(cx, 9, ra, cmp->src_ty, false);
                            ra = 9;
                        }
                        uint32_t imm = (uint32_t)(v_imm_val[cmp->b] & (cmp->src_ty == LT_I8 ? 0xFFu : 0xFFFFu));
                        emit32(cx, enc_subs_imm(false, 31, ra, imm));
                    } else {
                        uint32_t rb = vreg_in(cx, 10, cmp->b);
                        if (cmp->src_ty == LT_I8 || cmp->src_ty == LT_I16) {
                            if (!(!sgn && cmp->src_ty == LT_I8 && v_zext8[cmp->a])) { emit_ext(cx, 9, ra, cmp->src_ty, sgn); ra = 9; }
                            if (!(!sgn && cmp->src_ty == LT_I8 && v_zext8[cmp->b])) { emit_ext(cx, 10, rb, cmp->src_ty, sgn); rb = 10; }
                        }
                        emit32(cx, enc_subs_reg(op_sf, 31, ra, rb));
                    }
                }
                uint32_t cc = lir_cond_to_arm64(cmp->cond);
                if (t->target == next_bb) {
                    vec_push(&cx->c->arena, &fixes, ((BranchFix){
                        .inst_off = cur_off(cx), .target_bb = t->other, .kind = 2,
                        .reg = (uint8_t)(cc ^ 1u),
                    }));
                    emit32(cx, 0x54000000u);
                } else {
                    vec_push(&cx->c->arena, &fixes, ((BranchFix){
                        .inst_off = cur_off(cx), .target_bb = t->target, .kind = 2,
                        .reg = (uint8_t)cc,
                    }));
                    emit32(cx, 0x54000000u);
                    if (t->other != next_bb) {
                        vec_push(&cx->c->arena, &fixes, ((BranchFix){
                            .inst_off = cur_off(cx), .target_bb = t->other, .kind = 0, .reg = 0,
                        }));
                        emit32(cx, 0x14000000u);
                    }
                }
                break;
            }
            if (reuse_cmp_flags) {
                uint32_t cc = lir_cond_to_arm64(reuse_cmp_cond);
                if (t->target == next_bb) {
                    vec_push(&cx->c->arena, &fixes, ((BranchFix){
                        .inst_off = cur_off(cx), .target_bb = t->other, .kind = 2,
                        .reg = (uint8_t)(cc ^ 1u),
                    }));
                    emit32(cx, 0x54000000u);
                } else {
                    vec_push(&cx->c->arena, &fixes, ((BranchFix){
                        .inst_off = cur_off(cx), .target_bb = t->target, .kind = 2,
                        .reg = (uint8_t)cc,
                    }));
                    emit32(cx, 0x54000000u);
                    if (t->other != next_bb) {
                        vec_push(&cx->c->arena, &fixes, ((BranchFix){
                            .inst_off = cur_off(cx), .target_bb = t->other, .kind = 0, .reg = 0,
                        }));
                        emit32(cx, 0x14000000u);
                    }
                }
                break;
            }
            uint32_t cr = vreg_in(cx, 9, t->val);
            if (t->target == next_bb) {
                vec_push(&cx->c->arena, &fixes, ((BranchFix){
                    .inst_off = cur_off(cx), .target_bb = t->other, .kind = 3, .reg = (uint8_t)cr,
                }));
                emit32(cx, 0x34000000u | cr);
            } else {
                vec_push(&cx->c->arena, &fixes, ((BranchFix){
                    .inst_off = cur_off(cx), .target_bb = t->target, .kind = 1, .reg = (uint8_t)cr,
                }));
                emit32(cx, 0x35000000u | cr);
                if (t->other != next_bb) {
                    vec_push(&cx->c->arena, &fixes, ((BranchFix){
                        .inst_off = cur_off(cx), .target_bb = t->other, .kind = 0, .reg = 0,
                    }));
                    emit32(cx, 0x14000000u);
                }
            }
            break;
        }
        case LTERM_RET:
            if (f->arm64_hfas && f->arm64_hfas->result.count) {
                emit_fp_addr(cx, 9, hfa_offsets[0]);
                emit_hfa_regs(cx, f->arm64_hfas->result, 0, 9, true);
            } else if (t->val && t->val2) {
                uint32_t r0 = vreg_in(cx, 9, t->val);
                uint32_t r1 = vreg_in(cx, 10, t->val2);
                if (r0 == 1 && r1 == 0) {
                    emit32(cx, enc_orr(true, 16, 31, 0));
                    emit32(cx, enc_orr(true, 0, 31, 1));
                    emit32(cx, enc_orr(true, 1, 31, 16));
                } else if (r1 == 0) {
                    emit32(cx, enc_orr(true, 1, 31, 0));
                    if (r0 != 0) emit32(cx, enc_orr(true, 0, 31, r0));
                } else {
                    if (r0 != 0) emit32(cx, enc_orr(true, 0, 31, r0));
                    if (r1 != 1) emit32(cx, enc_orr(true, 1, 31, r1));
                }
            } else if (t->val) {
                if (f->ret_ty == LT_F32 || f->ret_ty == LT_F64) {
                    bool is_f64 = (f->ret_ty == LT_F64);
                    uint32_t fa = fp_in(cx, 0, t->val, is_f64);
                    if (fa != 0) emit32(cx, enc_fmov_reg(is_f64, 0, fa));
                } else {
                    emit_load_vreg(cx, 0, t->val);
                }
            }
            if (do_shrink_wrap && is_fast_pre[bi]) {
                emit32(cx, 0xD65F03C0u); /* bare RET — prologue was skipped on fast path! */
                break;
            }
            if (cx->win_frame) {
                emit_win_epilogue(cx);
                emit32(cx, 0xD65F03C0u);
                break;
            }
            for (uint32_t k = 0; k < nsaved; k += 2) {
                uint32_t r0 = saved_regs[k];
                int32_t off = -16 * (int32_t)(k / 2 + 1);
                if (k + 1 < nsaved) {
                    uint32_t r1 = saved_regs[k + 1];
                    int32_t imm7 = off / 8;
                    emit32(cx, 0xA9400000u | (((uint32_t)imm7 & 0x7Fu) << 15) | (r1 << 10) | (29u << 5) | r0);
                } else {
                    emit32(cx, 0xF8400000u | (((uint32_t)off & 0x1FFu) << 12) | (29u << 5) | r0); /* LDUR */
                }
            }
            int32_t ret_fbase = -16 * (int32_t)((nsaved + 1u) / 2u);
            for (uint32_t k = 0; k < cx->nsaved_fregs; k += 2) {
                uint32_t f0 = cx->saved_fregs[k];
                int32_t off = ret_fbase - 16 * (int32_t)(k / 2 + 1);
                if (k + 1 < cx->nsaved_fregs) {
                    uint32_t f1 = cx->saved_fregs[k + 1];
                    int32_t imm7 = off / 8;
                    emit32(cx, 0x6D400000u | (((uint32_t)imm7 & 0x7Fu) << 15) | (f1 << 10) | (29u << 5) | f0);
                } else {
                    emit_fp_mem_ldur(cx, true, f0, 29, off);
                }
            }
            emit32(cx, 0x910003BFu);
            emit32(cx, 0xA8C17BFDu);
            emit32(cx, 0xD65F03C0u);
            break;
        case LTERM_UNREACHABLE:
            emit32(cx, enc_brk(2));
            break;
        default:
            break;
        }
    }

    emit_branch_and_trap_fixups(cx, bb_off, &fixes, &traps);

    if (cx->win_frame) {
        win_frame.size = cur_off(cx) - fstart;
        vec_push(&cx->c->arena, &cx->obj->win_frames, win_frame);
        cx->win_frame = NULL;
    }
    cx->obj->syms.items[sym_idx].size = cur_off(cx) - fstart;
    vec_push(&cx->c->arena, &cx->obj->func_spans, ((NativeFuncSpan){
        .start_off = fstart, .size = cur_off(cx) - fstart,
    }));
    return true;
}

static bool is_cold_helper_name(const char *name)
{
    if (!name) return false;
    return strncmp(name, "kdrop_", 6) == 0 ||
           strncmp(name, "kfmt_", 5) == 0 ||
           strncmp(name, "ktramp_", 7) == 0 ||
           strncmp(name, "kvtm_", 5) == 0 ||
           strncmp(name, "ktask_", 6) == 0;
}

static uint32_t fn_name_hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
    return h;
}

bool arm64_emit_program(Compiler *c, const TargetSpec *tgt, const LirProgram *lp, NativeObj *obj)
{
    memset(obj, 0, sizeof *obj);
    for (uint32_t i = 0; i < lp->rodata.len; i++)
        vec_push(&c->arena, &obj->rodata, lp->rodata.items[i]);
    for (uint32_t i = 0; i < lp->data.len; i++)
        vec_push(&c->arena, &obj->data, lp->data.items[i]);
    for (uint32_t i = 0; i < lp->debug_files.len; i++)
        vec_push(&c->arena, &obj->debug_files, lp->debug_files.items[i]);
    for (uint32_t i = 0; i < lp->debug_types.len; i++)
        vec_push(&c->arena, &obj->debug_types, lp->debug_types.items[i]);
    for (uint32_t i = 0; i < lp->debug_fields.len; i++)
        vec_push(&c->arena, &obj->debug_fields, lp->debug_fields.items[i]);
    for (uint32_t i = 0; i < lp->data_relocs.len; i++) {
        const LirDataReloc *dr = &lp->data_relocs.items[i];
        vec_push(&c->arena, &obj->data_relocs, ((NativeReloc){
            .offset = dr->offset, .kind = NREL_ARM64_UNSIGNED,
            .symbol = dr->symbol, .addend = dr->addend,
            .is_rodata = dr->is_rodata, .is_data = dr->is_data,
        }));
    }

    /* Call-graph DFS ordering within the hot kf_* partition (caller-callee co-location
     * for i-cache / ITLB locality), followed by cold helpers at the end of __TEXT,__text. */
    uint32_t nf = lp->funcs.len;
    uint32_t hcap = 16;
    while (hcap < nf * 2u) hcap <<= 1;
    uint32_t *htab = arena_alloc(&c->arena, hcap * sizeof *htab);
    for (uint32_t i = 0; i < hcap; i++) htab[i] = UINT32_MAX;
    for (uint32_t i = 0; i < nf; i++) {
        const char *nm = lp->funcs.items[i]->name;
        if (!nm) continue;
        uint32_t slot = fn_name_hash(nm) & (hcap - 1u);
        while (htab[slot] != UINT32_MAX) slot = (slot + 1u) & (hcap - 1u);
        htab[slot] = i;
    }

    bool *visited = arena_alloc(&c->arena, (nf + 1u) * sizeof *visited);
    memset(visited, 0, (nf + 1u) * sizeof *visited);
    uint32_t *order = arena_alloc(&c->arena, (nf + 1u) * sizeof *order);
    uint32_t norder = 0;
    uint32_t *stk = arena_alloc(&c->arena, (nf + 1u) * sizeof *stk);

    /* Seed DFS with bhop_main, then exported hot funcs, then any remaining hot funcs. */
    for (int phase = 0; phase < 3; phase++) {
        for (uint32_t i = 0; i < nf; i++) {
            if (visited[i] || is_cold_helper_name(lp->funcs.items[i]->name)) continue;
            const char *nm = lp->funcs.items[i]->name;
            if (phase == 0 && (!nm || strcmp(nm, "bhop_main") != 0)) continue;
            if (phase == 1 && !lp->funcs.items[i]->exported) continue;
            uint32_t sp = 0;
            visited[i] = true;
            stk[sp++] = i;
            while (sp > 0) {
                uint32_t u = stk[--sp];
                order[norder++] = u;
                const LirFunc *uf = lp->funcs.items[u];
                /* Collect direct hot callees in reverse so first-called lands right after u. */
                uint32_t base_sp = sp;
                for (uint32_t bi = 0; bi < uf->blocks.len; bi++) {
                    const LirBlock *bb = &uf->blocks.items[bi];
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op != LI_CALL || !in->callee || is_cold_helper_name(in->callee))
                            continue;
                        uint32_t slot = fn_name_hash(in->callee) & (hcap - 1u);
                        while (htab[slot] != UINT32_MAX) {
                            uint32_t cand = htab[slot];
                            if (strcmp(lp->funcs.items[cand]->name, in->callee) == 0) {
                                if (!visited[cand]) {
                                    visited[cand] = true;
                                    stk[sp++] = cand;
                                }
                                break;
                            }
                            slot = (slot + 1u) & (hcap - 1u);
                        }
                    }
                }
                /* Reverse newly pushed callees so first callee is popped next (true preorder DFS). */
                for (uint32_t lo = base_sp, hi = sp; lo + 1 < hi; lo++, hi--) {
                    uint32_t tmp = stk[lo]; stk[lo] = stk[hi - 1]; stk[hi - 1] = tmp;
                }
            }
        }
    }

    Arm64Cx cx = { .c = c, .tgt = tgt ? tgt : target_host(), .lp = lp, .obj = obj };
    for (uint32_t oi = 0; oi < norder; oi++) {
        if (!emit_func(&cx, lp->funcs.items[order[oi]]))
            return false;
    }
    for (uint32_t i = 0; i < nf; i++) {
        if (!is_cold_helper_name(lp->funcs.items[i]->name)) continue;
        if (!emit_func(&cx, lp->funcs.items[i]))
            return false;
    }
    return true;
}
