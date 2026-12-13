/* Post-regalloc ARM64 (AArch64) basic-block critical-path list scheduler.
 *
 * Operates on straight-line 32-bit machine-instruction regions containing no
 * branches, calls, traps, or relocations. Any unrecognized or side-effecting
 * instruction acts as a hard scheduling barrier, guaranteeing soundness.
 */
#include "arm64_internal.h"

typedef struct Arm64SchedInfo {
    uint32_t gpr_r;     /* bits 0..30 = x0..x30, bit 31 = SP */
    uint32_t gpr_w;
    uint32_t fpr_r;     /* bits 0..31 = v0..v31 */
    uint32_t fpr_w;
    int32_t mem_off;
    uint8_t mem_base;   /* 0..31 (31 = SP), 255 = unknown */
    uint8_t mem_size;   /* 1, 2, 4, 8, 16, 32 */
    uint8_t latency;
    bool mem_known_off;
    bool is_load;
    bool is_store;
    bool reads_nzcv;
    bool writes_nzcv;
    bool is_barrier;
} Arm64SchedInfo;

static inline uint32_t gpr_bit_zr(uint32_t r) { return (r < 31u) ? (1u << r) : 0u; }
static inline uint32_t gpr_bit_sp(uint32_t r) { return 1u << (r & 31u); }

static inline int32_t sext_bits(uint32_t v, uint32_t bits)
{
    uint32_t m = 1u << (bits - 1u);
    return (int32_t)((v ^ m) - m);
}

