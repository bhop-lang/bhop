/* Shared DWARF v4 .debug_line builder and native backend/writer registries. */
#include "dwarf_emit.h"

#include <stdlib.h>
#include <string.h>

static void bb_push(NativeByteBuf *b, uint8_t v)
{
    if (b->len == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 256;
        b->data = realloc(b->data, b->cap);
    }
    b->data[b->len++] = v;
}

static void bb_u16(NativeByteBuf *b, uint16_t v)
{
    bb_push(b, (uint8_t)(v & 0xFFu));
    bb_push(b, (uint8_t)((v >> 8) & 0xFFu));
}

static void bb_u32(NativeByteBuf *b, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        bb_push(b, (uint8_t)((v >> (i * 8)) & 0xFFu));
}

static void bb_u64(NativeByteBuf *b, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        bb_push(b, (uint8_t)((v >> (i * 8)) & 0xFFu));
}

static void bb_uleb(NativeByteBuf *b, uint64_t v)
{
    do {
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v) byte |= 0x80u;
        bb_push(b, byte);
    } while (v);
}

static void bb_sleb(NativeByteBuf *b, int64_t v)
{
    bool more = true;
    while (more) {
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if ((v == 0 && !(byte & 0x40u)) || (v == -1 && (byte & 0x40u)))
            more = false;
        else
            byte |= 0x80u;
        bb_push(b, byte);
    }
}

uint32_t dwarf_build_debug_line(const TargetSpec *tgt, const NativeObj *obj, NativeByteBuf *out)
{
    uint32_t min_insn_len = (tgt && tgt->arch == TARGET_ARCH_AARCH64) ? 4u : 1u;

    bb_u32(out, 0); /* unit_length patched at end */
    bb_u16(out, 4); /* DWARF v4 */
    uint32_t hlen_pos = out->len;
    bb_u32(out, 0); /* header_length patched below */
    uint32_t hdr_start = out->len;

    bb_push(out, (uint8_t)min_insn_len);
    bb_push(out, 1);                     /* maximum_operations_per_instruction */
    bb_push(out, 1);                     /* default_is_stmt */
    bb_push(out, (uint8_t)(int8_t)-5);   /* line_base */
    bb_push(out, 14);                    /* line_range */
    bb_push(out, 13);                    /* opcode_base */
    static const uint8_t std_lens[12] = { 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1 };
    for (int i = 0; i < 12; i++) bb_push(out, std_lens[i]);
    bb_push(out, 0);                     /* empty include_directories */
    for (uint32_t i = 0; i < obj->debug_files.len; i++) {
        const char *p = obj->debug_files.items[i];
        for (const char *c = p; *c; c++) bb_push(out, (uint8_t)*c);
        bb_push(out, 0);
        bb_uleb(out, 0); /* dir index */
        bb_uleb(out, 0); /* mtime */
        bb_uleb(out, 0); /* size */
    }
    bb_push(out, 0);                     /* end of file_names */

    uint32_t hlen = out->len - hdr_start;
    memcpy(out->data + hlen_pos, &hlen, 4);

    /* DW_LNE_set_address(text_base) */
    bb_push(out, 0);
    bb_uleb(out, 9);
    bb_push(out, 2);
    uint32_t addr_reloc_off = out->len;
    bb_u64(out, 0);

    uint32_t cur_pc = 0, cur_file = 1, cur_line = 1, cur_col = 0;
    for (uint32_t i = 0; i < obj->debug_lines.len; i++) {
        const NativeLineEntry *e = &obj->debug_lines.items[i];
        if (e->pc_off < cur_pc) continue;
        if (e->file_id != cur_file) {
            bb_push(out, 4); /* DW_LNS_set_file */
            bb_uleb(out, e->file_id);
            cur_file = e->file_id;
        }
        if (e->line != cur_line) {
            bb_push(out, 3); /* DW_LNS_advance_line */
            bb_sleb(out, (int64_t)e->line - (int64_t)cur_line);
            cur_line = e->line;
        }
        if (e->col != cur_col) {
            bb_push(out, 5); /* DW_LNS_set_column */
            bb_uleb(out, e->col);
            cur_col = e->col;
        }
        if (e->pc_off > cur_pc) {
            bb_push(out, 2); /* DW_LNS_advance_pc */
            bb_uleb(out, (e->pc_off - cur_pc) / min_insn_len);
            cur_pc = e->pc_off;
        }
        bb_push(out, 1); /* DW_LNS_copy */
    }
    if (obj->text.len > cur_pc) {
        bb_push(out, 2);
        bb_uleb(out, (obj->text.len - cur_pc) / min_insn_len);
    }
    /* DW_LNE_end_sequence */
    bb_push(out, 0);
    bb_uleb(out, 1);
    bb_push(out, 1);

    uint32_t ulen = out->len - 4u;
    memcpy(out->data, &ulen, 4);
    return addr_reloc_off;
}

