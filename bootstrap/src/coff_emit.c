/* ARM64 Windows COFF objects. Encode fields explicitly to keep host structure
 * packing and endianness out of the file format. */
#include "native.h"
#include "platform.h"

#include <string.h>

typedef struct {
    const char *name;
    uint32_t value;
    uint16_t section, type;
    uint8_t storage;
} CoffSymbol;

typedef struct {
    const char *name;
    const uint8_t *bytes;
    uint32_t size, flags;
    const NativeReloc *relocs;
    uint32_t count;
    uint32_t raw_pos, reloc_pos;
} CoffSection;

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

typedef Vec(uint8_t) CoffBytes;
typedef Vec(NativeReloc) CoffRelocs;

static void coff_u16(Arena *a, CoffBytes *b, uint16_t value)
{
    vec_reserve(a, b, b->len + 2);
    put16(b->items + b->len, value);
    b->len += 2;
}

static void coff_u32(Arena *a, CoffBytes *b, uint32_t value)
{
    vec_reserve(a, b, b->len + 4);
    put32(b->items + b->len, value);
    b->len += 4;
}

static void coff_strz(Arena *a, CoffBytes *b, const char *s)
{
    for (; *s; s++)
        vec_push(a, b, (uint8_t)*s);
    vec_push(a, b, 0);
}

static uint32_t cv_subsection(Arena *a, CoffBytes *b, uint32_t kind)
{
    coff_u32(a, b, kind);
    coff_u32(a, b, 0);
    return b->len;
}

static void cv_finish(Arena *a, CoffBytes *b, uint32_t start)
{
    put32(b->items + start - 4, b->len - start);
    while (b->len & 3) vec_push(a, b, 0);
}

static uint32_t cv_rec_begin(Arena *a, CoffBytes *b, uint16_t kind)
{
    uint32_t start = b->len;
    coff_u16(a, b, 0);
    coff_u16(a, b, kind);
    return start;
}

static void cv_rec_end(Arena *a, CoffBytes *b, uint32_t start)
{
    while ((b->len - start) & 3u)
        vec_push(a, b, 0);
    put16(b->items + start, (uint16_t)(b->len - start - 2u));
}

static uint32_t cv_type_index(uint32_t dbg_type)
{
    switch (dbg_type) {
    case LDT_I8:   return 0x0068u; /* T_INT1 */
    case LDT_I16:  return 0x0072u; /* T_INT2 */
    case LDT_I32:  return 0x0074u; /* T_INT4 */
    case LDT_I64:  return 0x0076u; /* T_INT8 */
    case LDT_U8:   return 0x0069u; /* T_UINT1 */
    case LDT_U16:  return 0x0073u; /* T_UINT2 */
    case LDT_U32:  return 0x0075u; /* T_UINT4 */
    case LDT_U64:  return 0x0077u; /* T_UINT8 */
    case LDT_F32:  return 0x0040u; /* T_REAL32 */
    case LDT_F64:  return 0x0041u; /* T_REAL64 */
    case LDT_BOOL: return 0x0030u; /* T_BOOL08 */
    case LDT_CHAR: return 0x007cu; /* T_CHAR32 */
    default:       return 0x0603u; /* T_64PVOID */
    }
}

