/* Portable 64-bit ARM64 Mach-O relocatable object file (MH_OBJECT) writer.
 * Emits __TEXT,__text, optional __TEXT,__const (.rodata), __DATA,__data, and
 * __DWARF,__debug_line sections. Compiles on both macOS and Linux. */
#include "native.h"
#include "platform.h"
#include "dwarf_emit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Portable Mach-O 64-bit constants and structs (no host <mach-o/...> dependency). */
enum {
    KMH_MAGIC_64                  = 0xFEEDFACFu,
    KCPU_TYPE_ARM64               = 0x0100000Cu,
    KCPU_SUBTYPE_ARM64_ALL        = 0,
    KMH_OBJECT                    = 1,
    KMH_SUBSECTIONS_VIA_SYMBOLS   = 0x2000u,

    KLC_SYMTAB                    = 0x02u,
    KLC_DYSYMTAB                  = 0x0Bu,
    KLC_SEGMENT_64                = 0x19u,
    KLC_BUILD_VERSION             = 0x32u,
    KPLATFORM_MACOS               = 1u,

    KS_REGULAR                    = 0x0u,
    KS_ATTR_PURE_INSTRUCTIONS     = 0x80000000u,
    KS_ATTR_SOME_INSTRUCTIONS     = 0x00000400u,
    KS_ATTR_DEBUG                 = 0x02000000u,

    KN_UNDF                       = 0x00u,
    KN_SECT                       = 0x0Eu,
    KN_EXT                        = 0x01u,
    KNO_SECT                      = 0u,

    KARM64_RELOC_UNSIGNED         = 0u,
    KARM64_RELOC_BRANCH26         = 2u,
    KARM64_RELOC_PAGE21           = 3u,
    KARM64_RELOC_PAGEOFF12        = 4u,
};

typedef struct KMachHeader64 {
    uint32_t magic;
    int32_t  cputype;
    int32_t  cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    uint32_t reserved;
} KMachHeader64;

typedef struct KSegmentCmd64 {
    uint32_t cmd;
    uint32_t cmdsize;
    char     segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    int32_t  maxprot;
    int32_t  initprot;
    uint32_t nsects;
    uint32_t flags;
} KSegmentCmd64;

typedef struct KSection64 {
    char     sectname[16];
    char     segname[16];
    uint64_t addr;
    uint64_t size;
    uint32_t offset;
    uint32_t align;
    uint32_t reloff;
    uint32_t nreloc;
    uint32_t flags;
    uint32_t reserved1;
    uint32_t reserved2;
    uint32_t reserved3;
} KSection64;

typedef struct KBuildVersionCmd {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t platform;
    uint32_t minos;
    uint32_t sdk;
    uint32_t ntools;
} KBuildVersionCmd;

typedef struct KSymtabCmd {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t symoff;
    uint32_t nsyms;
    uint32_t stroff;
    uint32_t strsize;
} KSymtabCmd;

typedef struct KDysymtabCmd {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t ilocalsym;
    uint32_t nlocalsym;
    uint32_t iextdefsym;
    uint32_t nextdefsym;
    uint32_t iundefsym;
    uint32_t nundefsym;
    uint32_t tocoff;
    uint32_t ntoc;
    uint32_t modtaboff;
    uint32_t nmodtab;
    uint32_t extrefsymoff;
    uint32_t nextrefsyms;
    uint32_t indirectsymoff;
    uint32_t nindirectsyms;
    uint32_t extreloff;
    uint32_t nextrel;
    uint32_t locreloff;
    uint32_t nlocrel;
} KDysymtabCmd;

typedef struct KNlist64 {
    uint32_t n_strx;
    uint8_t  n_type;
    uint8_t  n_sect;
    uint16_t n_desc;
    uint64_t n_value;
} KNlist64;

typedef struct KRelocInfo {
    int32_t  r_address;
    uint32_t r_word; /* bitfields: symnum:24 | pcrel:1 | length:2 | extern:1 | type:4 */
} KRelocInfo;

