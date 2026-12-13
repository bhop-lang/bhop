/* LIR SROA (Scalar Replacement of Aggregates) and scalar SSA promotion
 * (mem2reg, Wegman-Zadeck SCCP, e-SSA range/copy/DSE). */
#include "lir_opt_internal.h"

typedef struct SroaField { uint32_t off; uint8_t ty; uint32_t sub_slot; } SroaField;

typedef Vec(LirInst) SroaInsts;

/* One bit per byte. Keep the end offset representable as a bit as well. */
typedef unsigned __int128 SroaBytes;

static SroaBytes sroa_bytes(uint32_t off, uint32_t len)
{
    return (((SroaBytes)1 << len) - 1) << off;
}

static LirVReg sroa_read_field(Arena *arena, LirFunc *f, SroaInsts *out,
                               const LirInst *copy, const SroaField *field, SroaBytes varying)
{
    LirInst read = {.op = LI_CONST, .ty = field->ty, .dst = ++f->nvregs,
                    .file_id = copy->file_id, .line = copy->line};
    if (varying & sroa_bytes(field->off, lir_type_size(field->ty))) {
        read.op = LI_LOAD;
        read.a = ++f->nvregs;
        vec_push(arena, out, ((LirInst){.op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = read.a,
            .slot = field->sub_slot, .file_id = copy->file_id, .line = copy->line}));
    }
    vec_push(arena, out, read);
    return read.dst;
}

/* Whole-object transfers can observe bytes between the typed fields. Track
 * those bytes as integer fragments too, so both imported and zero-filled
 * padding survive scalar replacement. The ordinary copy/zero boundary checks
 * apply to the added fields during the next dataflow iteration. */
static bool sroa_cover_bytes(SroaField fields[8], uint8_t *count, unsigned start, unsigned len)
{
    SroaBytes covered = 0;
    for (unsigned k = 0; k < *count; k++) {
        unsigned width = lir_type_size(fields[k].ty);
        covered |= sroa_bytes(fields[k].off, width);
    }
    for (unsigned off = start; off < start + len;) {
        if (covered & sroa_bytes(off, 1)) { off++; continue; }
        if (*count == 8) return false;
        unsigned width = 1;
        while (width < 8 && off % (width * 2) == 0 && off + width * 2 <= start + len &&
               !(covered & sroa_bytes(off, width * 2)))
            width *= 2;
        uint8_t ty = width == 8 ? LT_I64 : width == 4 ? LT_I32 : width == 2 ? LT_I16 : LT_I8;
        fields[(*count)++] = (SroaField){off, ty, UINT32_MAX};
        off += width;
    }
    return true;
}

bool lir_sroa(Arena *arena, LirFunc *f, uint32_t first_temp_slot)
{
    lir_prop_slot_addr(arena, f, first_temp_slot);
    uint32_t nslots = f->slots.len;
    uint32_t nv = f->nvregs;
    bool *c_is = arena_alloc(arena, (nv + 1) * sizeof *c_is);
    uint64_t *c_val = arena_alloc(arena, (nv + 1) * sizeof *c_val);
    memset(c_is, 0, (nv + 1) * sizeof *c_is);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_CONST && in->imm < 4096) { c_is[in->dst] = true; c_val[in->dst] = in->imm; }
        }
    }

    bool *sroa_ok = arena_alloc(arena, (nslots + 1) * sizeof *sroa_ok);
    for (uint32_t s = 0; s < nslots; s++) {
        uint32_t sz = f->slots.items[s].size;
        sroa_ok[s] = (s >= first_temp_slot && sz >= 2 && sz < 128);
    }
    uint32_t *v_sslot = arena_alloc(arena, (nv + 1) * sizeof *v_sslot);
    uint32_t *v_soff = arena_alloc(arena, (nv + 1) * sizeof *v_soff);
    for (uint32_t v = 0; v <= nv; v++) { v_sslot[v] = UINT32_MAX; v_soff[v] = 0; }

    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_SLOT_ADDR && in->slot < nslots && sroa_ok[in->slot]) {
                if (in->imm > f->slots.items[in->slot].size) {
                    sroa_ok[in->slot] = false;
                    continue;
                }
                v_sslot[in->dst] = in->slot;
                v_soff[in->dst] = (uint32_t)in->imm;
            } else if (in->op == LI_ADD && in->a && v_sslot[in->a] != UINT32_MAX) {
                if (in->b && c_is[in->b] &&
                    c_val[in->b] <= f->slots.items[v_sslot[in->a]].size - v_soff[in->a]) {
                    v_sslot[in->dst] = v_sslot[in->a];
                    v_soff[in->dst] = v_soff[in->a] + (uint32_t)c_val[in->b];
                } else {
                    sroa_ok[v_sslot[in->a]] = false;
                }
            }
        }
    }

    typedef struct SroaCopy { uint32_t sd, ss, doff, soff, len; } SroaCopy;
    typedef struct SroaZero { uint32_t s, off, len; } SroaZero;
    SroaField (*s_fields)[8] = arena_alloc(arena, (nslots + 1) * sizeof *s_fields);
    uint8_t *s_nf = arena_alloc(arena, (nslots + 1) * sizeof *s_nf);
    memset(s_nf, 0, (nslots + 1) * sizeof *s_nf);
    /* Explicitly accessed fields and bytes imported from outside the split
     * slots may carry values. Other covered bytes are zero-filled or
     * unspecified padding, for which a constant zero is a valid copy. */
    SroaBytes *varying = arena_alloc(arena, (nslots + 1) * sizeof *varying);
    memset(varying, 0, (nslots + 1) * sizeof *varying);
    Vec(SroaCopy) copies = { 0 };
    Vec(SroaZero) zeros = { 0 };

    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if ((in->op == LI_LOAD || in->op == LI_STORE) && in->a && v_sslot[in->a] != UINT32_MAX) {
                uint32_t s = v_sslot[in->a];
                uint32_t off = v_soff[in->a];
                uint32_t fsz = lir_type_size(in->ty);
                if (off > f->slots.items[s].size || fsz > f->slots.items[s].size - off) { sroa_ok[s] = false; }
                else if (sroa_ok[s]) {
                    varying[s] |= sroa_bytes(off, fsz);
                    int found = -1;
                    for (uint32_t k = 0; k < s_nf[s]; k++) {
                        uint32_t ksz = lir_type_size(s_fields[s][k].ty);
                        if (s_fields[s][k].off == off) {
                            if (s_fields[s][k].ty != in->ty) sroa_ok[s] = false;
                            found = (int)k;
                            break;
                        }
                        if (off < s_fields[s][k].off + ksz && s_fields[s][k].off < off + fsz) {
                            sroa_ok[s] = false; /* overlapping field access */
                            break;
                        }
                    }
                    if (found < 0 && sroa_ok[s]) {
                        if (s_nf[s] < 8) {
                            s_fields[s][s_nf[s]++] = (SroaField){ .off = off, .ty = in->ty, .sub_slot = UINT32_MAX };
                        } else {
                            sroa_ok[s] = false;
                        }
                    }
                }
                if (in->op == LI_STORE && in->b && v_sslot[in->b] != UINT32_MAX)
                    sroa_ok[v_sslot[in->b]] = false;
                continue;
            }
            if (in->op == LI_ADD && in->a && v_sslot[in->a] != UINT32_MAX && in->b && c_is[in->b]) {
                continue;
            }
            if (in->op == LI_MEMZERO && in->a && v_sslot[in->a] != UINT32_MAX &&
                in->imm <= f->slots.items[v_sslot[in->a]].size - v_soff[in->a]) {
                vec_push(arena, &zeros, ((SroaZero){
                    .s = v_sslot[in->a], .off = v_soff[in->a], .len = (uint32_t)in->imm,
                }));
                continue; /* whole- or sub-slot memzero can be expanded into per-field zero stores! */
            }
            if (in->op == LI_MEMCPY) {
                uint32_t sd = (in->a && v_sslot[in->a] != UINT32_MAX &&
                               in->imm <= f->slots.items[v_sslot[in->a]].size - v_soff[in->a]) ? v_sslot[in->a] : UINT32_MAX;
                uint32_t ss = (in->b && v_sslot[in->b] != UINT32_MAX &&
                               in->imm <= f->slots.items[v_sslot[in->b]].size - v_soff[in->b]) ? v_sslot[in->b] : UINT32_MAX;
                if (in->a && v_sslot[in->a] != UINT32_MAX && sd == UINT32_MAX)
                    sroa_ok[v_sslot[in->a]] = false;
                if (in->b && v_sslot[in->b] != UINT32_MAX && ss == UINT32_MAX)
                    sroa_ok[v_sslot[in->b]] = false;
                if (sd != UINT32_MAX || ss != UINT32_MAX) {
                    vec_push(arena, &copies, ((SroaCopy){
                        .sd = sd, .ss = ss,
                        .doff = (sd != UINT32_MAX) ? v_soff[in->a] : 0,
                        .soff = (ss != UINT32_MAX) ? v_soff[in->b] : 0,
                        .len = (uint32_t)in->imm,
                    }));
                    continue;
                }
            }
            if (in->a && v_sslot[in->a] != UINT32_MAX) sroa_ok[v_sslot[in->a]] = false;
            if (in->b && v_sslot[in->b] != UINT32_MAX) sroa_ok[v_sslot[in->b]] = false;
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && v_sslot[av] != UINT32_MAX) sroa_ok[v_sslot[av]] = false;
                }
            }
        }
        if (bb->term.val && v_sslot[bb->term.val] != UINT32_MAX)
            sroa_ok[v_sslot[bb->term.val]] = false;
    }

    /* Unify field layouts across whole- and sub-slot LI_MEMCPY pairs, verify no field straddles
     * any partial LI_MEMCPY/LI_MEMZERO boundary, and enforce full byte coverage when copying out. */
    if (copies.len > 0 || zeros.len > 0) {
        bool *s_from_ext = arena_alloc(arena, (nslots + 1) * sizeof *s_from_ext);
        bool *s_has_zero = arena_alloc(arena, (nslots + 1) * sizeof *s_has_zero);
        memset(s_from_ext, 0, (nslots + 1) * sizeof *s_from_ext);
        memset(s_has_zero, 0, (nslots + 1) * sizeof *s_has_zero);
        for (uint32_t zi = 0; zi < zeros.len; zi++) s_has_zero[zeros.items[zi].s] = true;
        bool changed = true;
        while (changed) {
            changed = false;
            for (uint32_t zi = 0; zi < zeros.len; zi++) {
                uint32_t s = zeros.items[zi].s, zoff = zeros.items[zi].off, zlen = zeros.items[zi].len;
                if (!sroa_ok[s]) continue;
                for (uint32_t k = 0; k < s_nf[s]; k++) {
                    uint32_t off = s_fields[s][k].off, fsz = lir_type_size(s_fields[s][k].ty);
                    if (off < zoff + zlen && off + fsz > zoff &&
                        !(off >= zoff && off + fsz <= zoff + zlen)) {
                        sroa_ok[s] = false; changed = true; break;
                    }
                }
            }
            for (uint32_t ci = 0; ci < copies.len; ci++) {
                uint32_t sd = copies.items[ci].sd, ss = copies.items[ci].ss;
                uint32_t doff = copies.items[ci].doff, soff = copies.items[ci].soff, len = copies.items[ci].len;
                if (sd != UINT32_MAX && sroa_ok[sd]) {
                    for (uint32_t k = 0; k < s_nf[sd]; k++) {
                        uint32_t off = s_fields[sd][k].off, fsz = lir_type_size(s_fields[sd][k].ty);
                        if (off < doff + len && off + fsz > doff &&
                            !(off >= doff && off + fsz <= doff + len)) {
                            sroa_ok[sd] = false; changed = true; break;
                        }
                    }
                }
                if (ss != UINT32_MAX && sroa_ok[ss]) {
                    for (uint32_t k = 0; k < s_nf[ss]; k++) {
                        uint32_t off = s_fields[ss][k].off, fsz = lir_type_size(s_fields[ss][k].ty);
                        if (off < soff + len && off + fsz > soff &&
                            !(off >= soff && off + fsz <= soff + len)) {
                            sroa_ok[ss] = false; changed = true; break;
                        }
                    }
                }
                bool d_ok = (sd != UINT32_MAX && sroa_ok[sd]);
                bool s_ok = (ss != UINT32_MAX && sroa_ok[ss]);
                if (d_ok) {
                    SroaBytes imported = s_ok ? varying[ss] >> soff : ~(SroaBytes)0;
                    SroaBytes merged = varying[sd] | ((imported & sroa_bytes(0, len)) << doff);
                    if (merged != varying[sd]) { varying[sd] = merged; changed = true; }
                }
                if (d_ok && (!s_ok || s_from_ext[ss]) && !s_from_ext[sd]) {
                    s_from_ext[sd] = true;
                    changed = true;
                }
                if (d_ok && s_ok && s_has_zero[ss] && !s_has_zero[sd]) {
                    s_has_zero[sd] = true;
                    changed = true;
                }
                if (d_ok && s_ok && sd == ss && doff != soff &&
                    doff < soff + len && soff < doff + len) {
                    sroa_ok[sd] = false; changed = true; continue;
                }
                if (d_ok && s_ok && !(sd == ss && doff == soff)) {
                    uint32_t pair[2][4] = {
                        { sd, ss, doff, soff },
                        { ss, sd, soff, doff },
                    };
                    for (int dir = 0; dir < 2; dir++) {
                        uint32_t src_s = pair[dir][0], dst_s = pair[dir][1];
                        uint32_t src_base = pair[dir][2], dst_base = pair[dir][3];
                        if (!sroa_ok[src_s] || !sroa_ok[dst_s]) break;
                        for (uint32_t k = 0; k < s_nf[src_s]; k++) {
                            uint32_t off_s = s_fields[src_s][k].off;
                            uint8_t ty = s_fields[src_s][k].ty;
                            uint32_t fsz = lir_type_size(ty);
                            if (off_s < src_base || off_s + fsz > src_base + len) continue;
                            uint32_t off = dst_base + (off_s - src_base);
                            int found = -1;
                            for (uint32_t m = 0; m < s_nf[dst_s]; m++) {
                                uint32_t msz = lir_type_size(s_fields[dst_s][m].ty);
                                if (s_fields[dst_s][m].off == off) {
                                    if (s_fields[dst_s][m].ty != ty) {
                                        sroa_ok[src_s] = false;
                                        sroa_ok[dst_s] = false;
                                        changed = true;
                                    }
                                    found = (int)m;
                                    break;
                                }
                                if (off < s_fields[dst_s][m].off + msz && s_fields[dst_s][m].off < off + fsz) {
                                    sroa_ok[src_s] = false;
                                    sroa_ok[dst_s] = false;
                                    changed = true;
                                    break;
                                }
                            }
                            if (found < 0 && sroa_ok[dst_s]) {
                                if (s_nf[dst_s] < 8) {
                                    s_fields[dst_s][s_nf[dst_s]++] = (SroaField){ .off = off, .ty = ty, .sub_slot = UINT32_MAX };
                                    changed = true;
                                } else {
                                    sroa_ok[src_s] = false;
                                    sroa_ok[dst_s] = false;
                                    changed = true;
                                }
                            }
                        }
                    }
                }
            }
            for (uint32_t s = 0; s < nslots; s++) {
                if (sroa_ok[s] && s_nf[s] == 0) {
                    sroa_ok[s] = false;
                    changed = true;
                } else if (sroa_ok[s] && f->slots.items[s].size <= 8 && s_nf[s] == 1 &&
                           s_fields[s][0].off == 0 &&
                           lir_type_size(s_fields[s][0].ty) == f->slots.items[s].size) {
                    /* Plain scalar slot (already a single field of full slot size): don't split. */
                    sroa_ok[s] = false;
                    changed = true;
                }
            }
            for (uint32_t ci = 0; ci < copies.len; ci++) {
                uint32_t sd = copies.items[ci].sd, ss = copies.items[ci].ss;
                uint32_t soff = copies.items[ci].soff, len = copies.items[ci].len;
                if (ss != UINT32_MAX && sroa_ok[ss] && (sd == UINT32_MAX || !sroa_ok[sd])) {
                    uint32_t cov = 0, nf_in = 0;
                    for (uint32_t k = 0; k < s_nf[ss]; k++) {
                        uint32_t off = s_fields[ss][k].off, fsz = lir_type_size(s_fields[ss][k].ty);
                        if (off >= soff && off + fsz <= soff + len) { cov += fsz; nf_in++; }
                    }
                    bool whole_ss = (soff == 0 && len == f->slots.items[ss].size);
                    bool small_padded = (whole_ss && !s_from_ext[ss] && !s_has_zero[ss] && len <= 24 && nf_in <= 3);
                    if (cov != len && !small_padded) {
                        if (!sroa_cover_bytes(s_fields[ss], &s_nf[ss], soff, len))
                            sroa_ok[ss] = false;
                        changed = true;
                    }
                }
            }
        }
    }

    SroaBytes *field_interior = arena_alloc(arena, (nslots + 1) * sizeof *field_interior);
    bool any_sroa = false;
    for (uint32_t s = 0; s < nslots; s++) {
        if (sroa_ok[s] && s_nf[s] > 0) {
            any_sroa = true;
            field_interior[s] = 0;
            for (uint32_t k = 0; k < s_nf[s]; k++) {
                uint32_t fsz = lir_type_size(s_fields[s][k].ty);
                field_interior[s] |= sroa_bytes(s_fields[s][k].off + 1, fsz - 1);
                s_fields[s][k].sub_slot = f->slots.len;
                vec_push(arena, &f->slots, ((LirSlot){ .size = fsz, .align = fsz, .offset = 0 }));
            }
        }
    }
    if (any_sroa) {
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len == 0) continue;
            SroaInsts out = { 0 };
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst in = bb->insts.items[ii];
                if (in.op == LI_SLOT_ADDR && in.slot < nslots && sroa_ok[in.slot] && s_nf[in.slot] > 0)
                    continue;
                if (in.op == LI_ADD && in.a && v_sslot[in.a] != UINT32_MAX && sroa_ok[v_sslot[in.a]] && s_nf[v_sslot[in.a]] > 0)
                    continue;
                if (in.op == LI_MEMZERO && in.a && v_sslot[in.a] != UINT32_MAX &&
                    sroa_ok[v_sslot[in.a]] && s_nf[v_sslot[in.a]] > 0) {
                    uint32_t s = v_sslot[in.a];
                    uint32_t zoff = v_soff[in.a], zlen = (uint32_t)in.imm;
                    for (uint32_t k = 0; k < s_nf[s]; k++) {
                        uint32_t foff = s_fields[s][k].off, fsz = lir_type_size(s_fields[s][k].ty);
                        if (foff < zoff || foff + fsz > zoff + zlen) continue;
                        LirVReg sa = ++f->nvregs;
                        LirVReg zv = ++f->nvregs;
                        vec_push(arena, &out, ((LirInst){
                            .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sa, .slot = s_fields[s][k].sub_slot,
                            .file_id = in.file_id, .line = in.line,
                        }));
                        vec_push(arena, &out, ((LirInst){
                            .op = LI_CONST, .ty = s_fields[s][k].ty, .dst = zv, .imm = 0,
                            .file_id = in.file_id, .line = in.line,
                        }));
                        vec_push(arena, &out, ((LirInst){
                            .op = LI_STORE, .ty = s_fields[s][k].ty, .a = sa, .b = zv,
                            .file_id = in.file_id, .line = in.line,
                        }));
                    }
                    continue;
                }
                if (in.op == LI_MEMCPY) {
                    uint32_t sd = (in.a && v_sslot[in.a] != UINT32_MAX && sroa_ok[v_sslot[in.a]] &&
                                   s_nf[v_sslot[in.a]] > 0) ? v_sslot[in.a] : UINT32_MAX;
                    uint32_t ss = (in.b && v_sslot[in.b] != UINT32_MAX && sroa_ok[v_sslot[in.b]] &&
                                   s_nf[v_sslot[in.b]] > 0) ? v_sslot[in.b] : UINT32_MAX;
                    uint32_t doff = (sd != UINT32_MAX) ? v_soff[in.a] : 0;
                    uint32_t soff = (ss != UINT32_MAX) ? v_soff[in.b] : 0;
                    uint32_t clen = (uint32_t)in.imm;
                    if (sd != UINT32_MAX && ss != UINT32_MAX) {
                        if (!(sd == ss && doff == soff)) {
                            for (uint32_t k = 0; k < s_nf[sd]; k++) {
                                uint32_t off = s_fields[sd][k].off;
                                uint8_t ty = s_fields[sd][k].ty;
                                uint32_t fsz = lir_type_size(ty);
                                if (off < doff || off + fsz > doff + clen) continue;
                                uint32_t want_s = soff + (off - doff);
                                uint32_t m = 0;
                                while (m < s_nf[ss] && s_fields[ss][m].off != want_s) m++;
                                assert(m < s_nf[ss]); /* unified copy fields */
                                LirVReg lv = sroa_read_field(arena, f, &out, &in, &s_fields[ss][m], varying[ss]);
                                LirVReg da = ++f->nvregs;
                                vec_push(arena, &out, ((LirInst){
                                    .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = da, .slot = s_fields[sd][k].sub_slot,
                                    .file_id = in.file_id, .line = in.line,
                                }));
                                vec_push(arena, &out, ((LirInst){
                                    .op = LI_STORE, .ty = ty, .a = da, .b = lv,
                                    .file_id = in.file_id, .line = in.line,
                                }));
                            }
                        }
                        continue;
                    } else if (sd != UINT32_MAX) {
                        for (uint32_t k = 0; k < s_nf[sd]; k++) {
                            uint32_t off = s_fields[sd][k].off;
                            uint8_t ty = s_fields[sd][k].ty;
                            uint32_t fsz = lir_type_size(ty);
                            if (off < doff || off + fsz > doff + clen) continue;
                            uint32_t rel = off - doff;
                            LirVReg sp = in.b;
                            if (rel != 0) {
                                LirVReg cv = ++f->nvregs;
                                sp = ++f->nvregs;
                                vec_push(arena, &out, ((LirInst){
                                    .op = LI_CONST, .ty = LT_I64, .dst = cv, .imm = rel,
                                    .file_id = in.file_id, .line = in.line,
                                }));
                                vec_push(arena, &out, ((LirInst){
                                    .op = LI_ADD, .ty = LT_PTR, .dst = sp, .a = in.b, .b = cv,
                                    .file_id = in.file_id, .line = in.line,
                                }));
                            }
                            LirVReg lv = ++f->nvregs, da = ++f->nvregs;
                            vec_push(arena, &out, ((LirInst){
                                .op = LI_LOAD, .ty = ty, .dst = lv, .a = sp,
                                .file_id = in.file_id, .line = in.line,
                            }));
                            vec_push(arena, &out, ((LirInst){
                                .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = da, .slot = s_fields[sd][k].sub_slot,
                                .file_id = in.file_id, .line = in.line,
                            }));
                            vec_push(arena, &out, ((LirInst){
                                .op = LI_STORE, .ty = ty, .a = da, .b = lv,
                                .file_id = in.file_id, .line = in.line,
                            }));
                        }
                        continue;
                    } else if (ss != UINT32_MAX) {
                        /* Visit fields in address order. On the supported little-endian
                         * targets a zero extension also fills the following zero bytes
                         * of this copy. Keep every store within the transfer. */
                        for (uint32_t rel = 0; rel < clen;) {
                            uint32_t off = soff + rel;
                            uint32_t k = 0;
                            while (k < s_nf[ss] && s_fields[ss][k].off != off) k++;
                            if (k == s_nf[ss]) { rel++; continue; }
                            SroaField *field = &s_fields[ss][k];
                            uint8_t ty = field->ty;
                            uint32_t width = lir_type_size(ty);
                            LirVReg lv = sroa_read_field(arena, f, &out, &in, field, varying[ss]);
                            if (ty >= LT_I8 && ty < LT_I64) {
                                while (width < 8 && !(rel % (2 * width)) &&
                                       rel + 2 * width <= clen &&
                                       !(field_interior[ss] & ((SroaBytes)1 << (off + 2 * width))) &&
                                       !(varying[ss] & sroa_bytes(off + width, width))) {
                                    ty++;
                                    width *= 2;
                                }
                                if (ty != field->ty) {
                                    LirVReg wide = ++f->nvregs;
                                    vec_push(arena, &out, ((LirInst){.op = LI_ZEXT, .ty = ty,
                                        .src_ty = field->ty, .a = lv, .dst = wide,
                                        .file_id = in.file_id, .line = in.line}));
                                    lv = wide;
                                }
                            }
                            LirVReg dp = in.a;
                            if (rel != 0) {
                                LirVReg cv = ++f->nvregs;
                                dp = ++f->nvregs;
                                vec_push(arena, &out, ((LirInst){
                                    .op = LI_CONST, .ty = LT_I64, .dst = cv, .imm = rel,
                                    .file_id = in.file_id, .line = in.line,
                                }));
                                vec_push(arena, &out, ((LirInst){
                                    .op = LI_ADD, .ty = LT_PTR, .dst = dp, .a = in.a, .b = cv,
                                    .file_id = in.file_id, .line = in.line,
                                }));
                            }
                            vec_push(arena, &out, ((LirInst){
                                .op = LI_STORE, .ty = ty, .a = dp, .b = lv,
                                .file_id = in.file_id, .line = in.line,
                            }));
                            rel += width;
                        }
                        continue;
                    }
                }
                if ((in.op == LI_LOAD || in.op == LI_STORE) && in.a && v_sslot[in.a] != UINT32_MAX &&
                    sroa_ok[v_sslot[in.a]] && s_nf[v_sslot[in.a]] > 0) {
                    uint32_t s = v_sslot[in.a];
                    uint32_t off = v_soff[in.a];
                    uint32_t sub = UINT32_MAX;
                    for (uint32_t k = 0; k < s_nf[s]; k++) {
                        if (s_fields[s][k].off == off) { sub = s_fields[s][k].sub_slot; break; }
                    }
                    if (sub != UINT32_MAX) {
                        LirVReg sa = ++f->nvregs;
                        vec_push(arena, &out, ((LirInst){
                            .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sa, .slot = sub,
                            .file_id = in.file_id, .line = in.line,
                        }));
                        in.a = sa;
                    }
                }
                vec_push(arena, &out, in);
            }
            bb->insts.items = out.items;
            bb->insts.len = out.len;
            bb->insts.cap = out.cap;
        }
    }
    return any_sroa;
}