static void bb_str(NativeByteBuf *b, const char *s)
{
    if (!s) s = "";
    for (; *s; s++) bb_push(b, (uint8_t)*s);
    bb_push(b, 0);
}

void dwarf_build_debug_abbrev(NativeByteBuf *out)
{
    /* Abbrev 1: DW_TAG_compile_unit (0x11), DW_CHILDREN_yes (1) */
    bb_uleb(out, 1); bb_uleb(out, 0x11); bb_push(out, 1);
    bb_uleb(out, 0x25); bb_uleb(out, 0x08); /* DW_AT_producer, DW_FORM_string */
    bb_uleb(out, 0x03); bb_uleb(out, 0x08); /* DW_AT_name, DW_FORM_string */
    bb_uleb(out, 0x1b); bb_uleb(out, 0x08); /* DW_AT_comp_dir, DW_FORM_string */
    bb_uleb(out, 0x11); bb_uleb(out, 0x01); /* DW_AT_low_pc, DW_FORM_addr */
    bb_uleb(out, 0x12); bb_uleb(out, 0x06); /* DW_AT_high_pc, DW_FORM_data4 */
    bb_uleb(out, 0x10); bb_uleb(out, 0x17); /* DW_AT_stmt_list, DW_FORM_sec_offset */
    bb_uleb(out, 0);    bb_uleb(out, 0);

    /* Abbrev 2: DW_TAG_subprogram (0x2e), DW_CHILDREN_no (0) */
    bb_uleb(out, 2); bb_uleb(out, 0x2e); bb_push(out, 0);
    bb_uleb(out, 0x03); bb_uleb(out, 0x08); /* DW_AT_name, DW_FORM_string */
    bb_uleb(out, 0x11); bb_uleb(out, 0x01); /* DW_AT_low_pc, DW_FORM_addr */
    bb_uleb(out, 0x12); bb_uleb(out, 0x06); /* DW_AT_high_pc, DW_FORM_data4 */
    bb_uleb(out, 0);    bb_uleb(out, 0);

    /* Abbrev 3: DW_TAG_subprogram (0x2e), DW_CHILDREN_yes (1) */
    bb_uleb(out, 3); bb_uleb(out, 0x2e); bb_push(out, 1);
    bb_uleb(out, 0x03); bb_uleb(out, 0x08); /* DW_AT_name, DW_FORM_string */
    bb_uleb(out, 0x11); bb_uleb(out, 0x01); /* DW_AT_low_pc, DW_FORM_addr */
    bb_uleb(out, 0x12); bb_uleb(out, 0x06); /* DW_AT_high_pc, DW_FORM_data4 */
    bb_uleb(out, 0x40); bb_uleb(out, 0x18); /* DW_AT_frame_base, DW_FORM_exprloc */
    bb_uleb(out, 0);    bb_uleb(out, 0);

    /* Abbrev 4: DW_TAG_base_type (0x24), DW_CHILDREN_no (0) */
    bb_uleb(out, 4); bb_uleb(out, 0x24); bb_push(out, 0);
    bb_uleb(out, 0x03); bb_uleb(out, 0x08); /* DW_AT_name, DW_FORM_string */
    bb_uleb(out, 0x3e); bb_uleb(out, 0x0b); /* DW_AT_encoding, DW_FORM_data1 */
    bb_uleb(out, 0x0b); bb_uleb(out, 0x0b); /* DW_AT_byte_size, DW_FORM_data1 */
    bb_uleb(out, 0);    bb_uleb(out, 0);

    /* Abbrev 5: DW_TAG_pointer_type (0x0f), DW_CHILDREN_no (0) */
    bb_uleb(out, 5); bb_uleb(out, 0x0f); bb_push(out, 0);
    bb_uleb(out, 0x0b); bb_uleb(out, 0x0b); /* DW_AT_byte_size, DW_FORM_data1 */
    bb_uleb(out, 0x49); bb_uleb(out, 0x13); /* DW_AT_type, DW_FORM_ref4 */
    bb_uleb(out, 0);    bb_uleb(out, 0);

    /* Abbrev 6: DW_TAG_structure_type (0x13), DW_CHILDREN_yes (1) */
    bb_uleb(out, 6); bb_uleb(out, 0x13); bb_push(out, 1);
    bb_uleb(out, 0x03); bb_uleb(out, 0x08); /* DW_AT_name, DW_FORM_string */
    bb_uleb(out, 0x0b); bb_uleb(out, 0x0f); /* DW_AT_byte_size, DW_FORM_udata */
    bb_uleb(out, 0);    bb_uleb(out, 0);

    /* Abbrev 7: DW_TAG_member (0x0d), DW_CHILDREN_no (0) */
    bb_uleb(out, 7); bb_uleb(out, 0x0d); bb_push(out, 0);
    bb_uleb(out, 0x03); bb_uleb(out, 0x08); /* DW_AT_name, DW_FORM_string */
    bb_uleb(out, 0x49); bb_uleb(out, 0x13); /* DW_AT_type, DW_FORM_ref4 */
    bb_uleb(out, 0x38); bb_uleb(out, 0x0f); /* DW_AT_data_member_location, DW_FORM_udata */
    bb_uleb(out, 0);    bb_uleb(out, 0);

    /* Abbrev 8: DW_TAG_formal_parameter (0x05), DW_CHILDREN_no (0) */
    bb_uleb(out, 8); bb_uleb(out, 0x05); bb_push(out, 0);
    bb_uleb(out, 0x03); bb_uleb(out, 0x08); /* DW_AT_name, DW_FORM_string */
    bb_uleb(out, 0x49); bb_uleb(out, 0x13); /* DW_AT_type, DW_FORM_ref4 */
    bb_uleb(out, 0x02); bb_uleb(out, 0x18); /* DW_AT_location, DW_FORM_exprloc */
    bb_uleb(out, 0);    bb_uleb(out, 0);

    /* Abbrev 9: DW_TAG_variable (0x34), DW_CHILDREN_no (0) */
    bb_uleb(out, 9); bb_uleb(out, 0x34); bb_push(out, 0);
    bb_uleb(out, 0x03); bb_uleb(out, 0x08); /* DW_AT_name, DW_FORM_string */
    bb_uleb(out, 0x49); bb_uleb(out, 0x13); /* DW_AT_type, DW_FORM_ref4 */
    bb_uleb(out, 0x02); bb_uleb(out, 0x18); /* DW_AT_location, DW_FORM_exprloc */
    bb_uleb(out, 0);    bb_uleb(out, 0);

    /* End of abbrev table */
    bb_push(out, 0);
}