static Arm64SchedInfo decode_arm64(uint32_t w)
{
    Arm64SchedInfo in;
    memset(&in, 0, sizeof in);
    in.mem_base = 255u;
    in.latency = 1u;

    uint32_t op0 = (w >> 25) & 0xFu;

    /* 1. Data Processing - Immediate (100x) */
    if ((op0 & 0xEu) == 0x8u) {
        /* Add/Sub immediate: sf op S 10001 sh imm12 Rn Rd */
        if ((w & 0x1F000000u) == 0x11000000u) {
            bool s = ((w >> 29) & 1u) != 0;
            uint32_t rd = w & 31u;
            uint32_t rn = (w >> 5) & 31u;
            if (!s && rd == 31u) { in.is_barrier = true; return in; } /* SP write */
            in.gpr_r = gpr_bit_sp(rn);
            in.gpr_w = s ? gpr_bit_zr(rd) : gpr_bit_sp(rd);
            in.writes_nzcv = s;
            return in;
        }
        /* Logical immediate: sf opc 100100 N immr imms Rn Rd */
        if ((w & 0x1F800000u) == 0x12000000u) {
            uint32_t opc = (w >> 29) & 3u;
            uint32_t rd = w & 31u;
            uint32_t rn = (w >> 5) & 31u;
            if (opc != 3u && rd == 31u) { in.is_barrier = true; return in; } /* SP write */
            in.gpr_r = gpr_bit_zr(rn);
            in.gpr_w = (opc == 3u) ? gpr_bit_zr(rd) : gpr_bit_sp(rd);
            in.writes_nzcv = (opc == 3u);
            return in;
        }
        /* Move wide immediate (MOVN/MOVZ/MOVK): sf opc 100101 hw imm16 Rd */
        if ((w & 0x1F800000u) == 0x12800000u) {
            uint32_t opc = (w >> 29) & 3u;
            uint32_t rd = w & 31u;
            if (opc == 1u) { in.is_barrier = true; return in; }
            in.gpr_w = gpr_bit_zr(rd);
            if (opc == 3u) in.gpr_r = gpr_bit_zr(rd); /* MOVK reads previous Rd */
            return in;
        }
        /* Bitfield (SBFM/BFM/UBFM): sf opc 100110 N immr imms Rn Rd */
        if ((w & 0x1F800000u) == 0x13000000u) {
            uint32_t opc = (w >> 29) & 3u;
            uint32_t rd = w & 31u;
            uint32_t rn = (w >> 5) & 31u;
            if (opc == 3u) { in.is_barrier = true; return in; }
            in.gpr_r = gpr_bit_zr(rn) | (opc == 1u ? gpr_bit_zr(rd) : 0u);
            in.gpr_w = gpr_bit_zr(rd);
            return in;
        }
        /* Extract (EXTR / ROR imm): sf 00 100111 N 0 Rm imms Rn Rd */
        if ((w & 0x7FA00000u) == 0x13800000u) {
            uint32_t rd = w & 31u;
            uint32_t rn = (w >> 5) & 31u;
            uint32_t rm = (w >> 16) & 31u;
            in.gpr_r = gpr_bit_zr(rn) | gpr_bit_zr(rm);
            in.gpr_w = gpr_bit_zr(rd);
            return in;
        }
        in.is_barrier = true;
        return in;
    }

    /* 2. Data Processing - Register (x101) */
    if ((op0 & 0x7u) == 0x5u) {
        uint32_t rd = w & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rm = (w >> 16) & 31u;
        /* Logical shifted register */
        if ((w & 0x1F000000u) == 0x0A000000u) {
            uint32_t opc = (w >> 29) & 3u;
            in.gpr_r = gpr_bit_zr(rn) | gpr_bit_zr(rm);
            in.gpr_w = gpr_bit_zr(rd);
            in.writes_nzcv = (opc == 3u);
            return in;
        }
        /* Add/Sub shifted register */
        if ((w & 0x1F200000u) == 0x0B000000u) {
            bool s = ((w >> 29) & 1u) != 0;
            in.gpr_r = gpr_bit_zr(rn) | gpr_bit_zr(rm);
            in.gpr_w = gpr_bit_zr(rd);
            in.writes_nzcv = s;
            return in;
        }
        /* Add/Sub extended register */
        if ((w & 0x1F200000u) == 0x0B200000u) {
            bool s = ((w >> 29) & 1u) != 0;
            if (!s && rd == 31u) { in.is_barrier = true; return in; }
            in.gpr_r = gpr_bit_sp(rn) | gpr_bit_zr(rm);
            in.gpr_w = s ? gpr_bit_zr(rd) : gpr_bit_sp(rd);
            in.writes_nzcv = s;
            return in;
        }
        /* Conditional select (CSEL/CSINC/CSINV/CSNEG) */
        if ((w & 0x1FE00800u) == 0x1A800000u) {
            in.gpr_r = gpr_bit_zr(rn) | gpr_bit_zr(rm);
            in.gpr_w = gpr_bit_zr(rd);
            in.reads_nzcv = true;
            return in;
        }
        /* Data processing 2-source (UDIV/SDIV/LSLV/LSRV/ASRV/RORV) */
        if ((w & 0x5FE00000u) == 0x1AC00000u) {
            uint32_t opcode = (w >> 10) & 0x3Fu;
            in.gpr_r = gpr_bit_zr(rn) | gpr_bit_zr(rm);
            in.gpr_w = gpr_bit_zr(rd);
            in.latency = (opcode <= 3u) ? 6u : 1u;
            return in;
        }
        /* Data processing 1-source (RBIT/REV/CLZ/CLS) */
        if ((w & 0x5FE00000u) == 0x5AC00000u) {
            in.gpr_r = gpr_bit_zr(rn);
            in.gpr_w = gpr_bit_zr(rd);
            return in;
        }
        /* Data processing 3-source (MADD/MSUB/SMADDL/UMADDL/SMULH/UMULH) */
        if ((w & 0x1F000000u) == 0x1B000000u) {
            uint32_t ra = (w >> 10) & 31u;
            in.gpr_r = gpr_bit_zr(rn) | gpr_bit_zr(rm) | gpr_bit_zr(ra);
            in.gpr_w = gpr_bit_zr(rd);
            in.latency = 3u;
            return in;
        }
        in.is_barrier = true;
        return in;
    }

    /* 3. Loads and Stores (x1x0) */
    if ((op0 & 0x5u) == 0x4u) {
        /* Unsigned-offset LDR/STR (GPR or FP/SIMD): sz 111 V 01 opc imm12 Rn Rt */
        if ((w & 0x3B000000u) == 0x39000000u) {
            uint32_t sz = (w >> 30) & 3u;
            bool v = ((w >> 26) & 1u) != 0;
            uint32_t opc = (w >> 22) & 3u;
            uint32_t imm12 = (w >> 10) & 0xFFFu;
            uint32_t rn = (w >> 5) & 31u;
            uint32_t rt = w & 31u;
            uint8_t bytes = (v && sz == 0 && (opc & 2u)) ? 16u : (uint8_t)(1u << sz);
            bool is_st = v ? ((opc & 1u) == 0u) : (opc == 0u);
            in.gpr_r = gpr_bit_sp(rn);
            if (is_st) {
                in.is_store = true;
                if (v) in.fpr_r = 1u << rt;
                else in.gpr_r |= gpr_bit_zr(rt);
            } else {
                in.is_load = true;
                if (v) in.fpr_w = 1u << rt;
                else in.gpr_w = gpr_bit_zr(rt);
                in.latency = 4u;
            }
            in.mem_base = (uint8_t)rn;
            in.mem_off = (int32_t)(imm12 * (uint32_t)bytes);
            in.mem_size = bytes;
            in.mem_known_off = true;
            return in;
        }
        /* Unscaled immediate LDUR/STUR (GPR or FP/SIMD): sz 111 V 00 opc 0 imm9 00 Rn Rt */
        if ((w & 0x3B200C00u) == 0x38000000u) {
            uint32_t sz = (w >> 30) & 3u;
            bool v = ((w >> 26) & 1u) != 0;
            uint32_t opc = (w >> 22) & 3u;
            int32_t imm9 = sext_bits((w >> 12) & 0x1FFu, 9u);
            uint32_t rn = (w >> 5) & 31u;
            uint32_t rt = w & 31u;
            uint8_t bytes = (v && sz == 0 && (opc & 2u)) ? 16u : (uint8_t)(1u << sz);
            bool is_st = v ? ((opc & 1u) == 0u) : (opc == 0u);
            in.gpr_r = gpr_bit_sp(rn);
            if (is_st) {
                in.is_store = true;
                if (v) in.fpr_r = 1u << rt;
                else in.gpr_r |= gpr_bit_zr(rt);
            } else {
                in.is_load = true;
                if (v) in.fpr_w = 1u << rt;
                else in.gpr_w = gpr_bit_zr(rt);
                in.latency = 4u;
            }
            in.mem_base = (uint8_t)rn;
            in.mem_off = imm9;
            in.mem_size = bytes;
            in.mem_known_off = true;
            return in;
        }
        /* Register-offset LDR/STR (GPR or FP/SIMD): sz 111 V 00 opc 1 Rm opt S 10 Rn Rt */
        if ((w & 0x3B200C00u) == 0x38200800u) {
            uint32_t sz = (w >> 30) & 3u;
            bool v = ((w >> 26) & 1u) != 0;
            uint32_t opc = (w >> 22) & 3u;
            uint32_t rm = (w >> 16) & 31u;
            uint32_t rn = (w >> 5) & 31u;
            uint32_t rt = w & 31u;
            bool is_st = v ? ((opc & 1u) == 0u) : (opc == 0u);
            (void)sz;
            in.gpr_r = gpr_bit_sp(rn) | gpr_bit_zr(rm);
            if (is_st) {
                in.is_store = true;
                if (v) in.fpr_r = 1u << rt;
                else in.gpr_r |= gpr_bit_zr(rt);
            } else {
                in.is_load = true;
                if (v) in.fpr_w = 1u << rt;
                else in.gpr_w = gpr_bit_zr(rt);
                in.latency = 4u;
            }
            in.mem_known_off = false;
            return in;
        }
        /* Signed-offset LDP/STP (no writeback): opc 101 V 010 L imm7 Rt2 Rn Rt */
        if ((w & 0x3B800000u) == 0x29000000u) {
            uint32_t opc = (w >> 30) & 3u;
            bool v = ((w >> 26) & 1u) != 0;
            bool is_ld = ((w >> 22) & 1u) != 0;
            int32_t imm7 = sext_bits((w >> 15) & 0x7Fu, 7u);
            uint32_t rt2 = (w >> 10) & 31u;
            uint32_t rn = (w >> 5) & 31u;
            uint32_t rt = w & 31u;
            if (!v && opc == 3u) { in.is_barrier = true; return in; }
            if (v && opc == 3u) { in.is_barrier = true; return in; }
            uint32_t esz = v ? (4u << opc) : (opc == 2u ? 8u : 4u);
            in.gpr_r = gpr_bit_sp(rn);
            if (is_ld) {
                in.is_load = true;
                if (v) in.fpr_w = (1u << rt) | (1u << rt2);
                else in.gpr_w = gpr_bit_zr(rt) | gpr_bit_zr(rt2);
                in.latency = 4u;
            } else {
                in.is_store = true;
                if (v) in.fpr_r = (1u << rt) | (1u << rt2);
                else in.gpr_r |= gpr_bit_zr(rt) | gpr_bit_zr(rt2);
            }
            in.mem_base = (uint8_t)rn;
            in.mem_off = imm7 * (int32_t)esz;
            in.mem_size = (uint8_t)(2u * esz);
            in.mem_known_off = true;
            return in;
        }
        in.is_barrier = true;
        return in;
    }

    /* 4. Advanced SIMD / Scalar FP / ARMv8 Crypto (x111) */
    if ((op0 & 0x7u) == 0x7u) {
        uint32_t rd = w & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rm = (w >> 16) & 31u;
        /* NEON 3-same (ADD/SUB/AND/ORR/EOR/FADD/FSUB/FMUL/FMLA/FMLS/BSL/etc.):
         * 0 Q U 01110 sz 1 Rm opcode 1 Rn Rd */
        if ((w & 0x9F200400u) == 0x0E200400u) {
            uint32_t opcode = (w >> 11) & 0x1Fu;
            bool u = ((w >> 29) & 1u) != 0;
            /* Conservative: accumulate/bitwise-select opcodes read Rd too. */
            bool reads_rd = (opcode == 0x19u /* FMLA/FMLS */) ||
                            (opcode == 0x12u /* MLA/MLS */) ||
                            (u && opcode == 0x03u /* BSL/BIT/BIF */);
            in.fpr_r = (1u << rn) | (1u << rm) | (reads_rd ? (1u << rd) : 0u);
            in.fpr_w = 1u << rd;
            in.latency = (opcode == 0x19u || opcode == 0x1Bu) ? 3u : 2u;
            return in;
        }
        /* NEON shift immediate (SHL/USHR/SSHR/SLI/SRI): 0 Q U 01111 immh immb opcode 1 Rn Rd */
        if ((w & 0x9F800400u) == 0x0F000400u && ((w >> 19) & 0xFu) != 0u) {
            uint32_t opcode = (w >> 11) & 0x1Fu;
            bool reads_rd = (opcode == 0x08u /* SRI */ || opcode == 0x0Au /* SLI */);
            in.fpr_r = (1u << rn) | (reads_rd ? (1u << rd) : 0u);
            in.fpr_w = 1u << rd;
            in.latency = 2u;
            return in;
        }
        /* NEON 2-reg misc (REV32/REV64/NOT/NEG/etc.): 0 Q U 01110 sz 10000 opcode 10 Rn Rd */
        if ((w & 0x9F3E0C00u) == 0x0E200800u) {
            in.fpr_r = 1u << rn;
            in.fpr_w = 1u << rd;
            in.latency = 2u;
            return in;
        }
        /* NEON DUP (general): 0 Q 0 01110000 imm5 0 0001 1 Rn Rd */
        if ((w & 0xBFE0FC00u) == 0x0E000C00u) {
            in.gpr_r = gpr_bit_zr(rn);
            in.fpr_w = 1u << rd;
            in.latency = 2u;
            return in;
        }
        /* NEON EXT: 0 Q 101110 000 Rm 0 imm4 0 Rn Rd */
        if ((w & 0xBFE08400u) == 0x2E000000u) {
            in.fpr_r = (1u << rn) | (1u << rm);
            in.fpr_w = 1u << rd;
            in.latency = 2u;
            return in;
        }
        /* ARMv8 SHA-256 3-reg (SHA256H / SHA256H2 / SHA256SU1) */
        if ((w & 0xFFE08C00u) == 0x5E000000u) {
            in.fpr_r = (1u << rd) | (1u << rn) | (1u << rm);
            in.fpr_w = 1u << rd;
            in.latency = 2u;
            return in;
        }
        /* ARMv8 SHA-256 2-reg (SHA256SU0) */
        if ((w & 0xFFFFFC00u) == 0x5E282800u) {
            in.fpr_r = (1u << rd) | (1u << rn);
            in.fpr_w = 1u << rd;
            in.latency = 2u;
            return in;
        }
        /* ARMv8 SHA-512 (SHA512H / SHA512H2 / SHA512SU1 / RAX1) */
        if ((w & 0xFFE0F000u) == 0xCE608000u) {
            uint32_t op = (w >> 10) & 3u;
            in.fpr_r = (1u << rn) | (1u << rm) | (op != 3u ? (1u << rd) : 0u);
            in.fpr_w = 1u << rd;
            in.latency = 2u;
            return in;
        }
        /* ARMv8 SHA-512SU0 */
        if ((w & 0xFFFFFC00u) == 0xCEC08000u) {
            in.fpr_r = (1u << rd) | (1u << rn);
            in.fpr_w = 1u << rd;
            in.latency = 2u;
            return in;
        }
        /* ARMv8 SHA-3 EOR3 / BCAX */
        if ((w & 0xFF800000u) == 0xCE000000u) {
            uint32_t ra = (w >> 10) & 31u;
            in.fpr_r = (1u << rn) | (1u << rm) | (1u << ra);
            in.fpr_w = 1u << rd;
            in.latency = 2u;
            return in;
        }
        /* ARMv8 SHA-3 XAR */
        if ((w & 0xFFE00000u) == 0xCE800000u) {
            in.fpr_r = (1u << rn) | (1u << rm);
            in.fpr_w = 1u << rd;
            in.latency = 2u;
            return in;
        }
        in.is_barrier = true;
        return in;
    }

    in.is_barrier = true;
    return in;
}