/* ---- Scalar SSA Promotion (mem2reg) + Wegman-Zadeck SCCP + Acyclic Range + Dead-Store Elim ---- */
uint64_t ssa_mask_ty(uint64_t v, uint8_t ty)
{
    switch (ty) {
    case LT_I8:  return v & 0xFFULL;
    case LT_I16: return v & 0xFFFFULL;
    case LT_I32: return v & 0xFFFFFFFFULL;
    default:     return v;
    }
}

int64_t ssa_sext_ty(uint64_t v, uint8_t ty)
{
    switch (ty) {
    case LT_I8:  return (int64_t)(int8_t)(v & 0xFFULL);
    case LT_I16: return (int64_t)(int16_t)(v & 0xFFFFULL);
    case LT_I32: return (int64_t)(int32_t)(v & 0xFFFFFFFFULL);
    default:     return (int64_t)v;
    }
}

uint32_t ssa_bits_ty(uint8_t ty)
{
    switch (ty) {
    case LT_I8:  return 8;
    case LT_I16: return 16;
    case LT_I32: return 32;
    default:     return 64;
    }
}

/* Range analysis uses 64-bit bounds even for narrow values. A logical
 * shift only sees the low bits of its actual operand type. */
uint64_t logical_shift_bound(uint8_t ty, uint64_t bound, uint64_t shift)
{
    uint64_t mask = ssa_mask_ty(UINT64_MAX, ty);
    if (shift >= ssa_bits_ty(ty)) return mask;
    return (bound < mask ? bound : mask) >> shift;
}