static uint32_t emit_base_type(NativeByteBuf *out, const char *name, uint8_t enc, uint8_t sz)
{
    uint32_t off = out->len;
    bb_uleb(out, 4);
    bb_str(out, name);
    bb_push(out, enc);
    bb_push(out, sz);
    return off;
}

void dwarf_build_debug_info(const TargetSpec *tgt, const NativeObj *obj, NativeByteBuf *out,
                            NativeDwarfReloc **out_relocs, uint32_t *out_nrelocs)
{
    uint32_t cap = obj->syms.len + 1u;
    NativeDwarfReloc *rels = calloc(cap, sizeof *rels);
    uint32_t nrels = 0;

    bb_u32(out, 0); /* unit_length patched at end */
    bb_u16(out, 4); /* DWARF v4 */
    bb_u32(out, 0); /* debug_abbrev_offset */
    bb_push(out, 8); /* address_size */

    /* Abbrev 1: DW_TAG_compile_unit */
    bb_uleb(out, 1);
    bb_str(out, "bhopc");
    bb_str(out, obj->debug_files.len ? obj->debug_files.items[0] : "<bhop>");
    bb_str(out, ".");
    if (rels) {
        rels[nrels].offset = out->len;
        rels[nrels].symbol = NULL; /* text base */
        nrels++;
    }
    bb_u64(out, 0);              /* DW_AT_low_pc */
    bb_u32(out, obj->text.len);  /* DW_AT_high_pc (offset from low_pc) */
    bb_u32(out, 0);              /* DW_AT_stmt_list */

    /* Emit base types, `bhop_str`, and composite struct/slice types when variables are present. */
    uint32_t type_off[LDT_COUNT];
    memset(type_off, 0, sizeof type_off);
    uint32_t *comp_off = NULL;
    typedef struct RefPatch { uint32_t pos; uint32_t dbg_type; } RefPatch;
    RefPatch *patches = NULL;
    uint32_t npatches = 0, cap_patches = 0;

    if (obj->debug_vars.len > 0) {
        type_off[LDT_I8]   = emit_base_type(out, "i8",   0x05, 1);
        type_off[LDT_I16]  = emit_base_type(out, "i16",  0x05, 2);
        type_off[LDT_I32]  = emit_base_type(out, "i32",  0x05, 4);
        type_off[LDT_I64]  = emit_base_type(out, "i64",  0x05, 8);
        type_off[LDT_U8]   = emit_base_type(out, "u8",   0x07, 1);
        type_off[LDT_U16]  = emit_base_type(out, "u16",  0x07, 2);
        type_off[LDT_U32]  = emit_base_type(out, "u32",  0x07, 4);
        type_off[LDT_U64]  = emit_base_type(out, "u64",  0x07, 8);
        type_off[LDT_F32]  = emit_base_type(out, "f32",  0x04, 4);
        type_off[LDT_F64]  = emit_base_type(out, "f64",  0x04, 8);
        type_off[LDT_BOOL] = emit_base_type(out, "bool", 0x02, 1);
        type_off[LDT_CHAR] = emit_base_type(out, "char", 0x10, 4);
        uint32_t cchar_off = emit_base_type(out, "char_u8", 0x06, 1);
        uint32_t cptr_off = out->len;
        bb_uleb(out, 5);
        bb_push(out, 8);
        bb_u32(out, cchar_off);
        type_off[LDT_PTR] = cptr_off;

        /* bhop_str { ptr: char*, len: u64, buf: void* } */
        uint32_t str_off = out->len;
        bb_uleb(out, 6);
        bb_str(out, "bhop_str");
        bb_uleb(out, 24);
        bb_uleb(out, 7); bb_str(out, "ptr"); bb_u32(out, cptr_off);         bb_uleb(out, 0);
        bb_uleb(out, 7); bb_str(out, "len"); bb_u32(out, type_off[LDT_U64]); bb_uleb(out, 8);
        bb_uleb(out, 7); bb_str(out, "buf"); bb_u32(out, cptr_off);         bb_uleb(out, 16);
        bb_push(out, 0); /* end of bhop_str members */
        type_off[LDT_STR] = str_off;

        if (obj->debug_types.len > 0) {
            comp_off = calloc(obj->debug_types.len, sizeof *comp_off);
            cap_patches = obj->debug_fields.len + obj->debug_types.len + 16u;
            patches = malloc(cap_patches * sizeof *patches);

            for (uint32_t k = 0; k < obj->debug_types.len; k++) {
                const LirDebugCompType *ct = &obj->debug_types.items[k];
                if (ct->kind == LDTK_SLICE) {
                    uint32_t eptr_off = cptr_off;
                    if (ct->elem_type != LDT_NONE && patches && npatches < cap_patches) {
                        eptr_off = out->len;
                        bb_uleb(out, 5);
                        bb_push(out, 8);
                        patches[npatches++] = (RefPatch){ .pos = out->len, .dbg_type = ct->elem_type };
                        bb_u32(out, 0);
                    }
                    comp_off[k] = out->len;
                    bb_uleb(out, 6);
                    bb_str(out, ct->name ? ct->name : "slice");
                    bb_uleb(out, ct->size);
                    bb_uleb(out, 7); bb_str(out, "ptr"); bb_u32(out, eptr_off);         bb_uleb(out, 0);
                    bb_uleb(out, 7); bb_str(out, "len"); bb_u32(out, type_off[LDT_U64]); bb_uleb(out, 8);
                    bb_push(out, 0);
                } else if (ct->kind == LDTK_PTR) {
                    comp_off[k] = out->len;
                    bb_uleb(out, 5);
                    bb_push(out, 8);
                    if (ct->elem_type != LDT_NONE && patches && npatches < cap_patches) {
                        patches[npatches++] = (RefPatch){ .pos = out->len, .dbg_type = ct->elem_type };
                        bb_u32(out, 0);
                    } else {
                        bb_u32(out, type_off[LDT_U8]);
                    }
                } else if (ct->kind == LDTK_STRUCT) {
                    comp_off[k] = out->len;
                    bb_uleb(out, 6);
                    bb_str(out, ct->name ? ct->name : "struct");
                    bb_uleb(out, ct->size);
                    for (uint32_t fi = 0; fi < ct->nfields; fi++) {
                        if (ct->first_field + fi >= obj->debug_fields.len)
                            break;
                        const LirDebugField *df = &obj->debug_fields.items[ct->first_field + fi];
                        if (!patches || npatches >= cap_patches)
                            break;
                        bb_uleb(out, 7);
                        bb_str(out, df->name);
                        patches[npatches++] = (RefPatch){ .pos = out->len, .dbg_type = df->dbg_type };
                        bb_u32(out, 0);
                        bb_uleb(out, df->offset);
                    }
                    bb_push(out, 0);
                }
            }

            /* Resolve all forward DW_AT_type ref4 offsets. */
            for (uint32_t p = 0; p < npatches; p++) {
                uint32_t dt = patches[p].dbg_type;
                uint32_t toff = 0;
                if (dt > LDT_NONE && dt < LDT_COUNT)
                    toff = type_off[dt];
                else if (dt >= LDT_COUNT && dt - LDT_COUNT < obj->debug_types.len)
                    toff = comp_off[dt - LDT_COUNT];
                if (!toff)
                    toff = cptr_off;
                memcpy(out->data + patches[p].pos, &toff, 4);
            }
            free(patches);
        }
    }

    /* Frame base register: AArch64 x29 = DW_OP_reg29 (0x6d); x86_64 rbp = DW_OP_reg6 (0x56). */
    uint8_t fp_op = (tgt && tgt->arch == TARGET_ARCH_AARCH64) ? 0x6du : 0x56u;

    /* Emit DW_TAG_subprogram for each function symbol, with child variable DIEs. */
    for (uint32_t i = 0; i < obj->syms.len; i++) {
        const NativeSym *s = &obj->syms.items[i];
        if (!s->name || s->size == 0) continue;

        bool has_vars = false;
        for (uint32_t v = 0; v < obj->debug_vars.len; v++) {
            if (obj->debug_vars.items[v].sym_idx == i) {
                has_vars = true;
                break;
            }
        }

        bb_uleb(out, has_vars ? 3u : 2u);
        bb_str(out, s->name);
        if (rels) {
            rels[nrels].offset = out->len;
            rels[nrels].symbol = s->name;
            nrels++;
        }
        bb_u64(out, 0);       /* DW_AT_low_pc (relocated to symbol) */
        bb_u32(out, s->size); /* DW_AT_high_pc (byte length) */

        if (has_vars) {
            /* DW_AT_frame_base: 1-byte exprloc [DW_OP_reg29 / DW_OP_reg6] */
            bb_uleb(out, 1);
            bb_push(out, fp_op);

            for (uint32_t v = 0; v < obj->debug_vars.len; v++) {
                const NativeDebugVar *dv = &obj->debug_vars.items[v];
                if (dv->sym_idx != i || dv->dbg_type == LDT_NONE)
                    continue;
                uint32_t toff = 0;
                if (dv->dbg_type < LDT_COUNT)
                    toff = type_off[dv->dbg_type];
                else if (comp_off && dv->dbg_type - LDT_COUNT < obj->debug_types.len)
                    toff = comp_off[dv->dbg_type - LDT_COUNT];
                if (!toff) continue;
                bb_uleb(out, dv->is_param ? 8u : 9u);
                bb_str(out, dv->name);
                bb_u32(out, toff);

                /* Build DWARF location expression. */
                NativeByteBuf loc = { 0 };
                if (dv->loc_kind == 1 && dv->loc_val >= 0 && dv->loc_val < 32) {
                    if (dv->by_ptr) {
                        bb_push(&loc, (uint8_t)(0x70u + (uint32_t)dv->loc_val)); /* DW_OP_bregN */
                        bb_sleb(&loc, 0);
                    } else {
                        bb_push(&loc, (uint8_t)(0x50u + (uint32_t)dv->loc_val)); /* DW_OP_regN */
                    }
                } else if (dv->loc_kind == 2 && dv->loc_val >= 0 && dv->loc_val < 32) {
                    uint32_t fp_base = (tgt && tgt->arch == TARGET_ARCH_AARCH64) ? 64u : 17u;
                    bb_push(&loc, 0x90); /* DW_OP_regx */
                    bb_uleb(&loc, fp_base + (uint32_t)dv->loc_val);
                } else {
                    bb_push(&loc, 0x91); /* DW_OP_fbreg */
                    bb_sleb(&loc, (int64_t)dv->loc_val);
                    if (dv->by_ptr)
                        bb_push(&loc, 0x06); /* DW_OP_deref */
                }
                bb_uleb(out, loc.len);
                for (uint32_t b = 0; b < loc.len; b++)
                    bb_push(out, loc.data[b]);
                free(loc.data);
            }
            bb_push(out, 0); /* end of subprogram children */
        }
    }
    bb_push(out, 0); /* end of CU children */

    free(comp_off);
    uint32_t ulen = out->len - 4u;
    memcpy(out->data, &ulen, 4);
    *out_relocs = rels;
    *out_nrelocs = nrels;
}