static bool mem_may_alias(const Arm64SchedInfo *a, const Arm64SchedInfo *b)
{
    if (!a->is_store && !b->is_store) return false; /* load-load never aliases */
    if (!a->mem_known_off || !b->mem_known_off) return true;
    if (a->mem_base != b->mem_base) return true;
    int64_t a0 = a->mem_off, a1 = (int64_t)a->mem_off + a->mem_size;
    int64_t b0 = b->mem_off, b1 = (int64_t)b->mem_off + b->mem_size;
    return !(a1 <= b0 || b1 <= a0);
}

enum { SCHED_MAX_WIN = 96 };

static void sched_window(uint32_t *words, const Arm64SchedInfo *info, uint32_t n)
{
    if (n < 3) return;
    /* Bitset adjacency: succ[i] has bit j set (j > i) if i -> j. Use two uint64_t words (up to 128). */
    uint64_t succ_lo[SCHED_MAX_WIN];
    uint64_t succ_hi[SCHED_MAX_WIN];
    uint8_t indeg[SCHED_MAX_WIN];
    uint16_t height[SCHED_MAX_WIN];
    uint16_t ready_cyc[SCHED_MAX_WIN];
    bool issued[SCHED_MAX_WIN];
    uint32_t out_words[SCHED_MAX_WIN];

    for (uint32_t i = 0; i < n; i++) {
        succ_lo[i] = 0;
        succ_hi[i] = 0;
        indeg[i] = 0;
        ready_cyc[i] = 0;
        issued[i] = false;
    }

    /* Build dependency DAG (RAW, WAR, WAW, NZCV, Memory). */
    for (uint32_t i = 0; i < n; i++) {
        const Arm64SchedInfo *a = &info[i];
        bool a_mem = a->is_load || a->is_store;
        for (uint32_t j = i + 1; j < n; j++) {
            const Arm64SchedInfo *b = &info[j];
            bool dep = false;
            if ((a->gpr_w & (b->gpr_r | b->gpr_w)) ||
                (a->gpr_r & b->gpr_w) ||
                (a->fpr_w & (b->fpr_r | b->fpr_w)) ||
                (a->fpr_r & b->fpr_w) ||
                (a->writes_nzcv && (b->reads_nzcv || b->writes_nzcv)) ||
                (a->reads_nzcv && b->writes_nzcv)) {
                dep = true;
            } else if (a_mem && (b->is_load || b->is_store) && mem_may_alias(a, b)) {
                dep = true;
            }
            if (dep) {
                if (j < 64u) succ_lo[i] |= (1ull << j);
                else succ_hi[i] |= (1ull << (j - 64u));
                indeg[j]++;
            }
        }
    }

    /* Bottom-up critical-path heights. */
    for (int i = (int)n - 1; i >= 0; i--) {
        uint16_t max_h = 0;
        uint64_t m0 = succ_lo[i], m1 = succ_hi[i];
        while (m0) {
            uint32_t j = (uint32_t)__builtin_ctzll(m0);
            m0 &= m0 - 1u;
            if (height[j] > max_h) max_h = height[j];
        }
        while (m1) {
            uint32_t j = 64u + (uint32_t)__builtin_ctzll(m1);
            m1 &= m1 - 1u;
            if (height[j] > max_h) max_h = height[j];
        }
        height[i] = (uint16_t)(info[i].latency + max_h);
    }

    /* Greedy list scheduling (superscalar width ~3). */
    uint16_t cur_cyc = 0;
    uint32_t slot_in_cyc = 0;
    for (uint32_t step = 0; step < n; step++) {
        int best = -1;
        uint16_t min_ready = UINT16_MAX;
        for (uint32_t i = 0; i < n; i++) {
            if (issued[i] || indeg[i] != 0) continue;
            if (ready_cyc[i] < min_ready) min_ready = ready_cyc[i];
            if (ready_cyc[i] <= cur_cyc) {
                if (best < 0 ||
                    height[i] > height[best] ||
                    (height[i] == height[best] && info[i].is_load && !info[best].is_load)) {
                    best = (int)i;
                }
            }
        }
        if (best < 0) {
            cur_cyc = min_ready;
            slot_in_cyc = 0;
            for (uint32_t i = 0; i < n; i++) {
                if (issued[i] || indeg[i] != 0 || ready_cyc[i] > cur_cyc) continue;
                if (best < 0 ||
                    height[i] > height[best] ||
                    (height[i] == height[best] && info[i].is_load && !info[best].is_load)) {
                    best = (int)i;
                }
            }
        }
        issued[best] = true;
        out_words[step] = words[best];

        const Arm64SchedInfo *a = &info[best];
        uint64_t m0 = succ_lo[best], m1 = succ_hi[best];
        while (m0) {
            uint32_t j = (uint32_t)__builtin_ctzll(m0);
            m0 &= m0 - 1u;
            bool is_raw = ((a->gpr_w & info[j].gpr_r) != 0) ||
                          ((a->fpr_w & info[j].fpr_r) != 0) ||
                          (a->writes_nzcv && info[j].reads_nzcv);
            uint16_t lat = is_raw ? a->latency : (a->is_store && info[j].is_load ? 2u : 0u);
            uint16_t rc = (uint16_t)(cur_cyc + lat);
            if (rc > ready_cyc[j]) ready_cyc[j] = rc;
            indeg[j]--;
        }
        while (m1) {
            uint32_t j = 64u + (uint32_t)__builtin_ctzll(m1);
            m1 &= m1 - 1u;
            bool is_raw = ((a->gpr_w & info[j].gpr_r) != 0) ||
                          ((a->fpr_w & info[j].fpr_r) != 0) ||
                          (a->writes_nzcv && info[j].reads_nzcv);
            uint16_t lat = is_raw ? a->latency : (a->is_store && info[j].is_load ? 2u : 0u);
            uint16_t rc = (uint16_t)(cur_cyc + lat);
            if (rc > ready_cyc[j]) ready_cyc[j] = rc;
            indeg[j]--;
        }

        slot_in_cyc++;
        if (slot_in_cyc >= 3u) {
            cur_cyc++;
            slot_in_cyc = 0;
        }
    }

    memcpy(words, out_words, n * sizeof(uint32_t));
}