bool ssa_eval_const_inst(const LirInst *in, uint64_t a, uint64_t b, uint64_t c_arg, uint64_t *out)
{
    uint8_t ty = in->ty;
    uint32_t bits = ssa_bits_ty(ty);
    switch (in->op) {
    case LI_ADD:  *out = ssa_mask_ty(a + b, ty); return true;
    case LI_SUB:  *out = ssa_mask_ty(a - b, ty); return true;
    case LI_MUL:  *out = ssa_mask_ty(a * b, ty); return true;
    case LI_AND:  *out = ssa_mask_ty(a & b, ty); return true;
    case LI_OR:   *out = ssa_mask_ty(a | b, ty); return true;
    case LI_XOR:  *out = ssa_mask_ty(a ^ b, ty); return true;
    case LI_SHL:
        if (b >= bits) return false;
        *out = ssa_mask_ty(ssa_mask_ty(a, ty) << b, ty);
        return true;
    case LI_LSHR:
        if (b >= bits) return false;
        *out = ssa_mask_ty(ssa_mask_ty(a, ty) >> b, ty);
        return true;
    case LI_ASHR:
        if (b >= bits) return false;
        *out = ssa_mask_ty((uint64_t)(ssa_sext_ty(a, ty) >> b), ty);
        return true;
    case LI_ROL: {
        uint32_t s = (uint32_t)(b & (bits - 1));
        uint64_t v = ssa_mask_ty(a, ty);
        *out = s ? ssa_mask_ty((v << s) | (v >> (bits - s)), ty) : v;
        return true;
    }
    case LI_ROR: {
        uint32_t s = (uint32_t)(b & (bits - 1));
        uint64_t v = ssa_mask_ty(a, ty);
        *out = s ? ssa_mask_ty((v >> s) | (v << (bits - s)), ty) : v;
        return true;
    }
    case LI_NOT:  *out = ssa_mask_ty(~a, ty); return true;
    case LI_NEG: {
        if (in->cond) {
            int64_t sa = ssa_sext_ty(a, ty);
            int64_t smin = (bits == 64) ? INT64_MIN : -(1LL << (bits - 1));
            if (sa == smin) return false; /* must preserve overflow panic */
        }
        *out = ssa_mask_ty((uint64_t)(0ULL - a), ty);
        return true;
    }
    case LI_ADD_OVF: {
        if (!in->cond) {
            uint64_t ua = ssa_mask_ty(a, ty), ub = ssa_mask_ty(b, ty);
            uint64_t umax = (bits == 64) ? UINT64_MAX : ((1ULL << bits) - 1ULL);
            if (ua > umax - ub) return false;
            *out = ua + ub;
            return true;
        } else {
            __int128 r = (__int128)ssa_sext_ty(a, ty) + (__int128)ssa_sext_ty(b, ty);
            __int128 smin = (bits == 64) ? (__int128)INT64_MIN : -((__int128)1 << (bits - 1));
            __int128 smax = (bits == 64) ? (__int128)INT64_MAX : (((__int128)1 << (bits - 1)) - 1);
            if (r < smin || r > smax) return false;
            *out = ssa_mask_ty((uint64_t)r, ty);
            return true;
        }
    }
    case LI_SUB_OVF: {
        if (!in->cond) {
            uint64_t ua = ssa_mask_ty(a, ty), ub = ssa_mask_ty(b, ty);
            if (ua < ub) return false;
            *out = ua - ub;
            return true;
        } else {
            __int128 r = (__int128)ssa_sext_ty(a, ty) - (__int128)ssa_sext_ty(b, ty);
            __int128 smin = (bits == 64) ? (__int128)INT64_MIN : -((__int128)1 << (bits - 1));
            __int128 smax = (bits == 64) ? (__int128)INT64_MAX : (((__int128)1 << (bits - 1)) - 1);
            if (r < smin || r > smax) return false;
            *out = ssa_mask_ty((uint64_t)r, ty);
            return true;
        }
    }
    case LI_MUL_OVF: {
        if (!in->cond) {
            __uint128_t r = (__uint128_t)ssa_mask_ty(a, ty) * (__uint128_t)ssa_mask_ty(b, ty);
            __uint128_t umax = (bits == 64) ? (__uint128_t)UINT64_MAX : (((__uint128_t)1 << bits) - 1u);
            if (r > umax) return false;
            *out = (uint64_t)r;
            return true;
        } else {
            __int128 r = (__int128)ssa_sext_ty(a, ty) * (__int128)ssa_sext_ty(b, ty);
            __int128 smin = (bits == 64) ? (__int128)INT64_MIN : -((__int128)1 << (bits - 1));
            __int128 smax = (bits == 64) ? (__int128)INT64_MAX : (((__int128)1 << (bits - 1)) - 1);
            if (r < smin || r > smax) return false;
            *out = ssa_mask_ty((uint64_t)r, ty);
            return true;
        }
    }
    case LI_SEXT:  *out = ssa_mask_ty((uint64_t)ssa_sext_ty(a, in->src_ty), ty); return true;
    case LI_ZEXT:  *out = ssa_mask_ty(ssa_mask_ty(a, in->src_ty), ty); return true;
    case LI_TRUNC: *out = ssa_mask_ty(a, ty); return true;
    case LI_ICMP: {
        uint8_t sty = in->src_ty;
        uint64_t ua = ssa_mask_ty(a, sty), ub = ssa_mask_ty(b, sty);
        int64_t sa = ssa_sext_ty(a, sty), sb = ssa_sext_ty(b, sty);
        bool r = false;
        switch (in->cond) {
        case LC_EQ:  r = (ua == ub); break;
        case LC_NE:  r = (ua != ub); break;
        case LC_SLT: r = (sa < sb);  break;
        case LC_SLE: r = (sa <= sb); break;
        case LC_SGT: r = (sa > sb);  break;
        case LC_SGE: r = (sa >= sb); break;
        case LC_ULT: r = (ua < ub);  break;
        case LC_ULE: r = (ua <= ub); break;
        case LC_UGT: r = (ua > ub);  break;
        case LC_UGE: r = (ua >= ub); break;
        default: return false;
        }
        *out = r ? 1ULL : 0ULL;
        return true;
    }
    case LI_SELECT:
        *out = (c_arg != 0) ? ssa_mask_ty(a, ty) : ssa_mask_ty(b, ty);
        return true;
    default:
        return false;
    }
}

typedef struct SsaPhi {
    uint32_t block;
    uint32_t slot;
    uint32_t ssa_id;     /* 1-based SSA value ID */
    uint8_t ty;
    uint32_t first_in;   /* index into phi_in_val / phi_in_edge */
    uint32_t nin;
} SsaPhi;

typedef struct SsaUseNode {
    uint8_t kind;        /* 0 = inst, 1 = phi, 2 = term */
    uint32_t idx;        /* flat inst id, phi id, or block id */
    uint32_t next;       /* next node index or UINT32_MAX */
} SsaUseNode;

/* Reuse the quotient implicit in a dominating remainder. Promoted loads of
 * the same slot can use different vregs, so compare their SSA versions. */
static void share_ssa_quotients(Arena *arena, LirFunc *f, uint32_t nv, uint32_t nssa,
                                const uint32_t *rpo, uint32_t nrpo, const int32_t *idom,
                                const bool *reachable, const uint8_t *def_count,
                                const uint32_t *version, const uint32_t *alias,
                                const uint8_t *lat, const uint64_t *value)
{
    typedef struct RemSite { LirInst *inst; uint32_t block; uint64_t divisor; } RemSite;
    RemSite *sites = NULL;
    LirVReg *quotient = NULL;
    bool *expand = NULL;
    for (uint32_t ri = 0; ri < nrpo; ri++) {
        uint32_t b = rpo[ri];
        if (!reachable[b]) continue;
        LirBlock *bb = &f->blocks.items[b];
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            LirInst *in = &bb->insts.items[i];
            bool rem = in->op == LI_SREM || in->op == LI_UREM;
            if (!rem && in->op != LI_SDIV && in->op != LI_UDIV) continue;
            if ((in->ty != LT_I32 && in->ty != LT_I64) || in->dst > nv ||
                in->a > nv || in->b > nv || def_count[in->dst] != 1 ||
                def_count[in->a] != 1 || def_count[in->b] != 1) continue;
            uint32_t a = alias[version[in->a]], d = alias[version[in->b]];
            if (!a || (a <= nv && def_count[a] != 1) || lat[d] != 1) continue;
            uint64_t divisor = ssa_mask_ty(value[d], in->ty);
            if ((divisor & (divisor - 1)) == 0 || ((in->op == LI_SDIV || in->op == LI_SREM) &&
                divisor > (ssa_mask_ty(UINT64_MAX, in->ty) >> 1))) continue;
            if (rem) {
                if (!sites) {
                    sites = arena_alloc(arena, (nssa + 1) * sizeof *sites);
                    memset(sites, 0, (nssa + 1) * sizeof *sites);
                }
                sites[a] = (RemSite){in, b, divisor};
                continue;
            }
            if (!sites) continue;
            RemSite site = sites[a];
            if (!site.inst || site.divisor != divisor || site.inst->ty != in->ty ||
                (site.inst->op == LI_SREM) != (in->op == LI_SDIV)) continue;
            uint32_t dom = b;
            while (dom && dom != site.block) dom = (uint32_t)idom[dom];
            if (dom != site.block) continue;
            if (!quotient) {
                quotient = arena_alloc(arena, (nv + 1) * sizeof *quotient);
                memset(quotient, 0, (nv + 1) * sizeof *quotient);
                expand = arena_alloc(arena, f->blocks.len * sizeof *expand);
                memset(expand, 0, f->blocks.len * sizeof *expand);
            }
            LirVReg *q = &quotient[site.inst->dst];
            if (!*q) *q = ++f->nvregs;
            expand[site.block] = true;
            /* Preserve the original destination's definition point. */
            in->op = LI_OR;
            in->a = in->b = *q;
        }
    }
    if (!quotient) return;
    for (uint32_t ri = 0; ri < nrpo; ri++) {
        if (!expand[rpo[ri]]) continue;
        LirBlock *bb = &f->blocks.items[rpo[ri]];
        Vec(LirInst) out = {0};
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            LirInst in = bb->insts.items[i];
            if ((in.op == LI_SREM || in.op == LI_UREM) && in.dst <= nv && quotient[in.dst]) {
                LirInst div = in;
                div.op = in.op == LI_SREM ? LI_SDIV : LI_UDIV;
                div.dst = quotient[in.dst];
                vec_push(arena, &out, div);
                LirInst mul = in;
                mul.op = LI_MUL; mul.a = div.dst; mul.dst = ++f->nvregs;
                vec_push(arena, &out, mul);
                in.op = LI_SUB; in.b = mul.dst;
            }
            vec_push(arena, &out, in);
        }
        bb->insts.items = out.items;
        bb->insts.len = out.len;
        bb->insts.cap = out.cap;
    }
}