static uint32_t sym_str_hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++) {
        h ^= (uint8_t)*s;
        h *= 16777619u;
    }
    return h;
}

void native_apply_debug_syms(const LirProgram *lp, NativeObj *obj)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < lp->funcs.len; i++) {
        const LirFunc *f = lp->funcs.items[i];
        if (f->debug_sym && f->name && strcmp(f->debug_sym, f->name) != 0)
            n++;
    }
    if (!n)
        return;

    uint32_t cap = 16;
    while (cap < n * 2u)
        cap <<= 1;
    typedef struct SymRename { const char *from, *to; } SymRename;
    SymRename *tab = calloc(cap, sizeof *tab);
    if (!tab)
        return;
    uint32_t mask = cap - 1u;
    for (uint32_t i = 0; i < lp->funcs.len; i++) {
        const LirFunc *f = lp->funcs.items[i];
        if (!f->debug_sym || !f->name || strcmp(f->debug_sym, f->name) == 0)
            continue;
        uint32_t slot = sym_str_hash(f->name) & mask;
        while (tab[slot].from)
            slot = (slot + 1u) & mask;
        tab[slot].from = f->name;
        tab[slot].to = f->debug_sym;
    }

    for (uint32_t i = 0; i < obj->syms.len; i++) {
        const char *name = obj->syms.items[i].name;
        if (!name) continue;
        uint32_t slot = sym_str_hash(name) & mask;
        while (tab[slot].from) {
            if (strcmp(tab[slot].from, name) == 0) {
                obj->syms.items[i].name = tab[slot].to;
                break;
            }
            slot = (slot + 1u) & mask;
        }
    }
    for (uint32_t i = 0; i < obj->relocs.len; i++) {
        NativeReloc *r = &obj->relocs.items[i];
        if (r->is_rodata || r->is_data || !r->symbol) continue;
        uint32_t slot = sym_str_hash(r->symbol) & mask;
        while (tab[slot].from) {
            if (strcmp(tab[slot].from, r->symbol) == 0) {
                r->symbol = tab[slot].to;
                break;
            }
            slot = (slot + 1u) & mask;
        }
    }
    for (uint32_t i = 0; i < obj->data_relocs.len; i++) {
        NativeReloc *r = &obj->data_relocs.items[i];
        if (r->is_rodata || r->is_data || !r->symbol) continue;
        uint32_t slot = sym_str_hash(r->symbol) & mask;
        while (tab[slot].from) {
            if (strcmp(tab[slot].from, r->symbol) == 0) {
                r->symbol = tab[slot].to;
                break;
            }
            slot = (slot + 1u) & mask;
        }
    }
    free(tab);
}