static void coff_debug_symbols(Arena *a, const NativeObj *obj, CoffBytes *b, CoffRelocs *relocs)
{
    if (!obj->debug_vars.len)
        return;

    /* Emit S_COMPILE3 so CodeView readers know register IDs are ARM64. */
    uint32_t sub = cv_subsection(a, b, 0xf1); /* DEBUG_S_SYMBOLS */
    uint32_t rec = cv_rec_begin(a, b, 0x113cu); /* S_COMPILE3 */
    coff_u32(a, b, 0);      /* flags (language = C) */
    coff_u16(a, b, 0x00f6); /* CV_CFL_ARM64 */
    coff_u16(a, b, 0); coff_u16(a, b, 1); coff_u16(a, b, 0); coff_u16(a, b, 0);
    coff_u16(a, b, 0); coff_u16(a, b, 1); coff_u16(a, b, 0); coff_u16(a, b, 0);
    coff_strz(a, b, "bhopc");
    cv_rec_end(a, b, rec);
    cv_finish(a, b, sub);

    for (uint32_t i = 0; i < obj->syms.len; i++) {
        const NativeSym *fn = &obj->syms.items[i];
        bool has_vars = false;
        for (uint32_t v = 0; v < obj->debug_vars.len; v++) {
            const NativeDebugVar *dv = &obj->debug_vars.items[v];
            if (dv->sym_idx == i && dv->dbg_type != LDT_NONE && dv->name && *dv->name) {
                has_vars = true;
                break;
            }
        }
        if (!has_vars)
            continue;

        sub = cv_subsection(a, b, 0xf1); /* DEBUG_S_SYMBOLS */

        /* S_GPROC32 (0x1110) or S_LPROC32 (0x110f) */
        rec = cv_rec_begin(a, b, fn->exported ? 0x1110u : 0x110fu);
        coff_u32(a, b, 0);        /* pParent */
        coff_u32(a, b, 0);        /* pEnd */
        coff_u32(a, b, 0);        /* pNext */
        coff_u32(a, b, fn->size); /* len */
        coff_u32(a, b, 0);        /* DbgStart */
        coff_u32(a, b, fn->size); /* DbgEnd */
        coff_u32(a, b, 0);        /* typind */
        vec_push(a, relocs, ((NativeReloc){ .offset = b->len, .kind = NREL_COFF_SECREL, .symbol = fn->name }));
        coff_u32(a, b, 0);        /* off */
        vec_push(a, relocs, ((NativeReloc){ .offset = b->len, .kind = NREL_COFF_SECTION, .symbol = fn->name }));
        coff_u16(a, b, 0);        /* seg */
        vec_push(a, b, 0);        /* flags */
        coff_strz(a, b, fn->name);
        cv_rec_end(a, b, rec);

        for (uint32_t v = 0; v < obj->debug_vars.len; v++) {
            const NativeDebugVar *dv = &obj->debug_vars.items[v];
            if (dv->sym_idx != i || dv->dbg_type == LDT_NONE || !dv->name || !*dv->name)
                continue;
            uint32_t ti = cv_type_index(dv->dbg_type);
            if (dv->loc_kind == 0) {
                /* S_REGREL32 (0x1111): FP-relative stack variable (CV_ARM64_FP = 79). */
                rec = cv_rec_begin(a, b, 0x1111u);
                coff_u32(a, b, (uint32_t)dv->loc_val);
                coff_u32(a, b, ti);
                coff_u16(a, b, 79u); /* ARM64_FP */
                coff_strz(a, b, dv->name);
                cv_rec_end(a, b, rec);
            } else if (dv->loc_kind == 1 && dv->loc_val >= 0 && dv->loc_val <= 30) {
                /* S_REGISTER (0x1106): ARM64_X0 = 50 .. ARM64_LR = 80. */
                rec = cv_rec_begin(a, b, 0x1106u);
                coff_u32(a, b, ti);
                coff_u16(a, b, (uint16_t)(50 + dv->loc_val));
                coff_strz(a, b, dv->name);
                cv_rec_end(a, b, rec);
            } else if (dv->loc_kind == 2 && dv->loc_val >= 0 && dv->loc_val <= 31) {
                /* S_REGISTER (0x1106): ARM64_S0 = 100 / ARM64_D0 = 140. */
                rec = cv_rec_begin(a, b, 0x1106u);
                coff_u32(a, b, ti);
                coff_u16(a, b, (uint16_t)((dv->dbg_type == LDT_F32 ? 100 : 140) + dv->loc_val));
                coff_strz(a, b, dv->name);
                cv_rec_end(a, b, rec);
            }
        }

        /* S_END (0x0006) */
        rec = cv_rec_begin(a, b, 0x0006u);
        cv_rec_end(a, b, rec);
        cv_finish(a, b, sub);
    }
}

/* C13 line contributions are relative to a function. Each file block
 * identifies its source by an offset in the checksum subsection. */