void arm64_sched_region(Arm64Cx *cx, uint32_t start_off, uint32_t end_off)
{
    if (end_off <= start_off) return;
    uint32_t nbytes = end_off - start_off;
    if (nbytes < 12u || (nbytes & 3u) != 0u) return;
    uint32_t total = nbytes / 4u;

    uint32_t words[SCHED_MAX_WIN];
    Arm64SchedInfo info[SCHED_MAX_WIN];

    uint32_t pos = 0;
    while (pos < total) {
        uint32_t run = 0;
        while (pos + run < total && run < SCHED_MAX_WIN) {
            uint32_t off = start_off + (pos + run) * 4u;
            uint32_t w = (uint32_t)cx->obj->text.items[off] |
                         ((uint32_t)cx->obj->text.items[off + 1u] << 8) |
                         ((uint32_t)cx->obj->text.items[off + 2u] << 16) |
                         ((uint32_t)cx->obj->text.items[off + 3u] << 24);
            Arm64SchedInfo d = decode_arm64(w);
            if (d.is_barrier) break;
            words[run] = w;
            info[run] = d;
            run++;
        }
        if (run >= 3u) {
            sched_window(words, info, run);
            for (uint32_t k = 0; k < run; k++) {
                uint32_t off = start_off + (pos + k) * 4u;
                uint32_t w = words[k];
                cx->obj->text.items[off] = (uint8_t)(w & 0xFFu);
                cx->obj->text.items[off + 1u] = (uint8_t)((w >> 8) & 0xFFu);
                cx->obj->text.items[off + 2u] = (uint8_t)((w >> 16) & 0xFFu);
                cx->obj->text.items[off + 3u] = (uint8_t)((w >> 24) & 0xFFu);
            }
        }
        pos += (run > 0u) ? run : 1u;
    }
}