static uint32_t pack_macho_reloc(uint32_t symnum, uint32_t pcrel, uint32_t length,
                                 uint32_t is_extern, uint32_t rtype)
{
    return (symnum & 0x00FFFFFFu) | ((pcrel & 1u) << 24) | ((length & 3u) << 25) |
           ((is_extern & 1u) << 27) | ((rtype & 0xFu) << 28);
}

typedef struct SymTable {
    KNlist64 *nlists;
    uint32_t count, cap;
    char *strtab;
    uint32_t str_len, str_cap;
    const char **raw_names;
} SymTable;

static uint32_t strtab_add(SymTable *st, const char *name_with_underscore)
{
    size_t len = strlen(name_with_underscore) + 1;
    if (st->str_len + len > st->str_cap) {
        uint32_t ncap = st->str_cap ? st->str_cap * 2 : 1024;
        while (ncap < st->str_len + len) ncap *= 2;
        st->strtab = realloc(st->strtab, ncap);
        st->str_cap = ncap;
    }
    uint32_t off = st->str_len;
    memcpy(st->strtab + off, name_with_underscore, len);
    st->str_len += (uint32_t)len;
    return off;
}

static uint32_t symtab_find(const SymTable *st, const char *raw_name)
{
    for (uint32_t i = 0; i < st->count; i++) {
        if (strcmp(st->raw_names[i], raw_name) == 0)
            return i;
    }
    return UINT32_MAX;
}

static uint32_t symtab_add(SymTable *st, const char *raw_name, uint8_t n_type,
                           uint8_t n_sect, uint64_t n_value)
{
    if (st->count == st->cap) {
        uint32_t ncap = st->cap ? st->cap * 2 : 64;
        st->nlists = realloc(st->nlists, ncap * sizeof *st->nlists);
        st->raw_names = realloc(st->raw_names, ncap * sizeof *st->raw_names);
        st->cap = ncap;
    }
    char buf[512];
    snprintf(buf, sizeof buf, "_%s", raw_name);
    uint32_t strx = strtab_add(st, buf);
    uint32_t idx = st->count++;
    st->raw_names[idx] = raw_name;
    st->nlists[idx] = (KNlist64){
        .n_strx = strx,
        .n_type = n_type,
        .n_sect = n_sect,
        .n_desc = 0,
        .n_value = n_value,
    };
    return idx;
}