static void coff_lines(Arena *a, const NativeObj *obj, CoffBytes *b, CoffRelocs *relocs)
{
    if (!obj->debug_lines.len || !obj->debug_files.len) return;
    coff_u32(a, b, 4); /* CV_SIGNATURE_C13 */
    coff_debug_symbols(a, obj, b, relocs);
    uint32_t start = cv_subsection(a, b, 0xf3); /* DEBUG_S_STRINGTABLE */
    vec_push(a, b, 0);
    uint32_t *names = arena_alloc(a, obj->debug_files.len * sizeof *names);
    for (uint32_t i = 0; i < obj->debug_files.len; i++) {
        names[i] = b->len - start;
        const char *path = obj->debug_files.items[i];
        for (; *path; path++) vec_push(a, b, (uint8_t)*path);
        vec_push(a, b, 0);
    }
    cv_finish(a, b, start);
    start = cv_subsection(a, b, 0xf4); /* DEBUG_S_FILECHKSMS */
    for (uint32_t i = 0; i < obj->debug_files.len; i++) {
        coff_u32(a, b, names[i]);
        coff_u32(a, b, 0); /* no checksum, padded to four-byte alignment */
    }
    cv_finish(a, b, start);
    uint32_t line = 0;
    for (uint32_t i = 0; i < obj->syms.len; i++) {
        const NativeSym *fn = &obj->syms.items[i];
        uint32_t end = fn->offset + fn->size;
        while (line < obj->debug_lines.len && obj->debug_lines.items[line].pc_off < fn->offset) line++;
        if (line == obj->debug_lines.len || obj->debug_lines.items[line].pc_off >= end) continue;
        start = cv_subsection(a, b, 0xf2); /* DEBUG_S_LINES */
        vec_push(a, relocs, ((NativeReloc){ .offset = b->len, .kind = NREL_COFF_SECREL, .symbol = fn->name }));
        coff_u32(a, b, 0);
        vec_push(a, relocs, ((NativeReloc){ .offset = b->len, .kind = NREL_COFF_SECTION, .symbol = fn->name }));
        coff_u32(a, b, 0); /* section index and line flags */
        coff_u32(a, b, fn->size);
        uint32_t block = 0, file = 0;
        while (line < obj->debug_lines.len && obj->debug_lines.items[line].pc_off < end) {
            const NativeLineEntry *e = &obj->debug_lines.items[line++];
            if (line < obj->debug_lines.len && obj->debug_lines.items[line].pc_off == e->pc_off) continue;
            if (file != e->file_id) {
                block = b->len;
                file = e->file_id;
                coff_u32(a, b, (file - 1) * 8);
                coff_u32(a, b, 0);
                coff_u32(a, b, 0);
            }
            coff_u32(a, b, e->pc_off - fn->offset);
            coff_u32(a, b, (e->line & 0x00ffffff) | 0x80000000u);
            put32(b->items + block + 4, (b->len - block - 12) / 8);
            put32(b->items + block + 8, b->len - block);
        }
        cv_finish(a, b, start);
    }
}

/* A function's epilogues mirror its prologue and share the same codes.
 * Fragment exceptionally large bodies at instruction boundaries outside
 * epilogues. end_c marks the phantom prologue on continuation fragments. */
static void coff_unwind(Arena *a, const NativeObj *obj, CoffBytes *pdata, CoffBytes *xdata,
                        CoffRelocs *relocs)
{
    for (uint32_t i = 0; i < obj->win_frames.len; ++i) {
        const NativeWinFrame *f = &obj->win_frames.items[i];
        uint8_t codes[40];
        uint32_t n = 0;
        codes[n++] = 0xe1; /* set_fp */
        codes[n++] = 0x81; /* save_fplr_x, 16 */
        for (uint32_t k = f->count; k; --k) {
            NativeWinSave s = f->saves[k-1];
            unsigned reg = s.reg - (s.fp ? 8u : 19u);
            unsigned opcode = s.pair ? (s.fp ? 0xda00 : 0xcc00) : (s.fp ? 0xde00 : 0xd400);
            opcode |= (reg << (s.pair ? 6 : 5)) | 1; /* pre-index by 16 */
            codes[n++] = (uint8_t)(opcode >> 8);
            codes[n++] = (uint8_t)opcode;
        }
        codes[n++] = 0xe4; /* end */
        uint32_t e = 0, begin = 0;
        while (begin < f->size) {
            uint32_t end = begin + (f->size - begin > 0x7fffcu ? 0x7fffcu : f->size - begin);
            uint32_t first = e;
            while (e < f->epilogues.len && f->epilogues.items[e] < end) {
                uint32_t ep = f->epilogues.items[e];
                if (end - ep < (3u + f->count) * 4) {
                    end = ep;
                    break;
                }
                ++e;
            }
            vec_push(a, relocs, ((NativeReloc){.offset = pdata->len, .kind = NREL_COFF_ADDR32NB, .symbol = ".text"}));
            coff_u32(a, pdata, f->start + begin);
            vec_push(a, relocs, ((NativeReloc){.offset = pdata->len, .kind = NREL_COFF_ADDR32NB, .symbol = ".xdata"}));
            coff_u32(a, pdata, xdata->len);
            uint32_t count = e - first;
            uint32_t words = (n + (begin != 0) + 3u) / 4u;
            uint32_t header = (end - begin) / 4;
            if (count < 32)
                coff_u32(a, xdata, header | (count << 22) | (words << 27));
            else {
                coff_u32(a, xdata, header);
                coff_u32(a, xdata, count | (words << 16));
            }
            for (uint32_t j = first; j < e; ++j)
                coff_u32(a, xdata, ((f->epilogues.items[j] - begin) / 4) | ((uint32_t)(begin != 0) << 22));
            if (begin) vec_push(a, xdata, 0xe5);
            for (uint32_t j = 0; j < n; ++j) vec_push(a, xdata, codes[j]);
            while (xdata->len & 3u) vec_push(a, xdata, 0xe3);
            begin = end;
        }
    }
}