static const ArchBackend ARCH_BACKENDS[] = {
    { TARGET_ARCH_AARCH64, TARGET_ABI_WINDOWS_ARM64, TARGET_OBJ_COFF, "aarch64", arm64_emit_program },
    { TARGET_ARCH_X86_64, TARGET_ABI_SYSV_AMD64, TARGET_OBJ_ELF64, "x86_64", x86_64_emit_program },
    { TARGET_ARCH_AARCH64, TARGET_ABI_AAPCS64_LINUX, TARGET_OBJ_ELF64, "aarch64", arm64_emit_program },
    { TARGET_ARCH_AARCH64, TARGET_ABI_AAPCS64_DARWIN, TARGET_OBJ_MACHO64, "aarch64", arm64_emit_program },
};

static const ObjWriter OBJ_WRITERS[] = {
    { TARGET_OBJ_COFF,    "coff",    coff_write_obj },
    { TARGET_OBJ_ELF64,   "elf64",   elf_write_obj },
    { TARGET_OBJ_MACHO64, "macho64", macho_write_obj },
};

const ArchBackend *native_arch_backend(const TargetSpec *tgt)
{
    for (size_t i = 0; i < sizeof ARCH_BACKENDS / sizeof ARCH_BACKENDS[0]; i++) {
        const ArchBackend *backend = &ARCH_BACKENDS[i];
        if (backend->arch == tgt->arch && backend->abi == tgt->abi && backend->fmt == tgt->obj_fmt)
            return backend;
    }
    return NULL;
}

const ObjWriter *native_obj_writer(TargetObjFmt fmt)
{
    for (size_t i = 0; i < sizeof OBJ_WRITERS / sizeof OBJ_WRITERS[0]; i++) {
        if (OBJ_WRITERS[i].fmt == fmt)
            return &OBJ_WRITERS[i];
    }
    return NULL;
}