bool macho_write_obj(const TargetSpec *tgt, const NativeObj *obj, const char *path)
{
    if (!tgt || tgt->arch != TARGET_ARCH_AARCH64)
        return false;

    bool has_rodata = obj->rodata.len > 0;
    bool has_data = obj->data.len > 0;
    bool has_dbg_line = obj->debug_lines.len > 0 && obj->debug_files.len > 0;
    NativeByteBuf dbg_line = { 0 };
    NativeByteBuf dbg_abbrev = { 0 };
    NativeByteBuf dbg_info = { 0 };
    NativeDwarfReloc *info_drels = NULL;
    uint32_t ninfo_drels = 0;
    uint32_t dbg_addr_off = 0;
    if (has_dbg_line) {
        dbg_addr_off = dwarf_build_debug_line(tgt, obj, &dbg_line);
        dwarf_build_debug_abbrev(&dbg_abbrev);
        dwarf_build_debug_info(tgt, obj, &dbg_info, &info_drels, &ninfo_drels);
    }

    uint32_t nsects = 1u + (has_rodata ? 1u : 0u) + (has_data ? 1u : 0u) + (has_dbg_line ? 3u : 0u);
    uint8_t rodata_sect = has_rodata ? 2 : 0;
    uint8_t data_sect = has_data ? (uint8_t)(1u + (has_rodata ? 1u : 0u) + 1u) : 0;

    uint32_t text_size = obj->text.len;
    uint32_t rodata_size = obj->rodata.len;
    uint32_t data_size = obj->data.len;
    uint32_t dbg_size = dbg_line.len;
    uint32_t abbrev_size = dbg_abbrev.len;
    uint32_t info_size = dbg_info.len;
    uint32_t cur_vm = text_size;
    uint32_t rodata_vmaddr = (cur_vm + 7u) & ~7u;
    if (has_rodata) cur_vm = rodata_vmaddr + rodata_size;
    uint32_t data_vmaddr = (cur_vm + 7u) & ~7u;
    if (has_data) cur_vm = data_vmaddr + data_size;
    uint32_t dbg_vmaddr = (cur_vm + 7u) & ~7u;
    if (has_dbg_line) cur_vm = dbg_vmaddr + dbg_size;
    uint32_t abbrev_vmaddr = (cur_vm + 7u) & ~7u;
    if (has_dbg_line) cur_vm = abbrev_vmaddr + abbrev_size;
    uint32_t info_vmaddr = (cur_vm + 7u) & ~7u;
    if (has_dbg_line) cur_vm = info_vmaddr + info_size;

    SymTable st = { 0 };
    strtab_add(&st, "");

    /* 1. Defined local symbols first (including _bhop_text, _bhop_rodata, _bhop_data). */
    (void)symtab_add(&st, "bhop_text", KN_SECT, 1, 0);
    for (uint32_t i = 0; i < obj->syms.len; i++) {
        if (!obj->syms.items[i].exported) {
            uint32_t idx = symtab_add(&st, obj->syms.items[i].name, KN_SECT, 1, obj->syms.items[i].offset);
            if (obj->syms.items[i].keep)
                st.nlists[idx].n_desc |= 0x0020u; /* N_NO_DEAD_STRIP */
        }
    }
    uint32_t rodata_sym = UINT32_MAX;
    if (has_rodata)
        rodata_sym = symtab_add(&st, "bhop_rodata", KN_SECT, rodata_sect, rodata_vmaddr);
    uint32_t data_sym = UINT32_MAX;
    if (has_data)
        data_sym = symtab_add(&st, "bhop_data", KN_SECT, data_sect, data_vmaddr);
    uint32_t nlocal = st.count;

    /* 2. Defined external symbols. */
    for (uint32_t i = 0; i < obj->syms.len; i++) {
        if (obj->syms.items[i].exported)
            symtab_add(&st, obj->syms.items[i].name, KN_SECT | KN_EXT, 1, obj->syms.items[i].offset);
    }
    uint32_t nextdef = st.count - nlocal;

    /* 3. Undefined external symbols referenced by text or data relocations. */
    for (uint32_t i = 0; i < obj->relocs.len; i++) {
        const NativeReloc *r = &obj->relocs.items[i];
        if (!r->is_rodata && !r->is_data && r->symbol && symtab_find(&st, r->symbol) == UINT32_MAX)
            symtab_add(&st, r->symbol, KN_UNDF | KN_EXT, KNO_SECT, 0);
    }
    for (uint32_t i = 0; i < obj->data_relocs.len; i++) {
        const NativeReloc *r = &obj->data_relocs.items[i];
        if (!r->is_rodata && !r->is_data && r->symbol && symtab_find(&st, r->symbol) == UINT32_MAX)
            symtab_add(&st, r->symbol, KN_UNDF | KN_EXT, KNO_SECT, 0);
    }
    uint32_t nundef = st.count - nlocal - nextdef;

    /* Build Mach-O relocation entries for __text. */
    KRelocInfo *rels = NULL;
    uint32_t nrels = obj->relocs.len;
    if (nrels > 0) {
        rels = calloc(nrels, sizeof *rels);
        for (uint32_t i = 0; i < nrels; i++) {
            const NativeReloc *r = &obj->relocs.items[i];
            uint32_t symnum = r->is_rodata ? rodata_sym : r->is_data ? data_sym : symtab_find(&st, r->symbol);
            uint32_t pcrel = (r->kind == NREL_ARM64_BRANCH26 || r->kind == NREL_ARM64_JUMP26 ||
                              r->kind == NREL_ARM64_PAGE21) ? 1u : 0u;
            uint32_t rtype = KARM64_RELOC_BRANCH26;
            switch (r->kind) {
            case NREL_ARM64_BRANCH26:
            case NREL_ARM64_JUMP26:    rtype = KARM64_RELOC_BRANCH26; break;
            case NREL_ARM64_PAGE21:    rtype = KARM64_RELOC_PAGE21; break;
            case NREL_ARM64_PAGEOFF12: rtype = KARM64_RELOC_PAGEOFF12; break;
            default:                   rtype = KARM64_RELOC_BRANCH26; break;
            }
            rels[i].r_address = (int32_t)r->offset;
            rels[i].r_word = pack_macho_reloc(symnum, pcrel, 2u, 1u, rtype);
        }
    }

    /* Build Mach-O relocation entries for __DATA,__data. */
    KRelocInfo *drels = NULL;
    uint32_t ndrels = obj->data_relocs.len;
    if (ndrels > 0) {
        drels = calloc(ndrels, sizeof *drels);
        for (uint32_t i = 0; i < ndrels; i++) {
            const NativeReloc *r = &obj->data_relocs.items[i];
            uint32_t symnum = r->is_rodata ? rodata_sym : r->is_data ? data_sym : symtab_find(&st, r->symbol);
            drels[i].r_address = (int32_t)r->offset;
            drels[i].r_word = pack_macho_reloc(symnum, 0u, 3u, 1u, KARM64_RELOC_UNSIGNED);
        }
    }

    /* Relocation entry for __DWARF,__debug_line (DW_LNE_set_address -> section 1 __text). */
    KRelocInfo dbg_rel = { 0 };
    uint32_t ndbg_rels = has_dbg_line ? 1u : 0u;
    if (has_dbg_line) {
        dbg_rel.r_address = (int32_t)dbg_addr_off;
        dbg_rel.r_word = pack_macho_reloc(1u, 0u, 3u, 0u, KARM64_RELOC_UNSIGNED);
    }
    KRelocInfo *info_rels = NULL;
    uint32_t ninfo_rels = 0;
    if (has_dbg_line && ninfo_drels > 0) {
        info_rels = calloc(ninfo_drels, sizeof *info_rels);
        for (uint32_t i = 0; i < ninfo_drels; i++) {
            uint64_t addr = 0;
            if (info_drels[i].symbol) {
                for (uint32_t j = 0; j < obj->syms.len; j++) {
                    if (obj->syms.items[j].name &&
                        strcmp(obj->syms.items[j].name, info_drels[i].symbol) == 0) {
                        addr = obj->syms.items[j].offset;
                        break;
                    }
                }
            }
            memcpy(dbg_info.data + info_drels[i].offset, &addr, 8);
            info_rels[ninfo_rels].r_address = (int32_t)info_drels[i].offset;
            info_rels[ninfo_rels].r_word = pack_macho_reloc(1u, 0u, 3u, 0u, KARM64_RELOC_UNSIGNED);
            ninfo_rels++;
        }
    }

    uint32_t seg_cmdsize = (uint32_t)(sizeof(KSegmentCmd64) + nsects * sizeof(KSection64));
    uint32_t bv_cmdsize = (uint32_t)sizeof(KBuildVersionCmd);
    uint32_t sym_cmdsize = (uint32_t)sizeof(KSymtabCmd);
    uint32_t dysym_cmdsize = (uint32_t)sizeof(KDysymtabCmd);
    uint32_t sizeofcmds = seg_cmdsize + bv_cmdsize + sym_cmdsize + dysym_cmdsize;

    uint32_t text_off = ((uint32_t)sizeof(KMachHeader64) + sizeofcmds + 15u) & ~15u;
    uint32_t cur_file = text_off + text_size;
    uint32_t rodata_off = (cur_file + 7u) & ~7u;
    if (has_rodata) cur_file = rodata_off + rodata_size;
    uint32_t data_off = (cur_file + 7u) & ~7u;
    if (has_data) cur_file = data_off + data_size;
    uint32_t dbg_off = (cur_file + 7u) & ~7u;
    if (has_dbg_line) cur_file = dbg_off + dbg_size;
    uint32_t abbrev_off = (cur_file + 7u) & ~7u;
    if (has_dbg_line) cur_file = abbrev_off + abbrev_size;
    uint32_t info_off = (cur_file + 7u) & ~7u;
    if (has_dbg_line) cur_file = info_off + info_size;

    uint32_t seg_filesize = cur_file - text_off;
    uint32_t seg_vmsize = cur_vm;
    uint32_t reloc_off = (cur_file + 7u) & ~7u;
    uint32_t reloc_bytes = nrels * (uint32_t)sizeof(KRelocInfo);
    uint32_t dreloc_off = reloc_off + reloc_bytes;
    uint32_t dreloc_bytes = ndrels * (uint32_t)sizeof(KRelocInfo);
    uint32_t dbg_reloc_off = dreloc_off + dreloc_bytes;
    uint32_t dbg_reloc_bytes = ndbg_rels * (uint32_t)sizeof(KRelocInfo);
    uint32_t info_reloc_off = dbg_reloc_off + dbg_reloc_bytes;
    uint32_t info_reloc_bytes = ninfo_rels * (uint32_t)sizeof(KRelocInfo);
    uint32_t sym_off = (info_reloc_off + info_reloc_bytes + 7u) & ~7u;
    uint32_t sym_bytes = st.count * (uint32_t)sizeof(KNlist64);
    uint32_t str_off = sym_off + sym_bytes;

    KMachHeader64 hdr = {
        .magic = KMH_MAGIC_64,
        .cputype = KCPU_TYPE_ARM64,
        .cpusubtype = KCPU_SUBTYPE_ARM64_ALL,
        .filetype = KMH_OBJECT,
        .ncmds = 4,
        .sizeofcmds = sizeofcmds,
        .flags = KMH_SUBSECTIONS_VIA_SYMBOLS,
        .reserved = 0,
    };

    KSegmentCmd64 seg = {
        .cmd = KLC_SEGMENT_64,
        .cmdsize = seg_cmdsize,
        .vmaddr = 0,
        .vmsize = seg_vmsize,
        .fileoff = text_off,
        .filesize = seg_filesize,
        .maxprot = 7,
        .initprot = 7,
        .nsects = nsects,
        .flags = 0,
    };

    KSection64 sect_text = { 0 };
    memcpy(sect_text.sectname, "__text", 6);
    memcpy(sect_text.segname, "__TEXT", 6);
    sect_text.addr = 0;
    sect_text.size = text_size;
    sect_text.offset = text_off;
    sect_text.align = 4; /* Preserve 16-byte function alignment when linking. */
    sect_text.reloff = nrels ? reloc_off : 0;
    sect_text.nreloc = nrels;
    sect_text.flags = KS_ATTR_PURE_INSTRUCTIONS | KS_ATTR_SOME_INSTRUCTIONS;

    KSection64 sect_const = { 0 };
    memcpy(sect_const.sectname, "__const", 7);
    memcpy(sect_const.segname, "__TEXT", 6);
    sect_const.addr = rodata_vmaddr;
    sect_const.size = rodata_size;
    sect_const.offset = rodata_off;
    sect_const.align = 3;
    sect_const.flags = KS_REGULAR;

    KSection64 sect_data = { 0 };
    memcpy(sect_data.sectname, "__data", 6);
    memcpy(sect_data.segname, "__DATA", 6);
    sect_data.addr = data_vmaddr;
    sect_data.size = data_size;
    sect_data.offset = data_off;
    sect_data.align = 3;
    sect_data.reloff = ndrels ? dreloc_off : 0;
    sect_data.nreloc = ndrels;
    sect_data.flags = KS_REGULAR;

    KSection64 sect_dbg_line = { 0 };
    memcpy(sect_dbg_line.sectname, "__debug_line", 12);
    memcpy(sect_dbg_line.segname, "__DWARF", 7);
    sect_dbg_line.addr = dbg_vmaddr;
    sect_dbg_line.size = dbg_size;
    sect_dbg_line.offset = dbg_off;
    sect_dbg_line.align = 0;
    sect_dbg_line.reloff = ndbg_rels ? dbg_reloc_off : 0;
    sect_dbg_line.nreloc = ndbg_rels;
    sect_dbg_line.flags = KS_ATTR_DEBUG;

    KSection64 sect_dbg_abbrev = { 0 };
    memcpy(sect_dbg_abbrev.sectname, "__debug_abbrev", 14);
    memcpy(sect_dbg_abbrev.segname, "__DWARF", 7);
    sect_dbg_abbrev.addr = abbrev_vmaddr;
    sect_dbg_abbrev.size = abbrev_size;
    sect_dbg_abbrev.offset = abbrev_off;
    sect_dbg_abbrev.align = 0;
    sect_dbg_abbrev.flags = KS_ATTR_DEBUG;

    KSection64 sect_dbg_info = { 0 };
    memcpy(sect_dbg_info.sectname, "__debug_info", 12);
    memcpy(sect_dbg_info.segname, "__DWARF", 7);
    sect_dbg_info.addr = info_vmaddr;
    sect_dbg_info.size = info_size;
    sect_dbg_info.offset = info_off;
    sect_dbg_info.align = 0;
    sect_dbg_info.reloff = ninfo_rels ? info_reloc_off : 0;
    sect_dbg_info.nreloc = ninfo_rels;
    sect_dbg_info.flags = KS_ATTR_DEBUG;

    KBuildVersionCmd bv = {
        .cmd = KLC_BUILD_VERSION,
        .cmdsize = bv_cmdsize,
        .platform = KPLATFORM_MACOS,
        .minos = (14u << 16),
        .sdk = (14u << 16),
        .ntools = 0,
    };

    KSymtabCmd symcmd = {
        .cmd = KLC_SYMTAB,
        .cmdsize = sym_cmdsize,
        .symoff = sym_off,
        .nsyms = st.count,
        .stroff = str_off,
        .strsize = st.str_len,
    };

    KDysymtabCmd dysym = {
        .cmd = KLC_DYSYMTAB,
        .cmdsize = dysym_cmdsize,
        .ilocalsym = 0,
        .nlocalsym = nlocal,
        .iextdefsym = nlocal,
        .nextdefsym = nextdef,
        .iundefsym = nlocal + nextdef,
        .nundefsym = nundef,
    };

    FILE *f = platform_open_write(path);
    if (!f) {
        free(dbg_line.data); free(dbg_abbrev.data); free(dbg_info.data); free(info_drels); free(info_rels);
        free(rels); free(drels); free(st.nlists); free(st.strtab); free(st.raw_names);
        return false;
    }

    uint8_t zeros[16] = { 0 };
    bool ok = true;
    ok &= fwrite(&hdr, sizeof hdr, 1, f) == 1;
    ok &= fwrite(&seg, sizeof seg, 1, f) == 1;
    ok &= fwrite(&sect_text, sizeof sect_text, 1, f) == 1;
    if (has_rodata)
        ok &= fwrite(&sect_const, sizeof sect_const, 1, f) == 1;
    if (has_data)
        ok &= fwrite(&sect_data, sizeof sect_data, 1, f) == 1;
    if (has_dbg_line) {
        ok &= fwrite(&sect_dbg_line, sizeof sect_dbg_line, 1, f) == 1;
        ok &= fwrite(&sect_dbg_abbrev, sizeof sect_dbg_abbrev, 1, f) == 1;
        ok &= fwrite(&sect_dbg_info, sizeof sect_dbg_info, 1, f) == 1;
    }
    ok &= fwrite(&bv, sizeof bv, 1, f) == 1;
    ok &= fwrite(&symcmd, sizeof symcmd, 1, f) == 1;
    ok &= fwrite(&dysym, sizeof dysym, 1, f) == 1;

    long pos = ftell(f);
    if (pos < (long)text_off)
        ok &= fwrite(zeros, 1, text_off - (uint32_t)pos, f) == text_off - (uint32_t)pos;
    if (text_size > 0)
        ok &= fwrite(obj->text.items, 1, text_size, f) == text_size;

    if (has_rodata) {
        pos = ftell(f);
        if (pos < (long)rodata_off)
            ok &= fwrite(zeros, 1, rodata_off - (uint32_t)pos, f) == rodata_off - (uint32_t)pos;
        ok &= fwrite(obj->rodata.items, 1, rodata_size, f) == rodata_size;
    }

    if (has_data) {
        pos = ftell(f);
        if (pos < (long)data_off)
            ok &= fwrite(zeros, 1, data_off - (uint32_t)pos, f) == data_off - (uint32_t)pos;
        ok &= fwrite(obj->data.items, 1, data_size, f) == data_size;
    }

    if (has_dbg_line) {
        pos = ftell(f);
        if (pos < (long)dbg_off)
            ok &= fwrite(zeros, 1, dbg_off - (uint32_t)pos, f) == dbg_off - (uint32_t)pos;
        ok &= fwrite(dbg_line.data, 1, dbg_size, f) == dbg_size;
        pos = ftell(f);
        if (pos < (long)abbrev_off)
            ok &= fwrite(zeros, 1, abbrev_off - (uint32_t)pos, f) == abbrev_off - (uint32_t)pos;
        ok &= fwrite(dbg_abbrev.data, 1, abbrev_size, f) == abbrev_size;
        pos = ftell(f);
        if (pos < (long)info_off)
            ok &= fwrite(zeros, 1, info_off - (uint32_t)pos, f) == info_off - (uint32_t)pos;
        ok &= fwrite(dbg_info.data, 1, info_size, f) == info_size;
    }

    pos = ftell(f);
    if (pos < (long)reloc_off)
        ok &= fwrite(zeros, 1, reloc_off - (uint32_t)pos, f) == reloc_off - (uint32_t)pos;
    if (nrels > 0)
        ok &= fwrite(rels, sizeof *rels, nrels, f) == nrels;
    if (ndrels > 0)
        ok &= fwrite(drels, sizeof *drels, ndrels, f) == ndrels;
    if (ndbg_rels > 0)
        ok &= fwrite(&dbg_rel, sizeof dbg_rel, 1, f) == 1;
    if (ninfo_rels > 0)
        ok &= fwrite(info_rels, sizeof *info_rels, ninfo_rels, f) == ninfo_rels;

    pos = ftell(f);
    if (pos < (long)sym_off)
        ok &= fwrite(zeros, 1, sym_off - (uint32_t)pos, f) == sym_off - (uint32_t)pos;
    if (st.count > 0)
        ok &= fwrite(st.nlists, sizeof *st.nlists, st.count, f) == st.count;
    if (st.str_len > 0)
        ok &= fwrite(st.strtab, 1, st.str_len, f) == st.str_len;

    ok &= fclose(f) == 0;
    free(dbg_line.data);
    free(dbg_abbrev.data);
    free(dbg_info.data);
    free(info_drels);
    free(info_rels);
    free(rels);
    free(drels);
    free(st.nlists);
    free(st.strtab);
    free(st.raw_names);
    return ok;
}