void lir_scalar_ssa_opt(Arena *arena, LirFunc *f,
                               const bool *slot_ok, const uint8_t *slot_ty,
                               uint32_t first_temp_slot, LirOptStats *stats)
{
    uint32_t nb = f->blocks.len;
    uint32_t nslots = f->slots.len;
    uint32_t nv = f->nvregs;
    if (nb < 2 || nb > 512 || nslots == 0 || nslots > 512 || nv == 0)
        return;

    /* 1. Iterative DFS for RPO over reachable blocks from bb0. */
    uint32_t *rpo = arena_alloc(arena, nb * sizeof *rpo);
    int32_t *rpo_num = arena_alloc(arena, nb * sizeof *rpo_num);
    uint8_t *vis = arena_alloc(arena, nb * sizeof *vis);
    uint32_t *dfs_b = arena_alloc(arena, nb * sizeof *dfs_b);
    uint8_t *dfs_s = arena_alloc(arena, nb * sizeof *dfs_s);
    memset(vis, 0, nb);
    for (uint32_t i = 0; i < nb; i++) rpo_num[i] = -1;
    uint32_t sp = 0, nrpo = 0;
    vis[0] = 1; dfs_b[sp] = 0; dfs_s[sp] = 0; sp++;
    while (sp > 0) {
        uint32_t b = dfs_b[sp - 1];
        uint8_t st = dfs_s[sp - 1]++;
        const LirTerm *t = &f->blocks.items[b].term;
        uint32_t succ = UINT32_MAX;
        if (t->kind == LTERM_JMP && st == 0) succ = t->target;
        else if (t->kind == LTERM_BR) {
            if (st == 0) succ = t->target;
            else if (st == 1) succ = t->other;
        }
        if (succ == UINT32_MAX) {
            sp--;
            rpo[nrpo++] = b;
            continue;
        }
        if (succ < nb && !vis[succ]) {
            vis[succ] = 1;
            dfs_b[sp] = succ; dfs_s[sp] = 0; sp++;
        }
    }
    if (nrpo < 2) return;
    for (uint32_t i = 0; i < nrpo / 2; i++) {
        uint32_t tmp = rpo[i]; rpo[i] = rpo[nrpo - 1 - i]; rpo[nrpo - 1 - i] = tmp;
    }
    for (uint32_t i = 0; i < nrpo; i++) rpo_num[rpo[i]] = (int32_t)i;

    /* 2. Build CFG edges and predecessor lists over reachable blocks. */
    uint32_t *pcnt = arena_alloc(arena, (nb + 1) * sizeof *pcnt);
    memset(pcnt, 0, (nb + 1) * sizeof *pcnt);
    uint32_t nedges = 0;
    for (uint32_t ri = 0; ri < nrpo; ri++) {
        uint32_t b = rpo[ri];
        const LirTerm *t = &f->blocks.items[b].term;
        if (t->kind == LTERM_JMP && t->target < nb && rpo_num[t->target] >= 0) {
            pcnt[t->target]++; nedges++;
        } else if (t->kind == LTERM_BR) {
            if (t->target < nb && rpo_num[t->target] >= 0) { pcnt[t->target]++; nedges++; }
            if (t->other < nb && t->other != t->target && rpo_num[t->other] >= 0) { pcnt[t->other]++; nedges++; }
        }
    }
    uint32_t *poff = arena_alloc(arena, (nb + 1) * sizeof *poff);
    poff[0] = 0;
    for (uint32_t i = 0; i < nb; i++) poff[i + 1] = poff[i] + pcnt[i];
    uint32_t *preds = arena_alloc(arena, (nedges + 1) * sizeof *preds);
    uint32_t *pred_edge = arena_alloc(arena, (nedges + 1) * sizeof *pred_edge);
    uint32_t *edge_from = arena_alloc(arena, (nedges + 1) * sizeof *edge_from);
    uint32_t *edge_to = arena_alloc(arena, (nedges + 1) * sizeof *edge_to);
    uint32_t *pcur = arena_alloc(arena, nb * sizeof *pcur);
    memcpy(pcur, poff, nb * sizeof *pcur);
    uint32_t *b_edge0 = arena_alloc(arena, nb * sizeof *b_edge0);
    uint32_t *b_edge1 = arena_alloc(arena, nb * sizeof *b_edge1);
    for (uint32_t i = 0; i < nb; i++) { b_edge0[i] = UINT32_MAX; b_edge1[i] = UINT32_MAX; }
    uint32_t ei = 0;
    for (uint32_t ri = 0; ri < nrpo; ri++) {
        uint32_t b = rpo[ri];
        const LirTerm *t = &f->blocks.items[b].term;
        if (t->kind == LTERM_JMP && t->target < nb && rpo_num[t->target] >= 0) {
            uint32_t s = t->target;
            edge_from[ei] = b; edge_to[ei] = s; b_edge0[b] = ei;
            uint32_t pos = pcur[s]++;
            preds[pos] = b; pred_edge[pos] = ei;
            ei++;
        } else if (t->kind == LTERM_BR) {
            if (t->target < nb && rpo_num[t->target] >= 0) {
                uint32_t s = t->target;
                edge_from[ei] = b; edge_to[ei] = s; b_edge0[b] = ei;
                uint32_t pos = pcur[s]++;
                preds[pos] = b; pred_edge[pos] = ei;
                ei++;
            }
            if (t->other < nb && rpo_num[t->other] >= 0) {
                if (t->other == t->target) {
                    b_edge1[b] = b_edge0[b];
                } else {
                    uint32_t s = t->other;
                    edge_from[ei] = b; edge_to[ei] = s; b_edge1[b] = ei;
                    uint32_t pos = pcur[s]++;
                    preds[pos] = b; pred_edge[pos] = ei;
                    ei++;
                }
            }
        }
    }

    /* 3. Cooper-Harvey-Kennedy Dominator Tree + Dominance Frontiers. */
    int32_t *idom = arena_alloc(arena, nb * sizeof *idom);
    for (uint32_t i = 0; i < nb; i++) idom[i] = -1;
    idom[0] = 0;
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t ri = 1; ri < nrpo; ri++) {
            uint32_t b = rpo[ri];
            int32_t new_id = -1;
            for (uint32_t pi = poff[b]; pi < poff[b + 1]; pi++) {
                uint32_t p = preds[pi];
                if (idom[p] < 0) continue;
                if (new_id < 0) {
                    new_id = (int32_t)p;
                } else {
                    uint32_t f1 = p, f2 = (uint32_t)new_id;
                    while (f1 != f2) {
                        while (rpo_num[f1] > rpo_num[f2]) f1 = (uint32_t)idom[f1];
                        while (rpo_num[f2] > rpo_num[f1]) f2 = (uint32_t)idom[f2];
                    }
                    new_id = (int32_t)f1;
                }
            }
            if (new_id >= 0 && idom[b] != new_id) { idom[b] = new_id; changed = true; }
        }
    }

    /* Dominator tree children lists (for iterative preorder renaming). */
    uint32_t *dom_head = arena_alloc(arena, nb * sizeof *dom_head);
    uint32_t *dom_next = arena_alloc(arena, nb * sizeof *dom_next);
    for (uint32_t i = 0; i < nb; i++) { dom_head[i] = UINT32_MAX; dom_next[i] = UINT32_MAX; }
    for (uint32_t ri = nrpo; ri-- > 1; ) {
        uint32_t b = rpo[ri];
        if (idom[b] >= 0 && (uint32_t)idom[b] != b) {
            uint32_t p = (uint32_t)idom[b];
            dom_next[b] = dom_head[p];
            dom_head[p] = b;
        }
    }

    /* Dominance frontiers (bitvector per block: nb <= 512 => 8 x uint64_t per block). */
    uint32_t words = (nb + 63u) / 64u;
    uint64_t *df = arena_alloc(arena, (size_t)nb * words * sizeof *df);
    memset(df, 0, (size_t)nb * words * sizeof *df);
    for (uint32_t ri = 0; ri < nrpo; ri++) {
        uint32_t b = rpo[ri];
        if (pcnt[b] < 2) continue;
        for (uint32_t pi = poff[b]; pi < poff[b + 1]; pi++) {
            int32_t runner = (int32_t)preds[pi];
            while (runner >= 0 && runner != idom[b]) {
                df[(size_t)runner * words + (b >> 6)] |= (1ULL << (b & 63u));
                if (runner == idom[runner]) break;
                runner = idom[runner];
            }
        }
    }

    /* 4. Identify eligible scalar slots & collect their defining blocks. */
    uint32_t *v_sa = arena_alloc(arena, (nv + 1) * sizeof *v_sa);
    uint8_t *v_def_cnt = arena_alloc(arena, (nv + 1) * sizeof *v_def_cnt);
    for (uint32_t v = 0; v <= nv; v++) { v_sa[v] = UINT32_MAX; v_def_cnt[v] = 0; }
    uint32_t *bb_base = arena_alloc(arena, (nb + 1) * sizeof *bb_base);
    uint32_t total_insts = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        bb_base[bi] = total_insts;
        if (rpo_num[bi] >= 0) total_insts += f->blocks.items[bi].insts.len;
    }
    bb_base[nb] = total_insts;

    bool *prom = arena_alloc(arena, (nslots + 1) * sizeof *prom);
    uint32_t *s_defs = arena_alloc(arena, (nslots + 1) * sizeof *s_defs);
    uint32_t *s_loads = arena_alloc(arena, (nslots + 1) * sizeof *s_loads);
    for (uint32_t s = 0; s < nslots; s++) {
        uint8_t t = slot_ty[s];
        prom[s] = slot_ok[s] && (t == LT_I8 || t == LT_I16 || t == LT_I32 || t == LT_I64 || t == LT_PTR);
        s_defs[s] = 0;
        s_loads[s] = 0;
    }

    for (uint32_t ri = 0; ri < nrpo; ri++) {
        uint32_t bi = rpo[ri];
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->dst && in->dst <= nv && v_def_cnt[in->dst] < 2) v_def_cnt[in->dst]++;
            if (in->op == LI_SLOT_ADDR && in->dst && in->dst <= nv && in->imm == 0 && in->slot < nslots)
                v_sa[in->dst] = in->slot;
        }
    }
    for (uint32_t ri = 0; ri < nrpo; ri++) {
        uint32_t bi = rpo[ri];
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_STORE && in->a && in->a <= nv && v_sa[in->a] != UINT32_MAX) {
                uint32_t s = v_sa[in->a];
                if (prom[s]) s_defs[s]++;
            } else if (in->op == LI_LOAD && in->a && in->a <= nv && v_sa[in->a] != UINT32_MAX) {
                uint32_t s = v_sa[in->a];
                if (prom[s]) s_loads[s]++;
            }
        }
    }
    uint32_t nprom = 0;
    for (uint32_t s = 0; s < nslots; s++) {
        if (prom[s] && s_defs[s] > 0 && s_loads[s] > 0) nprom++;
        else prom[s] = false;
    }
    /* Pure register expressions also benefit from SCCP and range analysis. */
    if (stats) stats->ssa_slots_promoted += nprom;

    /* 5. Cytron minimal Phi placement over IDF(def_blocks(s)). */
    Vec(SsaPhi) phis = { 0 };
    uint32_t *b_phi_head = arena_alloc(arena, nb * sizeof *b_phi_head);
    for (uint32_t i = 0; i < nb; i++) b_phi_head[i] = UINT32_MAX;
    Vec(uint32_t) phi_next_in_blk = { 0 };
    Vec(uint32_t) phi_in_val = { 0 };
    Vec(uint32_t) phi_in_edge = { 0 };

    uint32_t *wl = arena_alloc(arena, nb * sizeof *wl);
    uint32_t *has_phi_mark = arena_alloc(arena, nb * sizeof *has_phi_mark);
    uint32_t *in_wl_mark = arena_alloc(arena, nb * sizeof *in_wl_mark);
    memset(has_phi_mark, 0, nb * sizeof *has_phi_mark);
    memset(in_wl_mark, 0, nb * sizeof *in_wl_mark);
    uint32_t mark_gen = 0;

    /* Map each promoted slot -> blocks that store to it. */
    for (uint32_t s = 0; s < nslots; s++) {
        if (!prom[s]) continue;
        mark_gen++;
        uint32_t wlen = 0;
        for (uint32_t ri = 0; ri < nrpo; ri++) {
            uint32_t bi = rpo[ri];
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_STORE && in->a && in->a <= nv && v_sa[in->a] == s) {
                    if (in_wl_mark[bi] != mark_gen) {
                        in_wl_mark[bi] = mark_gen;
                        wl[wlen++] = bi;
                    }
                    break;
                }
            }
        }
        while (wlen > 0) {
            uint32_t b = wl[--wlen];
            for (uint32_t w = 0; w < words; w++) {
                uint64_t bits = df[(size_t)b * words + w];
                while (bits) {
                    uint32_t tz = (uint32_t)__builtin_ctzll(bits);
                    bits &= bits - 1ULL;
                    uint32_t y = (w << 6) + tz;
                    if (y >= nb || has_phi_mark[y] == mark_gen) continue;
                    has_phi_mark[y] = mark_gen;
                    uint32_t pid = phis.len;
                    uint32_t first_in = phi_in_val.len;
                    for (uint32_t pi = poff[y]; pi < poff[y + 1]; pi++) {
                        vec_push(arena, &phi_in_val, 0u);
                        vec_push(arena, &phi_in_edge, pred_edge[pi]);
                    }
                    SsaPhi p = {
                        .block = y, .slot = s, .ssa_id = nv + 1u + pid,
                        .ty = slot_ty[s], .first_in = first_in, .nin = pcnt[y],
                    };
                    vec_push(arena, &phis, p);
                    vec_push(arena, &phi_next_in_blk, b_phi_head[y]);
                    b_phi_head[y] = pid;
                    if (in_wl_mark[y] != mark_gen) {
                        in_wl_mark[y] = mark_gen;
                        wl[wlen++] = y;
                    }
                }
            }
        }
    }
    uint32_t nphis = phis.len;
    if (stats) stats->ssa_phis_inserted += nphis;
    uint32_t nssa = nv + nphis; /* SSA IDs: 1..nv (orig vregs), nv+1..nv+nphis (phis); 0 = BOT sentinel */

    /* 6. Iterative preorder dominator-tree SSA renaming.
     * For every promoted LI_LOAD(s), record `vreg_ssa[dst] = cur_ssa[s]`, and record which
     * store-instruction (if any) provided `cur_ssa[s]` so we can track exact store liveness! */
    uint32_t *vreg_ssa = arena_alloc(arena, (nv + 1) * sizeof *vreg_ssa);
    for (uint32_t v = 0; v <= nv; v++) vreg_ssa[v] = v;
    /* Track which flat store ID (or UINT32_MAX) last wrote each slot at each point. */
    uint32_t *inst_load_store_src = arena_alloc(arena, (total_insts + 1) * sizeof *inst_load_store_src);
    for (uint32_t i = 0; i <= total_insts; i++) inst_load_store_src[i] = UINT32_MAX;
    uint32_t *phi_in_store_src = arena_alloc(arena, (phi_in_val.len + 1) * sizeof *phi_in_store_src);
    for (uint32_t i = 0; i <= phi_in_val.len; i++) phi_in_store_src[i] = UINT32_MAX;

    uint32_t *cur_ssa = arena_alloc(arena, (nslots + 1) * sizeof *cur_ssa);
    uint32_t *cur_st = arena_alloc(arena, (nslots + 1) * sizeof *cur_st);
    for (uint32_t s = 0; s < nslots; s++) { cur_ssa[s] = 0; cur_st[s] = UINT32_MAX; }

    /* Undo log for iterative DFS over dominator tree. */
    typedef struct UndoEnt { uint32_t slot; uint32_t prev_ssa; uint32_t prev_st; } UndoEnt;
    Vec(UndoEnt) undo = { 0 };
    uint32_t *ren_blk = arena_alloc(arena, nb * sizeof *ren_blk);
    uint32_t *ren_child = arena_alloc(arena, nb * sizeof *ren_child);
    uint32_t *ren_mark = arena_alloc(arena, nb * sizeof *ren_mark);
    uint32_t rsp = 0;

    /* Push bb0 */
    ren_blk[rsp] = 0; ren_child[rsp] = dom_head[0]; ren_mark[rsp] = 0; rsp++;
    /* Visit bb0 before entering loop */
    uint32_t init_visit = 0;
    for (;;) {
        uint32_t b = (init_visit == 0) ? 0 : ren_blk[rsp - 1];
        if (init_visit == 0) {
            init_visit = 1;
            goto do_rename_block;
        }
        if (ren_child[rsp - 1] != UINT32_MAX) {
            uint32_t c = ren_child[rsp - 1];
            ren_child[rsp - 1] = dom_next[c];
            ren_blk[rsp] = c;
            ren_child[rsp] = dom_head[c];
            ren_mark[rsp] = undo.len;
            rsp++;
            b = c;
            goto do_rename_block;
        }
        /* Pop undo entries for finished block. */
        uint32_t mark = ren_mark[rsp - 1];
        while (undo.len > mark) {
            UndoEnt u = undo.items[--undo.len];
            cur_ssa[u.slot] = u.prev_ssa;
            cur_st[u.slot] = u.prev_st;
        }
        rsp--;
        if (rsp == 0) break;
        continue;

    do_rename_block:
        /* Push phi defs in `b`. */
        for (uint32_t pid = b_phi_head[b]; pid != UINT32_MAX; pid = phi_next_in_blk.items[pid]) {
            uint32_t s = phis.items[pid].slot;
            vec_push(arena, &undo, ((UndoEnt){ .slot = s, .prev_ssa = cur_ssa[s], .prev_st = cur_st[s] }));
            cur_ssa[s] = phis.items[pid].ssa_id;
            cur_st[s] = UINT32_MAX; /* value comes from phi, not a direct store */
        }
        /* Scan instructions in `b`. */
        const LirBlock *bb = &f->blocks.items[b];
        uint32_t base = bb_base[b];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_LOAD && in->dst && in->dst <= nv && in->a && in->a <= nv &&
                v_sa[in->a] != UINT32_MAX && prom[v_sa[in->a]]) {
                uint32_t s = v_sa[in->a];
                vreg_ssa[in->dst] = cur_ssa[s];
                inst_load_store_src[base + ii] = cur_st[s];
            } else if (in->op == LI_STORE && in->a && in->a <= nv &&
                       v_sa[in->a] != UINT32_MAX && prom[v_sa[in->a]]) {
                uint32_t s = v_sa[in->a];
                uint32_t rhs = (in->b && in->b <= nv) ? vreg_ssa[in->b] : 0;
                vec_push(arena, &undo, ((UndoEnt){ .slot = s, .prev_ssa = cur_ssa[s], .prev_st = cur_st[s] }));
                cur_ssa[s] = rhs;
                cur_st[s] = base + ii;
            }
        }
        /* Fill phi incoming operands in CFG successors of `b`. */
        const LirTerm *t = &bb->term;
        uint32_t succs[2]; uint32_t ns = 0;
        if (t->kind == LTERM_JMP && t->target < nb && rpo_num[t->target] >= 0) succs[ns++] = t->target;
        else if (t->kind == LTERM_BR) {
            if (t->target < nb && rpo_num[t->target] >= 0) succs[ns++] = t->target;
            if (t->other < nb && t->other != t->target && rpo_num[t->other] >= 0) succs[ns++] = t->other;
        }
        for (uint32_t si = 0; si < ns; si++) {
            uint32_t succ = succs[si];
            uint32_t pidx = UINT32_MAX;
            for (uint32_t pi = poff[succ]; pi < poff[succ + 1]; pi++) {
                if (preds[pi] == b) { pidx = pi - poff[succ]; break; }
            }
            if (pidx == UINT32_MAX) continue;
            for (uint32_t pid = b_phi_head[succ]; pid != UINT32_MAX; pid = phi_next_in_blk.items[pid]) {
                uint32_t s = phis.items[pid].slot;
                uint32_t slot_pos = phis.items[pid].first_in + pidx;
                phi_in_val.items[slot_pos] = cur_ssa[s];
                phi_in_store_src[slot_pos] = cur_st[s];
            }
        }
    }

    /* 7. Build def-use chains for linear-time Wegman-Zadeck SCCP. */
    uint32_t *use_head = arena_alloc(arena, (nssa + 1) * sizeof *use_head);
    for (uint32_t i = 0; i <= nssa; i++) use_head[i] = UINT32_MAX;
    Vec(SsaUseNode) uses = { 0 };
    uint32_t *inst_bi = arena_alloc(arena, (total_insts + 1) * sizeof *inst_bi);
    uint32_t *inst_ii = arena_alloc(arena, (total_insts + 1) * sizeof *inst_ii);
    bool *is_prom_load = arena_alloc(arena, (total_insts + 1) * sizeof *is_prom_load);
    memset(is_prom_load, 0, (total_insts + 1) * sizeof *is_prom_load);

    #define ADD_USE(SSA_V, KIND, IDX) do { \
        uint32_t _sv = (SSA_V); \
        if (_sv > 0 && _sv <= nssa) { \
            uint32_t _un = uses.len; \
            vec_push(arena, &uses, ((SsaUseNode){ .kind = (KIND), .idx = (IDX), .next = use_head[_sv] })); \
            use_head[_sv] = _un; \
        } \
    } while (0)

    for (uint32_t ri = 0; ri < nrpo; ri++) {
        uint32_t bi = rpo[ri];
        const LirBlock *bb = &f->blocks.items[bi];
        uint32_t base = bb_base[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            uint32_t id = base + ii;
            inst_bi[id] = bi;
            inst_ii[id] = ii;
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_LOAD && in->dst && in->dst <= nv && in->a && in->a <= nv &&
                v_sa[in->a] != UINT32_MAX && prom[v_sa[in->a]]) {
                is_prom_load[id] = true;
                continue;
            }
            if (in->a && in->a <= nv) ADD_USE(vreg_ssa[in->a], 0, id);
            if (in->b && in->b <= nv) ADD_USE(vreg_ssa[in->b], 0, id);
            if (in->op == LI_SELECT && in->nargs == 1) {
                LirVReg cv = f->call_args.items[in->first_arg];
                if (cv && cv <= nv) ADD_USE(vreg_ssa[cv], 0, id);
            }
        }
        if (bb->term.kind == LTERM_BR && bb->term.val && bb->term.val <= nv)
            ADD_USE(vreg_ssa[bb->term.val], 2, bi);
    }
    for (uint32_t pid = 0; pid < nphis; pid++) {
        const SsaPhi *p = &phis.items[pid];
        for (uint32_t k = 0; k < p->nin; k++)
            ADD_USE(phi_in_val.items[p->first_in + k], 1, pid);
    }
    #undef ADD_USE

    /* 8. Wegman-Zadeck Sparse Conditional Constant Propagation (SCCP).
     * Lattice: 0 = TOP (unreachable), 1 = CONST(lat_val), 2 = BOT (overdefined). */
    uint8_t *lat = arena_alloc(arena, (nssa + 1) * sizeof *lat);
    uint64_t *lat_val = arena_alloc(arena, (nssa + 1) * sizeof *lat_val);
    memset(lat, 0, (nssa + 1) * sizeof *lat);
    memset(lat_val, 0, (nssa + 1) * sizeof *lat_val);
    lat[0] = 2; /* sentinel 0 (param / undef) is always BOT */

    bool *bb_exec = arena_alloc(arena, nb * sizeof *bb_exec);
    bool *edge_exec = arena_alloc(arena, (nedges + 1) * sizeof *edge_exec);
    memset(bb_exec, 0, nb * sizeof *bb_exec);
    memset(edge_exec, 0, (nedges + 1) * sizeof *edge_exec);

    Vec(uint32_t) cfg_wl = { 0 };
    Vec(uint32_t) ssa_wl = { 0 };

    #define UPDATE_LAT(V, NEW_ST, NEW_VAL) do { \
        uint32_t _v = (V); \
        uint8_t _ns = (NEW_ST); \
        uint64_t _nv = (NEW_VAL); \
        if (_v > 0 && _v <= nssa) { \
            if (_ns == 2 && lat[_v] != 2) { \
                lat[_v] = 2; \
                vec_push(arena, &ssa_wl, _v); \
            } else if (_ns == 1) { \
                if (lat[_v] == 0) { \
                    lat[_v] = 1; lat_val[_v] = _nv; \
                    vec_push(arena, &ssa_wl, _v); \
                } else if (lat[_v] == 1 && lat_val[_v] != _nv) { \
                    lat[_v] = 2; \
                    vec_push(arena, &ssa_wl, _v); \
                } \
            } \
        } \
    } while (0)

    #define MARK_EDGE(EID) do { \
        uint32_t _e = (EID); \
        if (_e != UINT32_MAX && !edge_exec[_e]) { \
            edge_exec[_e] = true; \
            vec_push(arena, &cfg_wl, _e); \
        } \
    } while (0)

    #define EVAL_PHI(PID) do { \
        const SsaPhi *_p = &phis.items[(PID)]; \
        uint8_t _st = 0; uint64_t _cv = 0; \
        for (uint32_t _k = 0; _k < _p->nin; _k++) { \
            if (!edge_exec[phi_in_edge.items[_p->first_in + _k]]) continue; \
            uint32_t _iv = phi_in_val.items[_p->first_in + _k]; \
            uint8_t _ist = lat[_iv]; \
            if (_ist == 0) continue; \
            if (_ist == 2) { _st = 2; break; } \
            uint64_t _icv = ssa_mask_ty(lat_val[_iv], _p->ty); \
            if (_st == 0) { _st = 1; _cv = _icv; } \
            else if (_cv != _icv) { _st = 2; break; } \
        } \
        if (_st != 0) UPDATE_LAT(_p->ssa_id, _st, _cv); \
    } while (0)

    #define EVAL_INST(ID) do { \
        uint32_t _id = (ID); \
        if (!is_prom_load[_id]) { \
            const LirInst *_in = &f->blocks.items[inst_bi[_id]].insts.items[inst_ii[_id]]; \
            if (_in->dst && _in->dst <= nv) { \
                if (v_def_cnt[_in->dst] != 1) { \
                    UPDATE_LAT(_in->dst, 2, 0); \
                } else if (_in->op == LI_CONST) { \
                    UPDATE_LAT(_in->dst, 1, ssa_mask_ty(_in->imm, _in->ty)); \
                } else if (_in->op == LI_NOT || _in->op == LI_NEG || \
                           _in->op == LI_SEXT || _in->op == LI_ZEXT || _in->op == LI_TRUNC) { \
                    uint32_t _sa = (_in->a && _in->a <= nv) ? vreg_ssa[_in->a] : 0; \
                    if (lat[_sa] == 2) UPDATE_LAT(_in->dst, 2, 0); \
                    else if (lat[_sa] == 1) { \
                        uint64_t _r = 0; \
                        if (ssa_eval_const_inst(_in, lat_val[_sa], 0, 0, &_r)) \
                            UPDATE_LAT(_in->dst, 1, _r); \
                        else UPDATE_LAT(_in->dst, 2, 0); \
                    } \
                } else if (_in->op == LI_ADD || _in->op == LI_SUB || _in->op == LI_MUL || \
                           _in->op == LI_AND || _in->op == LI_OR  || _in->op == LI_XOR || \
                           _in->op == LI_SHL || _in->op == LI_LSHR || _in->op == LI_ASHR || \
                           _in->op == LI_ROL || _in->op == LI_ROR || \
                           _in->op == LI_ICMP || _in->op == LI_ADD_OVF || _in->op == LI_SUB_OVF || \
                           _in->op == LI_MUL_OVF) { \
                    uint32_t _sa = (_in->a && _in->a <= nv) ? vreg_ssa[_in->a] : 0; \
                    uint32_t _sb = (_in->b && _in->b <= nv) ? vreg_ssa[_in->b] : 0; \
                    if (lat[_sa] == 2 || lat[_sb] == 2) { \
                        /* Short-circuit `x & 0 == 0` and `x * 0 == 0`. */ \
                        if (_in->op == LI_AND && ((lat[_sa] == 1 && lat_val[_sa] == 0) || (lat[_sb] == 1 && lat_val[_sb] == 0))) \
                            UPDATE_LAT(_in->dst, 1, 0); \
                        else UPDATE_LAT(_in->dst, 2, 0); \
                    } else if (lat[_sa] == 1 && lat[_sb] == 1) { \
                        uint64_t _r = 0; \
                        if (ssa_eval_const_inst(_in, lat_val[_sa], lat_val[_sb], 0, &_r)) \
                            UPDATE_LAT(_in->dst, 1, _r); \
                        else UPDATE_LAT(_in->dst, 2, 0); \
                    } \
                } else if (_in->op == LI_SELECT && _in->nargs == 1) { \
                    uint32_t _sa = (_in->a && _in->a <= nv) ? vreg_ssa[_in->a] : 0; \
                    uint32_t _sb = (_in->b && _in->b <= nv) ? vreg_ssa[_in->b] : 0; \
                    LirVReg _cv = f->call_args.items[_in->first_arg]; \
                    uint32_t _sc = (_cv && _cv <= nv) ? vreg_ssa[_cv] : 0; \
                    if (lat[_sc] == 1) { \
                        uint32_t _pick = (lat_val[_sc] != 0) ? _sa : _sb; \
                        if (lat[_pick] == 1) UPDATE_LAT(_in->dst, 1, ssa_mask_ty(lat_val[_pick], _in->ty)); \
                        else if (lat[_pick] == 2) UPDATE_LAT(_in->dst, 2, 0); \
                    } else if (lat[_sc] == 2) { \
                        if (lat[_sa] == 1 && lat[_sb] == 1 && \
                            ssa_mask_ty(lat_val[_sa], _in->ty) == ssa_mask_ty(lat_val[_sb], _in->ty)) \
                            UPDATE_LAT(_in->dst, 1, ssa_mask_ty(lat_val[_sa], _in->ty)); \
                        else if (lat[_sa] == 2 || lat[_sb] == 2 || (lat[_sa] == 1 && lat[_sb] == 1)) \
                            UPDATE_LAT(_in->dst, 2, 0); \
                    } \
                } else { \
                    UPDATE_LAT(_in->dst, 2, 0); \
                } \
            } \
        } \
    } while (0)

    #define EVAL_TERM(BI) do { \
        uint32_t _bi = (BI); \
        const LirTerm *_t = &f->blocks.items[_bi].term; \
        if (_t->kind == LTERM_JMP) { \
            MARK_EDGE(b_edge0[_bi]); \
        } else if (_t->kind == LTERM_BR) { \
            uint32_t _sc = (_t->val && _t->val <= nv) ? vreg_ssa[_t->val] : 0; \
            if (lat[_sc] == 1) { \
                MARK_EDGE(lat_val[_sc] != 0 ? b_edge0[_bi] : b_edge1[_bi]); \
            } else if (lat[_sc] == 2) { \
                MARK_EDGE(b_edge0[_bi]); \
                MARK_EDGE(b_edge1[_bi]); \
            } \
        } \
    } while (0)

    /* Seed bb0 as executable. */
    bb_exec[0] = true;
    for (uint32_t pid = b_phi_head[0]; pid != UINT32_MAX; pid = phi_next_in_blk.items[pid])
        EVAL_PHI(pid);
    for (uint32_t ii = 0; ii < f->blocks.items[0].insts.len; ii++)
        EVAL_INST(bb_base[0] + ii);
    EVAL_TERM(0);

    uint32_t cfg_h = 0, ssa_h = 0;
    while (cfg_h < cfg_wl.len || ssa_h < ssa_wl.len) {
        while (cfg_h < cfg_wl.len) {
            uint32_t e = cfg_wl.items[cfg_h++];
            uint32_t dst_b = edge_to[e];
            bool first_time = !bb_exec[dst_b];
            bb_exec[dst_b] = true;
            for (uint32_t pid = b_phi_head[dst_b]; pid != UINT32_MAX; pid = phi_next_in_blk.items[pid])
                EVAL_PHI(pid);
            if (first_time) {
                uint32_t base = bb_base[dst_b];
                uint32_t n = f->blocks.items[dst_b].insts.len;
                for (uint32_t ii = 0; ii < n; ii++) EVAL_INST(base + ii);
                EVAL_TERM(dst_b);
            }
        }
        while (ssa_h < ssa_wl.len) {
            uint32_t sv = ssa_wl.items[ssa_h++];
            for (uint32_t u = use_head[sv]; u != UINT32_MAX; u = uses.items[u].next) {
                SsaUseNode un = uses.items[u];
                if (un.kind == 0) {
                    if (bb_exec[inst_bi[un.idx]]) EVAL_INST(un.idx);
                } else if (un.kind == 1) {
                    if (bb_exec[phis.items[un.idx].block]) EVAL_PHI(un.idx);
                } else {
                    if (bb_exec[un.idx]) EVAL_TERM(un.idx);
                }
            }
        }
    }
    #undef UPDATE_LAT
    #undef MARK_EDGE
    #undef EVAL_PHI
    #undef EVAL_INST
    #undef EVAL_TERM

    /* 9. Dominator-tree preorder pass: branch-edge predicate refinement (e-SSA) +
     *    non-constant trivial-phi folding + acyclic cross-join upper-bound propagation +
     *    SCCP constant/branch/bounds/ovf rewriting.
     * Use op=255 tombstones so original flat instruction indices remain exact for Step 11! */
    uint64_t *ub = arena_alloc(arena, (nssa + 1) * sizeof *ub);
    uint64_t *lb = arena_alloc(arena, (nssa + 1) * sizeof *lb);
    bool *dom_c = arena_alloc(arena, (nssa + 1) * sizeof *dom_c);
    uint64_t *dom_cv = arena_alloc(arena, (nssa + 1) * sizeof *dom_cv);
    uint32_t *ssa_alias = arena_alloc(arena, (nssa + 1) * sizeof *ssa_alias);
    for (uint32_t i = 0; i <= nssa; i++) {
        dom_c[i] = (lat[i] == 1);
        dom_cv[i] = lat_val[i];
        ub[i] = (lat[i] == 1) ? lat_val[i] : UINT64_MAX;
        lb[i] = (lat[i] == 1) ? lat_val[i] : 0ULL;
        ssa_alias[i] = i;
    }

    /* Resolve non-constant trivial phis (`phi(x, x)` or `phi(x, unreachable)` or `phi(x, self)`). */
    for (int tp_iter = 0; tp_iter < 3; tp_iter++) {
        bool tp_chg = false;
        for (uint32_t pid = 0; pid < nphis; pid++) {
            const SsaPhi *p = &phis.items[pid];
            if (!bb_exec[p->block] || lat[p->ssa_id] == 1 || ssa_alias[p->ssa_id] != p->ssa_id)
                continue;
            uint32_t cand = UINT32_MAX;
            bool ok = true;
            for (uint32_t k = 0; k < p->nin; k++) {
                if (!edge_exec[phi_in_edge.items[p->first_in + k]]) continue;
                uint32_t iv = ssa_alias[phi_in_val.items[p->first_in + k]];
                if (iv == p->ssa_id) continue;
                if (iv == 0) { ok = false; break; }
                if (cand == UINT32_MAX) cand = iv;
                else if (cand != iv) { ok = false; break; }
            }
            if (ok && cand != UINT32_MAX) {
                ssa_alias[p->ssa_id] = cand;
                if (lat[cand] == 1) {
                    lat[p->ssa_id] = 1;
                    lat_val[p->ssa_id] = ssa_mask_ty(lat_val[cand], p->ty);
                    dom_c[p->ssa_id] = true;
                    dom_cv[p->ssa_id] = lat_val[p->ssa_id];
                    ub[p->ssa_id] = lat_val[p->ssa_id];
                }
                tp_chg = true;
            }
        }
        if (!tp_chg) break;
    }

    /* Map original vreg -> defining flat inst id (for branch predicate inspection). */
    uint32_t *v_def_id = arena_alloc(arena, (nv + 1) * sizeof *v_def_id);
    for (uint32_t v = 0; v <= nv; v++) v_def_id[v] = UINT32_MAX;
    for (uint32_t ri = 0; ri < nrpo; ri++) {
        uint32_t bi = rpo[ri];
        if (!bb_exec[bi]) continue;
        uint32_t base = bb_base[bi];
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            LirVReg d = bb->insts.items[ii].dst;
            if (d && d <= nv && v_def_cnt[d] == 1 && !is_prom_load[base + ii])
                v_def_id[d] = base + ii;
        }
    }

    Vec(MagnitudeMask) magnitude_masks = {0};

    /* Iterative preorder DFS over dominator tree with scoped branch-edge fact undo log
     * AND live promoted-slot SSA state (for cross-slot copy equivalence `s_param == s_canon`). */
    typedef struct DomUndo { uint32_t sv; bool prev_c; uint64_t prev_cv; uint64_t prev_ub; } DomUndo;
    Vec(DomUndo) d_undo = { 0 };
    typedef struct DomSlotUndo { uint32_t slot; uint32_t prev_ssa; uint32_t prev_st; } DomSlotUndo;
    Vec(DomSlotUndo) ds_undo = { 0 };
    uint32_t *dom_cur_ssa = arena_alloc(arena, (nslots + 1) * sizeof *dom_cur_ssa);
    uint32_t *dom_cur_st = arena_alloc(arena, (nslots + 1) * sizeof *dom_cur_st);
    for (uint32_t s = 0; s < nslots; s++) { dom_cur_ssa[s] = 0; dom_cur_st[s] = UINT32_MAX; }
    uint32_t *load_redir_slot = arena_alloc(arena, (total_insts + 1) * sizeof *load_redir_slot);
    uint32_t *load_redir_ssa = arena_alloc(arena, (total_insts + 1) * sizeof *load_redir_ssa);
    uint32_t *load_redir_st = arena_alloc(arena, (total_insts + 1) * sizeof *load_redir_st);
    for (uint32_t i = 0; i <= total_insts; i++) {
        load_redir_slot[i] = UINT32_MAX;
        load_redir_ssa[i] = 0;
        load_redir_st[i] = UINT32_MAX;
    }

    uint32_t *d_blk = arena_alloc(arena, nb * sizeof *d_blk);
    uint32_t *d_child = arena_alloc(arena, nb * sizeof *d_child);
    uint32_t *d_mark = arena_alloc(arena, nb * sizeof *d_mark);
    uint32_t *ds_mark = arena_alloc(arena, nb * sizeof *ds_mark);
    uint32_t dsp = 0;
    uint32_t ssa_br_local = 0;

    d_blk[dsp] = 0; d_child[dsp] = dom_head[0]; d_mark[dsp] = 0; ds_mark[dsp] = 0; dsp++;
    uint32_t d_init = 0;
    for (;;) {
        uint32_t bi = (d_init == 0) ? 0 : d_blk[dsp - 1];
        if (d_init == 0) {
            d_init = 1;
            goto do_dom_block;
        }
        if (d_child[dsp - 1] != UINT32_MAX) {
            uint32_t c = d_child[dsp - 1];
            d_child[dsp - 1] = dom_next[c];
            if (!bb_exec[c]) continue;
            d_blk[dsp] = c;
            d_child[dsp] = dom_head[c];
            d_mark[dsp] = d_undo.len;
            ds_mark[dsp] = ds_undo.len;
            dsp++;
            bi = c;
            goto do_dom_block;
        }
        uint32_t mark = d_mark[dsp - 1];
        while (d_undo.len > mark) {
            DomUndo du = d_undo.items[--d_undo.len];
            dom_c[du.sv] = du.prev_c;
            dom_cv[du.sv] = du.prev_cv;
            ub[du.sv] = du.prev_ub;
        }
        uint32_t smark = ds_mark[dsp - 1];
        while (ds_undo.len > smark) {
            DomSlotUndo su = ds_undo.items[--ds_undo.len];
            dom_cur_ssa[su.slot] = su.prev_ssa;
            dom_cur_st[su.slot] = su.prev_st;
        }
        dsp--;
        if (dsp == 0) break;
        continue;

    do_dom_block:
        if (!bb_exec[bi]) continue;

        /* Extract branch-edge predicate fact if `bi` has a single executable predecessor `p`. */
        {
            uint32_t exec_p = UINT32_MAX, exec_cnt = 0;
            for (uint32_t pi = poff[bi]; pi < poff[bi + 1]; pi++) {
                if (edge_exec[pred_edge[pi]]) {
                    exec_p = preds[pi];
                    exec_cnt++;
                }
            }
            if (exec_cnt == 1 && exec_p != UINT32_MAX) {
                const LirTerm *pt = &f->blocks.items[exec_p].term;
                if (pt->kind == LTERM_BR && pt->target != pt->other &&
                    pt->val && pt->val <= nv) {
                    bool is_true = (bi == pt->target);
                    uint32_t c_sv = ssa_alias[vreg_ssa[pt->val]];
                    /* 1. Direct boolean condition: false edge implies cond == 0. */
                    if (!is_true && c_sv > 0 && c_sv <= nssa && !dom_c[c_sv]) {
                        vec_push(arena, &d_undo, ((DomUndo){ .sv = c_sv, .prev_c = dom_c[c_sv], .prev_cv = dom_cv[c_sv], .prev_ub = ub[c_sv] }));
                        dom_c[c_sv] = true; dom_cv[c_sv] = 0; ub[c_sv] = 0;
                    }
                    /* 2. Inspect defining LI_ICMP for `x == C`, `x != C`, `x < C`, `x <= C`. */
                    if (c_sv > 0 && c_sv <= nv && v_def_id[c_sv] < total_insts) {
                        uint32_t cid = v_def_id[c_sv];
                        const LirInst *ci = &f->blocks.items[inst_bi[cid]].insts.items[inst_ii[cid]];
                        if (ci->op == LI_ICMP && ci->a && ci->b && ci->a <= nv && ci->b <= nv) {
                            uint32_t sa = ssa_alias[vreg_ssa[ci->a]];
                            uint32_t sb = ssa_alias[vreg_ssa[ci->b]];
                            uint8_t cond = ci->cond;
                            if (!is_true) {
                                /* Negate comparison for false edge. */
                                switch (cond) {
                                case LC_EQ:  cond = LC_NE;  break;
                                case LC_NE:  cond = LC_EQ;  break;
                                case LC_SLT: cond = LC_SGE; break;
                                case LC_SLE: cond = LC_SGT; break;
                                case LC_SGT: cond = LC_SLE; break;
                                case LC_SGE: cond = LC_SLT; break;
                                case LC_ULT: cond = LC_UGE; break;
                                case LC_ULE: cond = LC_UGT; break;
                                case LC_UGT: cond = LC_ULE; break;
                                case LC_UGE: cond = LC_ULT; break;
                                }
                            }
                            if (cond == LC_EQ) {
                                if (sa > 0 && dom_c[sb] && !dom_c[sa]) {
                                    uint64_t cv = ssa_mask_ty(dom_cv[sb], ci->src_ty);
                                    vec_push(arena, &d_undo, ((DomUndo){ .sv = sa, .prev_c = dom_c[sa], .prev_cv = dom_cv[sa], .prev_ub = ub[sa] }));
                                    dom_c[sa] = true; dom_cv[sa] = cv;
                                    if (cv < ub[sa]) ub[sa] = cv;
                                } else if (sb > 0 && dom_c[sa] && !dom_c[sb]) {
                                    uint64_t cv = ssa_mask_ty(dom_cv[sa], ci->src_ty);
                                    vec_push(arena, &d_undo, ((DomUndo){ .sv = sb, .prev_c = dom_c[sb], .prev_cv = dom_cv[sb], .prev_ub = ub[sb] }));
                                    dom_c[sb] = true; dom_cv[sb] = cv;
                                    if (cv < ub[sb]) ub[sb] = cv;
                                }
                            } else if (cond == LC_ULT && sa > 0 && dom_c[sb] && dom_cv[sb] > 0) {
                                uint64_t nu = ssa_mask_ty(dom_cv[sb], ci->src_ty) - 1ULL;
                                if (nu < ub[sa]) {
                                    vec_push(arena, &d_undo, ((DomUndo){ .sv = sa, .prev_c = dom_c[sa], .prev_cv = dom_cv[sa], .prev_ub = ub[sa] }));
                                    ub[sa] = nu;
                                }
                            } else if (cond == LC_ULE && sa > 0 && dom_c[sb]) {
                                uint64_t nu = ssa_mask_ty(dom_cv[sb], ci->src_ty);
                                if (nu < ub[sa]) {
                                    vec_push(arena, &d_undo, ((DomUndo){ .sv = sa, .prev_c = dom_c[sa], .prev_cv = dom_cv[sa], .prev_ub = ub[sa] }));
                                    ub[sa] = nu;
                                }
                            } else if (cond == LC_UGT && sb > 0 && dom_c[sa] && dom_cv[sa] > 0) {
                                uint64_t nu = ssa_mask_ty(dom_cv[sa], ci->src_ty) - 1ULL;
                                if (nu < ub[sb]) {
                                    vec_push(arena, &d_undo, ((DomUndo){ .sv = sb, .prev_c = dom_c[sb], .prev_cv = dom_cv[sb], .prev_ub = ub[sb] }));
                                    ub[sb] = nu;
                                }
                            } else if (cond == LC_UGE && sb > 0 && dom_c[sa]) {
                                uint64_t nu = ssa_mask_ty(dom_cv[sa], ci->src_ty);
                                if (nu < ub[sb]) {
                                    vec_push(arena, &d_undo, ((DomUndo){ .sv = sb, .prev_c = dom_c[sb], .prev_cv = dom_cv[sb], .prev_ub = ub[sb] }));
                                    ub[sb] = nu;
                                }
                            }
                        }
                    }
                }
            }
        }

        /* Evaluate phis in `bi` for acyclic upper bounds, trivial aliases, and slot SSA state. */
        for (uint32_t pid = b_phi_head[bi]; pid != UINT32_MAX; pid = phi_next_in_blk.items[pid]) {
            const SsaPhi *p = &phis.items[pid];
            vec_push(arena, &ds_undo, ((DomSlotUndo){
                .slot = p->slot, .prev_ssa = dom_cur_ssa[p->slot], .prev_st = dom_cur_st[p->slot],
            }));
            dom_cur_ssa[p->slot] = p->ssa_id;
            dom_cur_st[p->slot] = UINT32_MAX;
            if (dom_c[p->ssa_id]) { ub[p->ssa_id] = dom_cv[p->ssa_id]; continue; }
            uint32_t al = ssa_alias[p->ssa_id];
            if (al != p->ssa_id) {
                if (dom_c[al]) {
                    dom_c[p->ssa_id] = true;
                    dom_cv[p->ssa_id] = ssa_mask_ty(dom_cv[al], p->ty);
                    ub[p->ssa_id] = dom_cv[p->ssa_id];
                } else if (ub[al] < ub[p->ssa_id]) {
                    ub[p->ssa_id] = ub[al];
                }
                continue;
            }
            bool bounded = true;
            bool has_fwd = false;
            uint64_t mx = 0;
            uint64_t mn = UINT64_MAX;
            for (uint32_t k = 0; k < p->nin; k++) {
                uint32_t e = phi_in_edge.items[p->first_in + k];
                if (!edge_exec[e]) continue;
                uint32_t iv = ssa_alias[phi_in_val.items[p->first_in + k]];
                if (rpo_num[edge_from[e]] < rpo_num[bi]) {
                    has_fwd = true;
                    if (ub[iv] > mx) mx = ub[iv];
                    if (lb[iv] < mn) mn = lb[iv];
                } else {
                    /* Backedge: if `iv` is monotonically non-increasing from `p->ssa_id`
                     * (unsigned SUB_OVF, UDIV, LSHR, or AND), it cannot raise `ub[p]`. */
                    bool non_inc = false;
                    uint32_t cur = iv;
                    for (uint32_t step = 0; step < 4; step++) {
                        if (cur == p->ssa_id) { non_inc = true; break; }
                        if (cur == 0 || cur > nv || v_def_id[cur] >= total_insts) break;
                        uint32_t did = v_def_id[cur];
                        const LirInst *di = &f->blocks.items[inst_bi[did]].insts.items[inst_ii[did]];
                        if (di->ty == p->ty && di->a && di->a <= nv &&
                            ((di->op == LI_SUB_OVF && !di->cond) ||
                             di->op == LI_UDIV || di->op == LI_LSHR || di->op == LI_AND)) {
                            cur = ssa_alias[vreg_ssa[di->a]];
                        } else if (di->op == LI_SUB && di->ty == LT_I64 && di->ty == p->ty &&
                                   di->a && di->a <= nv &&
                                   ssa_alias[vreg_ssa[di->a]] == p->ssa_id &&
                                   di->b && di->b <= nv && v_def_id[di->b] < total_insts &&
                                   f->blocks.items[inst_bi[v_def_id[di->b]]].insts.items[inst_ii[v_def_id[di->b]]].op == LI_CONST &&
                                   f->blocks.items[inst_bi[v_def_id[di->b]]].insts.items[inst_ii[v_def_id[di->b]]].imm == 1) {
                            /* Wrapping `p - 1` in `db = inst_bi[did]` cannot underflow if:
                             * (a) `bi` itself branches on `p > anything` to `db`, OR
                             * (b) `db == bi` and every executable incoming edge to `bi` branches on `phi_val > anything`. */
                            static const uint8_t inv_c[10] = { LC_NE, LC_EQ, LC_SGE, LC_SGT, LC_SLE, LC_SLT, LC_UGE, LC_UGT, LC_ULE, LC_ULT };
                            bool pos_ok = false;
                            uint32_t db = inst_bi[did];
                            if (db != bi) {
                                const LirBlock *hb = &f->blocks.items[bi];
                                if (hb->term.kind == LTERM_BR && hb->term.val && hb->term.val <= nv &&
                                    v_def_id[hb->term.val] < total_insts &&
                                    (hb->term.target == db || hb->term.other == db)) {
                                    uint32_t cid = v_def_id[hb->term.val];
                                    const LirInst *ci = &f->blocks.items[inst_bi[cid]].insts.items[inst_ii[cid]];
                                    if (ci->op == LI_ICMP && ci->src_ty == LT_I64 && ci->a && ci->b &&
                                        ci->a <= nv && ci->b <= nv) {
                                        uint32_t ca = ssa_alias[vreg_ssa[ci->a]], cb = ssa_alias[vreg_ssa[ci->b]];
                                        uint8_t cc = (hb->term.target == db) ? ci->cond : (ci->cond < 10 ? inv_c[ci->cond] : 255);
                                        if ((cc == LC_UGT && ca == p->ssa_id) || (cc == LC_ULT && cb == p->ssa_id))
                                            pos_ok = true;
                                    }
                                }
                            } else {
                                pos_ok = true;
                                for (uint32_t k2 = 0; k2 < p->nin; k2++) {
                                    uint32_t e2 = phi_in_edge.items[p->first_in + k2];
                                    if (!edge_exec[e2]) continue;
                                    uint32_t iv2 = ssa_alias[phi_in_val.items[p->first_in + k2]];
                                    const LirBlock *pb = &f->blocks.items[edge_from[e2]];
                                    if (pb->term.kind != LTERM_BR || !pb->term.val || pb->term.val > nv ||
                                        v_def_id[pb->term.val] >= total_insts) { pos_ok = false; break; }
                                    uint32_t cid = v_def_id[pb->term.val];
                                    const LirInst *ci = &f->blocks.items[inst_bi[cid]].insts.items[inst_ii[cid]];
                                    if (ci->op != LI_ICMP || ci->src_ty != LT_I64 || !ci->a || !ci->b ||
                                        ci->a > nv || ci->b > nv) { pos_ok = false; break; }
                                    uint32_t ca = ssa_alias[vreg_ssa[ci->a]], cb = ssa_alias[vreg_ssa[ci->b]];
                                    uint8_t cc = (pb->term.target == bi) ? ci->cond : (ci->cond < 10 ? inv_c[ci->cond] : 255);
                                    if (!((cc == LC_UGT && ca == iv2) || (cc == LC_ULT && cb == iv2))) { pos_ok = false; break; }
                                }
                            }
                            if (pos_ok) cur = p->ssa_id;
                            else break;
                        } else {
                            break;
                        }
                    }
                    if (!non_inc) { bounded = false; break; }
                }
            }
            if (bounded && has_fwd && mx < ub[p->ssa_id]) {
                ub[p->ssa_id] = mx;
            } else if (!bounded && has_fwd && mx < UINT64_MAX && p->ty == LT_I64) {
                /* Counting-up loop induction phi: `p` starts at `<= mx` and every
                 * backedge increments by 1 under a guard `p != C` (or `p + 1 < C`).
                 * By induction, `p <= C` on every iteration of `bi`. */
                uint64_t up_bound = 0;
                bool up_ok = true;
                for (uint32_t k = 0; k < p->nin && up_ok; k++) {
                    uint32_t e = phi_in_edge.items[p->first_in + k];
                    if (!edge_exec[e]) continue;
                    uint32_t src_b = edge_from[e];
                    if (rpo_num[src_b] < rpo_num[bi]) continue;
                    uint32_t iv = ssa_alias[phi_in_val.items[p->first_in + k]];
                    if (iv == 0 || iv > nv || v_def_id[iv] >= total_insts) { up_ok = false; break; }
                    uint32_t did = v_def_id[iv];
                    const LirInst *di = &f->blocks.items[inst_bi[did]].insts.items[inst_ii[did]];
                    if (!((di->op == LI_ADD || (di->op == LI_ADD_OVF && !di->cond)) &&
                          di->ty == LT_I64 && di->a && di->b && di->a <= nv && di->b <= nv)) {
                        up_ok = false; break;
                    }
                    uint32_t da = ssa_alias[vreg_ssa[di->a]], db = ssa_alias[vreg_ssa[di->b]];
                    bool step1 = (da == p->ssa_id && dom_c[db] && dom_cv[db] == 1) ||
                                 (db == p->ssa_id && dom_c[da] && dom_cv[da] == 1);
                    if (!step1) { up_ok = false; break; }

                    bool edge_ok = false;
                    uint64_t eb = 0;
                    const LirBlock *lb = &f->blocks.items[src_b];
                    /* Case 1: latch branches directly on `iv < C` or `iv <= C` back to `bi`. */
                    if (lb->term.kind == LTERM_BR && lb->term.val && lb->term.val <= nv &&
                        v_def_id[lb->term.val] < total_insts &&
                        (lb->term.target == bi || lb->term.other == bi)) {
                        static const uint8_t inv_c[10] = { LC_NE, LC_EQ, LC_SGE, LC_SGT, LC_SLE, LC_SLT, LC_UGE, LC_UGT, LC_ULE, LC_ULT };
                        uint32_t cid = v_def_id[lb->term.val];
                        const LirInst *ci = &f->blocks.items[inst_bi[cid]].insts.items[inst_ii[cid]];
                        if (ci->op == LI_ICMP && ci->src_ty == LT_I64 && ci->a && ci->b &&
                            ci->a <= nv && ci->b <= nv) {
                            uint32_t ca = ssa_alias[vreg_ssa[ci->a]], cb = ssa_alias[vreg_ssa[ci->b]];
                            uint8_t cc = (lb->term.target == bi) ? ci->cond : (ci->cond < 10 ? inv_c[ci->cond] : 255);
                            if (cc == LC_ULT && ca == iv && dom_c[cb] && dom_cv[cb] > mx) {
                                eb = dom_cv[cb] - 1; edge_ok = true;
                            } else if (cc == LC_ULE && ca == iv && dom_c[cb] && dom_cv[cb] >= mx) {
                                eb = dom_cv[cb]; edge_ok = true;
                            }
                        }
                    }
                    /* Case 2: latch has a single executable predecessor `gb` branching on `p == C` (false -> latch)
                     * or `p != C` (true -> latch), the canonical `for (i in lo..=C)` latch shape. */
                    if (!edge_ok) {
                        uint32_t nexec_p = 0, gb_id = UINT32_MAX;
                        for (uint32_t pi = poff[src_b]; pi < poff[src_b + 1]; pi++) {
                            if (edge_exec[pred_edge[pi]]) { nexec_p++; gb_id = preds[pi]; }
                        }
                        if (nexec_p == 1 && gb_id < nb) {
                            const LirBlock *gb = &f->blocks.items[gb_id];
                            if (gb->term.kind == LTERM_BR && gb->term.val && gb->term.val <= nv &&
                                v_def_id[gb->term.val] < total_insts &&
                                (gb->term.target == src_b || gb->term.other == src_b)) {
                                static const uint8_t inv_c[10] = { LC_NE, LC_EQ, LC_SGE, LC_SGT, LC_SLE, LC_SLT, LC_UGE, LC_UGT, LC_ULE, LC_ULT };
                                uint32_t cid = v_def_id[gb->term.val];
                                const LirInst *ci = &f->blocks.items[inst_bi[cid]].insts.items[inst_ii[cid]];
                                if (ci->op == LI_ICMP && ci->src_ty == LT_I64 && ci->a && ci->b &&
                                    ci->a <= nv && ci->b <= nv) {
                                    uint32_t ca = ssa_alias[vreg_ssa[ci->a]], cb = ssa_alias[vreg_ssa[ci->b]];
                                    uint8_t cc = (gb->term.target == src_b) ? ci->cond : (ci->cond < 10 ? inv_c[ci->cond] : 255);
                                    if (cc == LC_NE) {
                                        if (ca == p->ssa_id && dom_c[cb] && dom_cv[cb] >= mx) {
                                            eb = dom_cv[cb]; edge_ok = true;
                                        } else if (cb == p->ssa_id && dom_c[ca] && dom_cv[ca] >= mx) {
                                            eb = dom_cv[ca]; edge_ok = true;
                                        }
                                    } else if (cc == LC_ULT && ca == p->ssa_id && dom_c[cb] && dom_cv[cb] >= mx) {
                                        eb = dom_cv[cb]; edge_ok = true;
                                    }
                                }
                            }
                        }
                    }
                    /* Case 3: unrotated `for (i in lo..C)` loop: header `bi` branches on
                     * `p < C` (or `p <= C`) into `body_b`, and `src_b` is dominated by `body_b`. */
                    if (!edge_ok && f->blocks.items[bi].term.kind == LTERM_BR) {
                        const LirBlock *hb = &f->blocks.items[bi];
                        if (hb->term.val && hb->term.val <= nv && v_def_id[hb->term.val] < total_insts) {
                            static const uint8_t inv_c[10] = { LC_NE, LC_EQ, LC_SGE, LC_SGT, LC_SLE, LC_SLT, LC_UGE, LC_UGT, LC_ULE, LC_ULT };
                            uint32_t cid = v_def_id[hb->term.val];
                            const LirInst *ci = &f->blocks.items[inst_bi[cid]].insts.items[inst_ii[cid]];
                            if (ci->op == LI_ICMP && ci->src_ty == LT_I64 && ci->a && ci->b &&
                                ci->a <= nv && ci->b <= nv) {
                                uint32_t ca = ssa_alias[vreg_ssa[ci->a]], cb = ssa_alias[vreg_ssa[ci->b]];
                                uint32_t succs[2] = { hb->term.target, hb->term.other };
                                for (int si = 0; si < 2 && !edge_ok; si++) {
                                    uint32_t body_b = succs[si];
                                    if (body_b >= nb || body_b == bi) continue;
                                    /* Check if `body_b` dominates `src_b`. */
                                    uint32_t cur_d = src_b;
                                    bool dom_ok = false;
                                    for (uint32_t step = 0; step < nb; step++) {
                                        if (cur_d == body_b) { dom_ok = true; break; }
                                        if (cur_d == bi || cur_d == 0 || idom[cur_d] < 0 || (uint32_t)idom[cur_d] == cur_d) break;
                                        cur_d = (uint32_t)idom[cur_d];
                                    }
                                    if (!dom_ok) continue;
                                    uint8_t cc = (si == 0) ? ci->cond : (ci->cond < 10 ? inv_c[ci->cond] : 255);
                                    if (cc == LC_ULT && ca == p->ssa_id && dom_c[cb] && dom_cv[cb] >= mx) {
                                        eb = dom_cv[cb]; edge_ok = true;
                                    } else if (cc == LC_ULE && ca == p->ssa_id && dom_c[cb] && dom_cv[cb] < UINT64_MAX && dom_cv[cb] + 1 >= mx) {
                                        eb = dom_cv[cb] + 1; edge_ok = true;
                                    }
                                }
                            }
                        }
                    }
                    if (!edge_ok) { up_ok = false; break; }
                    if (eb > up_bound) up_bound = eb;
                }
                if (up_ok && up_bound >= mx && up_bound < ub[p->ssa_id]) {
                    ub[p->ssa_id] = up_bound;
                    if (mn < UINT64_MAX && up_bound < UINT64_MAX && mn > lb[p->ssa_id])
                        lb[p->ssa_id] = mn;
                }
            }
        }

        /* Scan and rewrite instructions in `bi` using SCCP + scoped branch-edge facts. */
        LirBlock *bb = &f->blocks.items[bi];
        uint32_t base = bb_base[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            uint32_t id = base + ii;
            LirInst *in = &bb->insts.items[ii];
            if (is_prom_load[id]) {
                uint32_t sv = ssa_alias[vreg_ssa[in->dst]];
                if (dom_c[sv]) {
                    in->op = LI_CONST;
                    in->imm = ssa_mask_ty(dom_cv[sv], in->ty);
                    in->a = 0; in->b = 0; in->slot = 0;
                    is_prom_load[id] = false; /* no longer reads the slot! */
                    if (stats) stats->ssa_consts_folded++;
                } else if (sv > 0) {
                    /* SSA slot-copy equivalence: if an earlier promoted slot `s2 < s` holds the
                     * exact same SSA value `sv` at this program point, redirect this load to `s2`!
                     * Step 11 will then delete the now-dead copy store to `s`, and Prove/CSE
                     * see the canonical slot `s2` directly. */
                    uint32_t s = v_sa[in->a];
                    uint8_t sty = slot_ty[s];
                    for (uint32_t s2 = 0; s2 < s; s2++) {
                        if (prom[s2] && slot_ty[s2] == sty &&
                            dom_cur_ssa[s2] > 0 && ssa_alias[dom_cur_ssa[s2]] == sv) {
                            load_redir_slot[id] = s2;
                            load_redir_ssa[id] = dom_cur_ssa[s2];
                            load_redir_st[id] = dom_cur_st[s2];
                            break;
                        }
                    }
                }
                continue;
            }
            if (in->op == LI_STORE && in->a && in->a <= nv && v_sa[in->a] != UINT32_MAX && prom[v_sa[in->a]]) {
                uint32_t s = v_sa[in->a];
                uint32_t rhs = (in->b && in->b <= nv) ? vreg_ssa[in->b] : 0;
                vec_push(arena, &ds_undo, ((DomSlotUndo){
                    .slot = s, .prev_ssa = dom_cur_ssa[s], .prev_st = dom_cur_st[s],
                }));
                dom_cur_ssa[s] = rhs;
                dom_cur_st[s] = id;
                continue;
            }
            if (in->op == LI_CHECK_BOUNDS && in->a && in->b && in->a <= nv && in->b <= nv) {
                uint32_t sa = ssa_alias[vreg_ssa[in->a]];
                uint32_t sb = ssa_alias[vreg_ssa[in->b]];
                if (dom_c[sb] && ub[sa] < dom_cv[sb]) {
                    in->op = 255;
                    if (stats) { stats->ssa_bounds_elim++; stats->bounds_eliminated++; }
                    continue;
                }
                /* If the bounds check does not trap, unsigned `sa < sb`, so `sa <= sb - 1`
                 * throughout this block and its dominator subtree. */
                uint64_t bnd_ub = dom_c[sb] ? (dom_cv[sb] > 0 ? dom_cv[sb] - 1ULL : 0ULL)
                                            : (ub[sb] > 0 ? ub[sb] - 1ULL : 0ULL);
                if (sa > 0 && bnd_ub < ub[sa]) {
                    vec_push(arena, &d_undo, ((DomUndo){
                        .sv = sa, .prev_c = dom_c[sa], .prev_cv = dom_cv[sa], .prev_ub = ub[sa],
                    }));
                    ub[sa] = bnd_ub;
                }
            }
            if (in->op == LI_ADD_OVF && !in->cond && in->ty == LT_I64 &&
                in->a && in->b && in->a <= nv && in->b <= nv) {
                uint32_t sa = ssa_alias[vreg_ssa[in->a]];
                uint32_t sb = ssa_alias[vreg_ssa[in->b]];
                if (ub[sa] <= UINT64_MAX - ub[sb]) {
                    in->op = LI_ADD; in->cond = 0;
                    if (stats) { stats->ssa_ovf_elim++; stats->ovf_eliminated++; }
                }
            }
            if (in->op == LI_MUL_OVF && !in->cond && in->ty == LT_I64 &&
                in->a && in->b && in->a <= nv && in->b <= nv) {
                uint32_t sa = ssa_alias[vreg_ssa[in->a]];
                uint32_t sb = ssa_alias[vreg_ssa[in->b]];
                if (ub[sb] == 0 || ub[sa] <= UINT64_MAX / ub[sb]) {
                    in->op = LI_MUL; in->cond = 0;
                    if (stats) { stats->ssa_ovf_elim++; stats->ovf_eliminated++; }
                }
            }
            if (!in->dst || in->dst > nv || v_def_cnt[in->dst] != 1) continue;
            uint32_t sa = (in->a && in->a <= nv) ? ssa_alias[vreg_ssa[in->a]] : 0;
            uint32_t sb = (in->b && in->b <= nv) ? ssa_alias[vreg_ssa[in->b]] : 0;
            /* Evaluate instruction under branch-refined `dom_c` if not already constant. */
            if (!dom_c[in->dst] && in->op != LI_CONST && in->op != LI_LOAD &&
                in->op != LI_CALL && in->op != LI_CALL_INDIRECT && in->op != LI_SLOT_ADDR) {
                uint64_t r = 0;
                bool folded = false;
                if ((in->op == LI_NOT || in->op == LI_NEG ||
                     in->op == LI_SEXT || in->op == LI_ZEXT || in->op == LI_TRUNC) && dom_c[sa]) {
                    folded = ssa_eval_const_inst(in, dom_cv[sa], 0, 0, &r);
                } else if ((in->op == LI_ADD || in->op == LI_SUB || in->op == LI_MUL ||
                            in->op == LI_AND || in->op == LI_OR  || in->op == LI_XOR ||
                            in->op == LI_SHL || in->op == LI_LSHR || in->op == LI_ASHR ||
                            in->op == LI_ROL || in->op == LI_ROR ||
                            in->op == LI_ICMP || in->op == LI_ADD_OVF || in->op == LI_SUB_OVF ||
                            in->op == LI_MUL_OVF) && dom_c[sa] && dom_c[sb]) {
                    folded = ssa_eval_const_inst(in, dom_cv[sa], dom_cv[sb], 0, &r);
                } else if (in->op == LI_ICMP && in->cond >= LC_SLT && in->cond <= LC_UGE &&
                           (dom_c[sa] || dom_c[sb])) {
                    /* Ordering against a constant is monotone across an
                     * unsigned interval, or a signed interval of one sign.
                     * If both endpoints agree, every interior value agrees. */
                    bool left = dom_c[sa];
                    uint64_t bound = left ? ub[sb] : ub[sa];
                    uint64_t mask = ssa_mask_ty(UINT64_MAX, in->src_ty);
                    if (bound > mask) bound = mask;
                    if (in->cond >= LC_ULT || bound <= (mask >> 1)) {
                        uint64_t c = dom_cv[left ? sa : sb], last = 0;
                        if (ssa_eval_const_inst(in, left ? c : 0, left ? 0 : c, 0, &r) &&
                            ssa_eval_const_inst(in, left ? c : bound, left ? bound : c, 0, &last))
                            folded = r == last;
                    }
                } else if (in->op == LI_SELECT && in->nargs == 1) {
                    LirVReg cv = f->call_args.items[in->first_arg];
                    uint32_t sc = (cv && cv <= nv) ? ssa_alias[vreg_ssa[cv]] : 0;
                    if (dom_c[sc]) {
                        uint32_t pick = (dom_cv[sc] != 0) ? sa : sb;
                        if (dom_c[pick]) { r = ssa_mask_ty(dom_cv[pick], in->ty); folded = true; }
                    }
                }
                if (folded) {
                    dom_c[in->dst] = true;
                    dom_cv[in->dst] = r;
                    ub[in->dst] = r;
                }
            }
            if (dom_c[in->dst] && in->op != LI_CONST && in->op != LI_LOAD &&
                in->op != LI_CALL && in->op != LI_CALL_INDIRECT && in->op != LI_SLOT_ADDR) {
                in->op = LI_CONST;
                in->imm = ssa_mask_ty(dom_cv[in->dst], in->ty);
                in->a = 0; in->b = 0; in->slot = 0; in->cond = 0; in->nargs = 0;
                if (stats) stats->ssa_consts_folded++;
                continue;
            }
            /* Update upper bound `ub[in->dst]`. */
            /* (x ^ sign_mask(x)) - sign_mask(x) is the unsigned magnitude.
             * Checked signed subtraction excludes |MIN| on a normal return.
             * A signed remainder cannot itself be MIN, even for divisor MIN. */
            if ((in->op == LI_SUB || (in->op == LI_SUB_OVF && in->cond)) &&
                in->ty >= LT_I8 && in->ty <= LT_I64 &&
                v_def_cnt[in->a] == 1 && v_def_cnt[in->b] == 1 && sa && sb && sa <= nv && sb <= nv &&
                v_def_id[sa] < total_insts && v_def_id[sb] < total_insts) {
                uint32_t xi = v_def_id[sa], mi = v_def_id[sb];
                const LirInst *flip = &f->blocks.items[inst_bi[xi]].insts.items[inst_ii[xi]];
                LirInst *shift = &f->blocks.items[inst_bi[mi]].insts.items[inst_ii[mi]];
                if (flip->op == LI_XOR && shift->op == LI_ASHR && flip->ty == in->ty &&
                    shift->ty == in->ty && v_def_cnt[shift->a] == 1 && v_def_cnt[shift->b] == 1 &&
                    v_def_cnt[flip->a] == 1 && v_def_cnt[flip->b] == 1) {
                    uint32_t x = ssa_alias[vreg_ssa[shift->a]], k = ssa_alias[vreg_ssa[shift->b]];
                    uint32_t left = ssa_alias[vreg_ssa[flip->a]], right = ssa_alias[vreg_ssa[flip->b]];
                    unsigned bits = ssa_bits_ty(in->ty);
                    if (x && (x > nv || v_def_cnt[x] == 1) && dom_c[k] && dom_cv[k] == bits - 1 &&
                        ((left == x && right == sb) || (right == x && left == sb))) {
                        uint64_t limit = UINT64_C(1) << (bits - 1);
                        ub[in->dst] = limit - (in->op == LI_SUB_OVF);
                        if (x <= nv && v_def_id[x] < total_insts) {
                            uint32_t ri = v_def_id[x];
                            const LirInst *rem = &f->blocks.items[inst_bi[ri]].insts.items[inst_ii[ri]];
                            if (rem->op == LI_SREM && rem->ty == in->ty) {
                                vec_push(arena, &magnitude_masks, ((MagnitudeMask){
                                    shift, flip, rem, in}));
                                uint32_t d = ssa_alias[vreg_ssa[rem->b]];
                                if (v_def_cnt[rem->b] == 1 && lat[d] == 1) {
                                    uint64_t c = (uint64_t)ssa_sext_ty(lat_val[d], in->ty);
                                    if ((int64_t)c < 0) c = 0 - c;
                                    if (c) limit = c;
                                }
                                ub[in->dst] = limit - 1;
                                in->op = LI_SUB;
                                in->cond = 0;
                            }
                        }
                        continue;
                    }
                }
            }
            if (in->op == LI_ZEXT) {
                uint32_t sbits = ssa_bits_ty(in->src_ty);
                uint64_t m = (sbits == 64) ? UINT64_MAX : ((1ULL << sbits) - 1ULL);
                ub[in->dst] = (ub[sa] < m) ? ub[sa] : m;
            } else if (in->op == LI_LOAD && (in->ty == LT_I8 || in->ty == LT_I16 || in->ty == LT_I32)) {
                uint32_t sbits = ssa_bits_ty(in->ty);
                ub[in->dst] = (1ULL << sbits) - 1ULL;
            } else if (in->op == LI_AND) {
                ub[in->dst] = ub[sa] < ub[sb] ? ub[sa] : ub[sb];
            } else if (in->op == LI_LSHR && dom_c[sb]) {
                ub[in->dst] = logical_shift_bound(in->ty, ub[sa], dom_cv[sb]);
            } else if (in->op == LI_SHL && in->ty == LT_I64 && dom_c[sb] && dom_cv[sb] < 64 &&
                       ub[sa] <= (UINT64_MAX >> dom_cv[sb])) {
                ub[in->dst] = ub[sa] << dom_cv[sb];
            } else if (in->op == LI_UREM) {
                uint64_t rmax = dom_c[sb] ? (dom_cv[sb] > 0 ? dom_cv[sb] - 1ULL : 0ULL)
                                          : (ub[sb] > 0 ? ub[sb] - 1ULL : 0ULL);
                ub[in->dst] = (ub[sa] < rmax) ? ub[sa] : rmax;
            } else if (in->op == LI_UDIV && dom_c[sb] && dom_cv[sb] > 0) {
                ub[in->dst] = ub[sa] / dom_cv[sb];
            } else if (in->op == LI_ADD && in->ty == LT_I64 && ub[sa] <= UINT64_MAX - ub[sb]) {
                ub[in->dst] = ub[sa] + ub[sb];
            } else if (in->op == LI_MUL && in->ty == LT_I64 &&
                       (ub[sb] == 0 || ub[sa] <= UINT64_MAX / ub[sb])) {
                ub[in->dst] = ub[sa] * ub[sb];
            } else if (in->op == LI_SUB_OVF && !in->cond && in->ty == LT_I64) {
                if (dom_c[sb] && lb[sa] >= dom_cv[sb]) {
                    in->op = LI_SUB;
                    in->cond = 0;
                    lb[in->dst] = lb[sa] - dom_cv[sb];
                }
                if (dom_c[sb])
                    ub[in->dst] = (ub[sa] >= dom_cv[sb]) ? (ub[sa] - dom_cv[sb]) : 0ULL;
                else
                    ub[in->dst] = ub[sa];
            } else if (in->op == LI_SUB && in->ty == LT_I64 && ub[sa] < UINT64_MAX) {
                static const uint8_t inv_c[10] = { LC_NE, LC_EQ, LC_SGE, LC_SGT, LC_SLE, LC_SLT, LC_UGE, LC_UGT, LC_ULE, LC_ULT };
                if (bi > 0 && idom[bi] >= 0 && (uint32_t)idom[bi] != bi) {
                    const LirBlock *pbb = &f->blocks.items[idom[bi]];
                    if (pbb->term.kind == LTERM_BR && pbb->term.val && pbb->term.val <= nv &&
                        v_def_id[pbb->term.val] < total_insts &&
                        (pbb->term.target == bi || pbb->term.other == bi)) {
                        uint32_t cid = v_def_id[pbb->term.val];
                        const LirInst *ci = &f->blocks.items[inst_bi[cid]].insts.items[inst_ii[cid]];
                        if (ci->op == LI_ICMP && ci->src_ty == LT_I64 && ci->a && ci->b &&
                            ci->a <= nv && ci->b <= nv) {
                            uint32_t ca = ssa_alias[vreg_ssa[ci->a]], cb = ssa_alias[vreg_ssa[ci->b]];
                            uint8_t cc = (pbb->term.target == bi) ? ci->cond : (ci->cond < 10 ? inv_c[ci->cond] : 255);
                            if (dom_c[sb] && dom_cv[sb] == 1) {
                                /* `pbb` guards `sa > anything` => `sa >= 1` => `sa - 1 <= ub[sa] - 1`. */
                                if (((cc == LC_UGT && ca == sa) || (cc == LC_ULT && cb == sa)) && ub[sa] >= 1)
                                    ub[in->dst] = ub[sa] - 1ULL;
                            } else if (v_def_id[sa] < total_insts && inst_bi[v_def_id[sa]] == bi) {
                                /* `sa = orig - 1` and `pbb` guards `orig > sb` => `sa >= sb` => `sa - sb <= ub[sa]`. */
                                const LirInst *si = &f->blocks.items[bi].insts.items[inst_ii[v_def_id[sa]]];
                                if (si->op == LI_SUB && si->ty == LT_I64 && si->a && si->b &&
                                    si->a <= nv && si->b <= nv) {
                                    uint32_t orig = ssa_alias[vreg_ssa[si->a]];
                                    uint32_t dec = ssa_alias[vreg_ssa[si->b]];
                                    if (dom_c[dec] && dom_cv[dec] == 1 &&
                                        ((cc == LC_UGT && ca == orig && cb == sb) ||
                                         (cc == LC_ULT && cb == orig && ca == sb)))
                                        ub[in->dst] = ub[sa];
                                }
                            }
                        }
                    }
                }
            } else if (in->op == LI_SELECT && in->nargs == 1) {
                ub[in->dst] = ub[sa] > ub[sb] ? ub[sa] : ub[sb];
            }
        }
        if (bb->term.kind == LTERM_BR && bb->term.val && bb->term.val <= nv) {
            uint32_t sc = ssa_alias[vreg_ssa[bb->term.val]];
            if (dom_c[sc]) {
                bb->term.target = (dom_cv[sc] != 0) ? bb->term.target : bb->term.other;
                bb->term.other = 0;
                bb->term.val = 0;
                bb->term.kind = LTERM_JMP;
                ssa_br_local++;
                if (stats) stats->ssa_branches_folded++;
            }
        }
    }

    if (magnitude_masks.len)
        lir_use_dividend_signs(arena, f, magnitude_masks.items, magnitude_masks.len);

    /* 11. Exact SSA dead-store elimination for promoted slots:
     * A promoted store is live iff a remaining (non-constant-folded) promoted load in an
     * executable block reads it directly or transitively through live phis! */
    bool *store_live = arena_alloc(arena, (total_insts + 1) * sizeof *store_live);
    bool *phi_live = arena_alloc(arena, (nphis + 1) * sizeof *phi_live);
    memset(store_live, 0, (total_insts + 1) * sizeof *store_live);
    memset(phi_live, 0, (nphis + 1) * sizeof *phi_live);
    Vec(uint32_t) pwl = { 0 };

    for (uint32_t ri = 0; ri < nrpo; ri++) {
        uint32_t bi = rpo[ri];
        if (!bb_exec[bi]) continue;
        const LirBlock *bb = &f->blocks.items[bi];
        uint32_t base = bb_base[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            uint32_t id = base + ii;
            if (!is_prom_load[id]) continue;
            const LirInst *in = &bb->insts.items[ii];
            uint32_t sv = (load_redir_slot[id] != UINT32_MAX) ? load_redir_ssa[id] : vreg_ssa[in->dst];
            uint32_t st_src = (load_redir_slot[id] != UINT32_MAX) ? load_redir_st[id] : inst_load_store_src[id];
            if (sv > nv && sv <= nssa) {
                uint32_t pid = sv - nv - 1u;
                if (!phi_live[pid]) { phi_live[pid] = true; vec_push(arena, &pwl, pid); }
            }
            if (st_src < total_insts) store_live[st_src] = true;
        }
    }
    uint32_t ph = 0;
    while (ph < pwl.len) {
        uint32_t pid = pwl.items[ph++];
        const SsaPhi *p = &phis.items[pid];
        for (uint32_t k = 0; k < p->nin; k++) {
            if (!edge_exec[phi_in_edge.items[p->first_in + k]]) continue;
            uint32_t iv = phi_in_val.items[p->first_in + k];
            if (iv > nv && iv <= nssa) {
                uint32_t ipid = iv - nv - 1u;
                if (!phi_live[ipid]) { phi_live[ipid] = true; vec_push(arena, &pwl, ipid); }
            }
            uint32_t st_src = phi_in_store_src[p->first_in + k];
            if (st_src < total_insts) store_live[st_src] = true;
        }
    }

    /* Sweep tombstones, apply slot-copy load redirections, and delete dead stores. */
    for (uint32_t ri = 0; ri < nrpo; ri++) {
        uint32_t bi = rpo[ri];
        if (!bb_exec[bi]) continue;
        LirBlock *bb = &f->blocks.items[bi];
        uint32_t base = bb_base[bi];
        bool any_redir = false;
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            if (load_redir_slot[base + ii] != UINT32_MAX) { any_redir = true; break; }
        }
        if (!any_redir) {
            uint32_t out_n = 0;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == 255) continue;
                if (in->op == LI_STORE && in->a && in->a <= nv && v_sa[in->a] != UINT32_MAX &&
                    prom[v_sa[in->a]] && v_sa[in->a] >= first_temp_slot && !store_live[base + ii]) {
                    if (stats) stats->ssa_dead_stores++;
                    continue;
                }
                bb->insts.items[out_n++] = *in;
            }
            bb->insts.len = out_n;
        } else {
            Vec(LirInst) out = { 0 };
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                uint32_t id = base + ii;
                LirInst in = bb->insts.items[ii];
                if (in.op == 255) continue;
                if (in.op == LI_STORE && in.a && in.a <= nv && v_sa[in.a] != UINT32_MAX &&
                    prom[v_sa[in.a]] && v_sa[in.a] >= first_temp_slot && !store_live[id]) {
                    if (stats) stats->ssa_dead_stores++;
                    continue;
                }
                if (load_redir_slot[id] != UINT32_MAX) {
                    LirVReg vsa_new = ++f->nvregs;
                    vec_push(arena, &out, ((LirInst){
                        .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vsa_new, .slot = load_redir_slot[id],
                        .file_id = in.file_id, .line = in.line,
                    }));
                    in.a = vsa_new;
                }
                vec_push(arena, &out, in);
            }
            bb->insts.items = out.items;
            bb->insts.len = out.len;
            bb->insts.cap = out.cap;
        }
    }

    share_ssa_quotients(arena, f, nv, nssa, rpo, nrpo, idom, bb_exec, v_def_cnt,
                        vreg_ssa, ssa_alias, lat, lat_val);

    /* 12. Lightweight post-SSA jump threading when SCCP folded branches. */
    if (ssa_br_local > 0) {
        for (uint32_t bi = 0; bi < nb; bi++) {
            LirTerm *t = &f->blocks.items[bi].term;
            if (t->kind == LTERM_JMP) {
                for (int hop = 0; hop < 8 && t->target < nb; hop++) {
                    const LirBlock *tb = &f->blocks.items[t->target];
                    if (tb->insts.len == 0 && tb->term.kind == LTERM_JMP && tb->term.target != t->target)
                        t->target = tb->term.target;
                    else break;
                }
            } else if (t->kind == LTERM_BR) {
                for (int hop = 0; hop < 8 && t->target < nb; hop++) {
                    const LirBlock *tb = &f->blocks.items[t->target];
                    if (tb->insts.len == 0 && tb->term.kind == LTERM_JMP && tb->term.target != t->target)
                        t->target = tb->term.target;
                    else break;
                }
                for (int hop = 0; hop < 8 && t->other < nb; hop++) {
                    const LirBlock *tb = &f->blocks.items[t->other];
                    if (tb->insts.len == 0 && tb->term.kind == LTERM_JMP && tb->term.target != t->other)
                        t->other = tb->term.target;
                    else break;
                }
                if (t->target == t->other) {
                    t->kind = LTERM_JMP;
                    t->other = 0;
                    t->val = 0;
                }
            }
        }
    }
}