static uint16_t reloc_type(uint8_t kind)
{
    switch (kind) {
    case NREL_ARM64_BRANCH26:
    case NREL_ARM64_JUMP26: return 3; /* BRANCH26 */
    case NREL_ARM64_PAGE21: return 4; /* PAGEBASE_REL21 */
    case NREL_ARM64_PAGEOFF12: return 6; /* PAGEOFFSET_12A */
    case NREL_COFF_ADDR32NB: return 2;
    case NREL_COFF_SECREL: return 8;
    case NREL_COFF_SECTION: return 13;
    case NREL_ARM64_UNSIGNED: return 14; /* ADDR64 */
    default: return 0;
    }
}

bool coff_write_obj(const TargetSpec *tgt, const NativeObj *obj, const char *path)
{
    if (tgt->arch != TARGET_ARCH_AARCH64 || tgt->obj_fmt != TARGET_OBJ_COFF)
        return false;
    Arena arena = {0};
    CoffBytes pdata = {0}, xdata = {0}, debug = {0};
    CoffRelocs unwind_relocs = {0};
    coff_unwind(&arena, obj, &pdata, &xdata, &unwind_relocs);
    CoffRelocs debug_relocs = {0};
    coff_lines(&arena, obj, &debug, &debug_relocs);
    CoffSection sections[] = {
        { ".text", obj->text.items, obj->text.len, 0x60500020, obj->relocs.items, obj->relocs.len, 0, 0 },
        { ".rdata", obj->rodata.items, obj->rodata.len, 0x40700040, NULL, 0, 0, 0 },
        { ".data", obj->data.items, obj->data.len, 0xc0700040, obj->data_relocs.items, obj->data_relocs.len, 0, 0 },
        { ".pdata", pdata.items, pdata.len, 0x40300040, unwind_relocs.items, unwind_relocs.len, 0, 0 },
        { ".xdata", xdata.items, xdata.len, 0x40300040, NULL, 0, 0, 0 },
        { ".debug$S", debug.items, debug.len, 0x42300040, debug_relocs.items, debug_relocs.len, 0, 0 },
    };
    unsigned section_count = debug.len ? 6 : pdata.len ? 5 : 3;
    Interner names;
    interner_init(&names, &arena);
    U32Map indices = {0};
    Vec(CoffSymbol) symbols = {0};
    bool ok = false;
    uint64_t pos = 20 + section_count * 40;
    for (unsigned i = 0; i < section_count; i++) {
        CoffSection *s = &sections[i];
        u32map_put(&arena, &indices, intern(&names, s->name, strlen(s->name)), symbols.len);
        vec_push(&arena, &symbols, ((CoffSymbol){s->name, 0, (uint16_t)(i + 1), 0, 3}));
        pos = (pos + 3) & ~UINT64_C(3);
        s->raw_pos = s->size ? (uint32_t)pos : 0;
        pos += s->size;
        s->reloc_pos = s->count ? (uint32_t)pos : 0;
        pos += 10ull * s->count;
        if (s->count >= UINT16_MAX) {
            s->flags |= 0x01000000; /* IMAGE_SCN_LNK_NRELOC_OVFL */
            pos += 10;
        }
    }
    if (pos > UINT32_MAX)
        goto done;
    uint32_t sym_pos = (uint32_t)pos;
    for (uint32_t j = 0; j < obj->syms.len; j++) {
        NativeSym *s = &obj->syms.items[j];
        Sym key = intern(&names, s->name, strlen(s->name));
        if (u32map_get(&indices, key, NULL))
            goto done;
        u32map_put(&arena, &indices, key, symbols.len);
        vec_push(&arena, &symbols, ((CoffSymbol){s->name, s->offset, 1, 0x20, s->exported ? 2 : 3}));
    }
    for (unsigned i = 0; i < section_count; i++) {
        CoffSection *s = &sections[i];
        for (uint32_t j = 0; j < s->count; j++) {
            const NativeReloc *r = &s->relocs[j];
            bool pointer = r->kind == NREL_ARM64_UNSIGNED;
            if (!reloc_type(r->kind) || pointer != (i == 2) ||
                (!pointer && r->addend) || (uint64_t)r->offset + (pointer ? 8 : r->kind == NREL_COFF_SECTION ? 2 : 4) > s->size)
                goto done;
            if (r->is_rodata || r->is_data)
                continue;
            if (!r->symbol)
                goto done;
            Sym key = intern(&names, r->symbol, strlen(r->symbol));
            if (!u32map_get(&indices, key, NULL)) {
                u32map_put(&arena, &indices, key, symbols.len);
                vec_push(&arena, &symbols, ((CoffSymbol){r->symbol, 0, 0, 0, 2}));
            }
        }
    }
    pos += 18ull * symbols.len;
    uint64_t str_pos = pos;
    pos += 4;
    for (uint32_t j = 0; j < symbols.len; j++) {
        size_t len = strlen(symbols.items[j].name);
        if (len > 8)
            pos += len + 1;
    }
    if (pos > UINT32_MAX)
        goto done;
    uint8_t *file = arena_alloc(&arena, (size_t)pos);
    put16(file, 0xaa64);
    put16(file + 2, (uint16_t)section_count);
    put32(file + 8, sym_pos);
    put32(file + 12, symbols.len);
    for (unsigned i = 0; i < section_count; i++) {
        CoffSection *s = &sections[i];
        uint8_t *h = file + 20 + 40 * i;
        memcpy(h, s->name, strlen(s->name));
        put32(h + 16, s->size);
        put32(h + 20, s->raw_pos);
        put32(h + 24, s->reloc_pos);
        put16(h + 32, s->count >= UINT16_MAX ? UINT16_MAX : (uint16_t)s->count);
        put32(h + 36, s->flags);
        if (s->size)
            memcpy(file + s->raw_pos, s->bytes, s->size);
        uint8_t *record = file + s->reloc_pos;
        if (s->count >= UINT16_MAX) {
            put32(record, s->count + 1);
            record += 10;
        }
        for (uint32_t j = 0; j < s->count; j++, record += 10) {
            const NativeReloc *r = &s->relocs[j];
            uint32_t index = r->is_rodata ? 1 : 2;
            if (!r->is_rodata && !r->is_data) {
                Sym key = intern(&names, r->symbol, strlen(r->symbol));
                u32map_get(&indices, key, &index);
            }
            put32(record, r->offset);
            put32(record + 4, index);
            put16(record + 8, reloc_type(r->kind));
            if (i == 2) {
                uint8_t *slot = file + s->raw_pos + r->offset;
                put32(slot, (uint32_t)r->addend);
                put32(slot + 4, (uint32_t)((uint64_t)r->addend >> 32));
            }
        }
    }
    uint32_t str_len = 4;
    for (uint32_t j = 0; j < symbols.len; j++) {
        CoffSymbol *s = &symbols.items[j];
        uint8_t *record = file + sym_pos + 18ull * j;
        size_t len = strlen(s->name);
        if (len <= 8) {
            memcpy(record, s->name, len);
        } else {
            put32(record + 4, str_len);
            memcpy(file + str_pos + str_len, s->name, len + 1);
            str_len += (uint32_t)len + 1;
        }
        put32(record + 8, s->value);
        put16(record + 12, s->section);
        put16(record + 14, s->type);
        record[16] = s->storage;
    }
    put32(file + str_pos, str_len);
    ok = platform_write_atomic(path, file, (size_t)pos, NULL, 0, PLATFORM_WRITE_DATA);
done:
    arena_release(&arena);
    return ok;
}
