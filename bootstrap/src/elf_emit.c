/* Portable 64-bit ELF relocatable object file (ET_REL) writer.
 * Emits .text, optional .rodata/.data/.debug_line, .note.GNU-stack,
 * .symtab, .strtab, .shstrtab, and .rela.* sections. */
#include "native.h"
#include "platform.h"
#include "dwarf_emit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Portable ELF64 definitions (no host <elf.h> dependency). */
enum {
    KELF_CLASS64   = 2,
    KELF_DATA2LSB  = 1,
    KELF_CURRENT   = 1,
    KELF_ET_REL    = 1,
    KELF_EM_X86_64 = 62,
    KELF_EM_AARCH64 = 183,

    KELF_SHT_NULL     = 0,
    KELF_SHT_PROGBITS = 1,
    KELF_SHT_SYMTAB   = 2,
    KELF_SHT_STRTAB   = 3,
    KELF_SHT_RELA     = 4,

    KELF_SHF_WRITE     = 0x1,
    KELF_SHF_ALLOC     = 0x2,
    KELF_SHF_EXECINSTR = 0x4,
    KELF_SHF_INFO_LINK = 0x40,

    KELF_STB_LOCAL  = 0,
    KELF_STB_GLOBAL = 1,

    KELF_STT_NOTYPE  = 0,
    KELF_STT_FUNC    = 2,
    KELF_STT_SECTION = 3,

    KELF_R_X86_64_64 = 1,
    KELF_R_X86_64_PC32 = 2,
    KELF_R_X86_64_PLT32 = 4,
    KELF_R_X86_64_GOTPCREL = 9,
    KELF_R_X86_64_32 = 10,
    KELF_R_AARCH64_ABS64           = 257,
    KELF_R_AARCH64_ABS32           = 258,
    KELF_R_AARCH64_ADR_PREL_PG_HI21 = 275,
    KELF_R_AARCH64_ADD_ABS_LO12_NC = 277,
    KELF_R_AARCH64_JUMP26          = 282,
    KELF_R_AARCH64_CALL26          = 283,
    KELF_R_AARCH64_ADR_GOT_PAGE    = 311,
    KELF_R_AARCH64_LD64_GOT_LO12_NC = 312,
};

typedef struct KElf64Ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} KElf64Ehdr;

typedef struct KElf64Shdr {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} KElf64Shdr;

typedef struct KElf64Sym {
    uint32_t st_name;
    uint8_t  st_info;
    uint8_t  st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} KElf64Sym;

typedef struct KElf64Rela {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} KElf64Rela;

typedef struct ElfStrTab {
    char *data;
    uint32_t len, cap;
} ElfStrTab;

static uint32_t elf_str_add(ElfStrTab *t, const char *s)
{
    size_t n = strlen(s) + 1;
    if (t->len + n > t->cap) {
        uint32_t nc = t->cap ? t->cap * 2 : 512;
        while (nc < t->len + n) nc *= 2;
        t->data = realloc(t->data, nc);
        t->cap = nc;
    }
    uint32_t off = t->len;
    memcpy(t->data + off, s, n);
    t->len += (uint32_t)n;
    return off;
}

typedef struct ElfSymTab {
    KElf64Sym *syms;
    const char **names;
    uint32_t count, cap;
    ElfStrTab str;
} ElfSymTab;

static uint32_t elf_sym_find(const ElfSymTab *st, const char *name)
{
    for (uint32_t i = 0; i < st->count; i++) {
        if (st->names[i] && strcmp(st->names[i], name) == 0)
            return i;
    }
    return UINT32_MAX;
}

static uint32_t elf_sym_add(ElfSymTab *st, const char *name, uint8_t bind, uint8_t type,
                            uint16_t shndx, uint64_t value, uint64_t size)
{
    if (st->count == st->cap) {
        uint32_t nc = st->cap ? st->cap * 2 : 64;
        st->syms = realloc(st->syms, nc * sizeof *st->syms);
        st->names = realloc(st->names, nc * sizeof *st->names);
        st->cap = nc;
    }
    uint32_t idx = st->count++;
    uint32_t name_off = (name && *name) ? elf_str_add(&st->str, name) : 0;
    st->names[idx] = (name && *name) ? name : NULL;
    st->syms[idx] = (KElf64Sym){
        .st_name = name_off,
        .st_info = (uint8_t)((bind << 4) | (type & 0xFu)),
        .st_other = 0,
        .st_shndx = shndx,
        .st_value = value,
        .st_size = size,
    };
    return idx;
}

static uint32_t elf_reloc_type(uint8_t kind)
{
    switch (kind) {
    case NREL_X86_64:              return KELF_R_X86_64_64;
    case NREL_X86_PC32:            return KELF_R_X86_64_PC32;
    case NREL_X86_GOTPCREL:        return KELF_R_X86_64_GOTPCREL;
    case NREL_X86_PLT32:           return KELF_R_X86_64_PLT32;
    case NREL_ARM64_BRANCH26:      return KELF_R_AARCH64_CALL26;
    case NREL_ARM64_JUMP26:        return KELF_R_AARCH64_JUMP26;
    case NREL_ARM64_PAGE21:        return KELF_R_AARCH64_ADR_PREL_PG_HI21;
    case NREL_ARM64_PAGEOFF12:     return KELF_R_AARCH64_ADD_ABS_LO12_NC;
    case NREL_ARM64_GOT_PAGE21:    return KELF_R_AARCH64_ADR_GOT_PAGE;
    case NREL_ARM64_GOT_PAGEOFF12: return KELF_R_AARCH64_LD64_GOT_LO12_NC;
    case NREL_ARM64_UNSIGNED:      return KELF_R_AARCH64_ABS64;
    default:                       return KELF_R_AARCH64_CALL26;
    }
}

static uint64_t align_up(uint64_t v, uint64_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

bool elf_write_obj(const TargetSpec *tgt, const NativeObj *obj, const char *path)
{
    if (!tgt || (tgt->arch != TARGET_ARCH_AARCH64 && tgt->arch != TARGET_ARCH_X86_64))
        return false;

    bool has_rodata = obj->rodata.len > 0;
    bool has_data = obj->data.len > 0;
    bool has_dbg = obj->debug_lines.len > 0 && obj->debug_files.len > 0;
    bool has_trels = obj->relocs.len > 0;
    bool has_drels = obj->data_relocs.len > 0;

    NativeByteBuf dbg_line = { 0 };
    NativeByteBuf dbg_abbrev = { 0 };
    NativeByteBuf dbg_info = { 0 };
    NativeDwarfReloc *info_drels = NULL;
    uint32_t ninfo_drels = 0;
    uint32_t dbg_addr_off = 0;
    if (has_dbg) {
        dbg_addr_off = dwarf_build_debug_line(tgt, obj, &dbg_line);
        dwarf_build_debug_abbrev(&dbg_abbrev);
        dwarf_build_debug_info(tgt, obj, &dbg_info, &info_drels, &ninfo_drels);
    }

    /* Assign section indices. */
    uint16_t sh_idx = 1;
    uint16_t text_shndx = sh_idx++;
    uint16_t rodata_shndx = has_rodata ? sh_idx++ : 0;
    uint16_t data_shndx = has_data ? sh_idx++ : 0;
    uint16_t dbg_shndx = has_dbg ? sh_idx++ : 0;
    uint16_t abbrev_shndx = has_dbg ? sh_idx++ : 0;
    uint16_t info_shndx = has_dbg ? sh_idx++ : 0;
    uint16_t gnustack_shndx = sh_idx++;
    uint16_t symtab_shndx = sh_idx++;
    uint16_t strtab_shndx = sh_idx++;
    uint16_t shstrtab_shndx = sh_idx++;
    uint16_t rtext_shndx = has_trels ? sh_idx++ : 0;
    uint16_t rdata_shndx = has_drels ? sh_idx++ : 0;
    uint16_t rdbg_shndx = has_dbg ? sh_idx++ : 0;
    uint16_t rinfo_shndx = has_dbg ? sh_idx++ : 0;
    uint16_t nshdrs = sh_idx;

    ElfStrTab shstr = { 0 };
    elf_str_add(&shstr, "");

    ElfSymTab st = { 0 };
    elf_str_add(&st.str, "");
    /* 0: STN_UNDEF */
    elf_sym_add(&st, NULL, KELF_STB_LOCAL, KELF_STT_NOTYPE, 0, 0, 0);

    /* 1. Local symbols (section symbols + non-exported functions). */
    uint32_t text_sym = elf_sym_add(&st, NULL, KELF_STB_LOCAL, KELF_STT_SECTION, text_shndx, 0, 0);
    uint32_t rodata_sym = UINT32_MAX;
    if (has_rodata)
        rodata_sym = elf_sym_add(&st, NULL, KELF_STB_LOCAL, KELF_STT_SECTION, rodata_shndx, 0, 0);
    uint32_t data_sym = UINT32_MAX;
    if (has_data)
        data_sym = elf_sym_add(&st, NULL, KELF_STB_LOCAL, KELF_STT_SECTION, data_shndx, 0, 0);
    uint32_t dbg_line_sym = UINT32_MAX;
    uint32_t dbg_abbrev_sym = UINT32_MAX;
    if (has_dbg) {
        dbg_line_sym = elf_sym_add(&st, NULL, KELF_STB_LOCAL, KELF_STT_SECTION, dbg_shndx, 0, 0);
        dbg_abbrev_sym = elf_sym_add(&st, NULL, KELF_STB_LOCAL, KELF_STT_SECTION, abbrev_shndx, 0, 0);
    }

    for (uint32_t i = 0; i < obj->syms.len; i++) {
        if (!obj->syms.items[i].exported) {
            elf_sym_add(&st, obj->syms.items[i].name, KELF_STB_LOCAL, KELF_STT_FUNC,
                        text_shndx, obj->syms.items[i].offset, obj->syms.items[i].size);
        }
    }
    uint32_t first_global = st.count;

    /* 2. Defined global symbols. */
    for (uint32_t i = 0; i < obj->syms.len; i++) {
        if (obj->syms.items[i].exported) {
            elf_sym_add(&st, obj->syms.items[i].name, KELF_STB_GLOBAL, KELF_STT_FUNC,
                        text_shndx, obj->syms.items[i].offset, obj->syms.items[i].size);
        }
    }

    /* 3. Undefined external symbols referenced by relocations. */
    for (uint32_t i = 0; i < obj->relocs.len; i++) {
        const NativeReloc *r = &obj->relocs.items[i];
        if (!r->is_rodata && !r->is_data && r->symbol && elf_sym_find(&st, r->symbol) == UINT32_MAX)
            elf_sym_add(&st, r->symbol, KELF_STB_GLOBAL, KELF_STT_NOTYPE, 0, 0, 0);
    }
    for (uint32_t i = 0; i < obj->data_relocs.len; i++) {
        const NativeReloc *r = &obj->data_relocs.items[i];
        if (!r->is_rodata && !r->is_data && r->symbol && elf_sym_find(&st, r->symbol) == UINT32_MAX)
            elf_sym_add(&st, r->symbol, KELF_STB_GLOBAL, KELF_STT_NOTYPE, 0, 0, 0);
    }

    /* Build .rela.text */
    KElf64Rela *trels = NULL;
    if (has_trels) {
        trels = calloc(obj->relocs.len, sizeof *trels);
        for (uint32_t i = 0; i < obj->relocs.len; i++) {
            const NativeReloc *r = &obj->relocs.items[i];
            uint32_t sym = r->is_rodata ? rodata_sym : r->is_data ? data_sym : elf_sym_find(&st, r->symbol);
            uint32_t rtype = elf_reloc_type(r->kind);
            trels[i].r_offset = r->offset;
            trels[i].r_info = ((uint64_t)sym << 32) | (uint64_t)rtype;
            trels[i].r_addend = r->addend;
        }
    }

    /* Build .rela.data (carrying explicit addends). */
    KElf64Rela *drels = NULL;
    if (has_drels) {
        drels = calloc(obj->data_relocs.len, sizeof *drels);
        for (uint32_t i = 0; i < obj->data_relocs.len; i++) {
            const NativeReloc *r = &obj->data_relocs.items[i];
            uint32_t sym = r->is_rodata ? rodata_sym : r->is_data ? data_sym : elf_sym_find(&st, r->symbol);
            uint32_t rtype = elf_reloc_type(r->kind);
            drels[i].r_offset = r->offset;
            drels[i].r_info = ((uint64_t)sym << 32) | (uint64_t)rtype;
            drels[i].r_addend = r->addend;
        }
    }

    /* Build .rela.debug_line and .rela.debug_info */
    KElf64Rela dbg_rel = { 0 };
    KElf64Rela *irels = NULL;
    uint32_t nirels = 0;
    if (has_dbg) {
        uint32_t abs64 = tgt->arch == TARGET_ARCH_AARCH64 ? KELF_R_AARCH64_ABS64 : KELF_R_X86_64_64;
        uint32_t abs32 = tgt->arch == TARGET_ARCH_AARCH64 ? KELF_R_AARCH64_ABS32 : KELF_R_X86_64_32;
        dbg_rel.r_offset = dbg_addr_off;
        dbg_rel.r_info = ((uint64_t)text_sym << 32) | abs64;
        dbg_rel.r_addend = 0;

        /* 2 section-offset relocations (debug_abbrev_offset at 6, DW_AT_stmt_list at CU low_pc+12)
         * plus the address relocations from dwarf_build_debug_info. */
        irels = calloc(ninfo_drels + 2u, sizeof *irels);
        irels[nirels++] = (KElf64Rela){
            .r_offset = 6,
            .r_info = ((uint64_t)dbg_abbrev_sym << 32) | abs32,
            .r_addend = 0,
        };
        if (ninfo_drels > 0) {
            irels[nirels++] = (KElf64Rela){
                .r_offset = info_drels[0].offset + 12u,
                .r_info = ((uint64_t)dbg_line_sym << 32) | abs32,
                .r_addend = 0,
            };
        }
        for (uint32_t i = 0; i < ninfo_drels; i++) {
            uint32_t sym = info_drels[i].symbol ? elf_sym_find(&st, info_drels[i].symbol) : text_sym;
            if (sym == UINT32_MAX) sym = text_sym;
            irels[nirels++] = (KElf64Rela){
                .r_offset = info_drels[i].offset,
                .r_info = ((uint64_t)sym << 32) | abs64,
                .r_addend = 0,
            };
        }
    }

    /* Prepare section header names in .shstrtab before computing layout. */
    uint32_t n_text = elf_str_add(&shstr, ".text");
    uint32_t n_rodata = has_rodata ? elf_str_add(&shstr, ".rodata") : 0;
    uint32_t n_data = has_data ? elf_str_add(&shstr, ".data") : 0;
    uint32_t n_dbg = has_dbg ? elf_str_add(&shstr, ".debug_line") : 0;
    uint32_t n_abbrev = has_dbg ? elf_str_add(&shstr, ".debug_abbrev") : 0;
    uint32_t n_info = has_dbg ? elf_str_add(&shstr, ".debug_info") : 0;
    uint32_t n_gnustack = elf_str_add(&shstr, ".note.GNU-stack");
    uint32_t n_symtab = elf_str_add(&shstr, ".symtab");
    uint32_t n_strtab = elf_str_add(&shstr, ".strtab");
    uint32_t n_shstrtab = elf_str_add(&shstr, ".shstrtab");
    uint32_t n_rtext = has_trels ? elf_str_add(&shstr, ".rela.text") : 0;
    uint32_t n_rdata = has_drels ? elf_str_add(&shstr, ".rela.data") : 0;
    uint32_t n_rdbg = has_dbg ? elf_str_add(&shstr, ".rela.debug_line") : 0;
    uint32_t n_rinfo = has_dbg ? elf_str_add(&shstr, ".rela.debug_info") : 0;

    /* Compute file offsets for every section. */
    KElf64Shdr *shdrs = calloc(nshdrs, sizeof *shdrs);
    uint64_t off = sizeof(KElf64Ehdr);

    off = align_up(off, 16);
    uint64_t text_off = off;
    off += obj->text.len;

    uint64_t rodata_off = 0;
    if (has_rodata) {
        off = align_up(off, 16);
        rodata_off = off;
        off += obj->rodata.len;
    }

    uint64_t data_off = 0;
    if (has_data) {
        off = align_up(off, 8);
        data_off = off;
        off += obj->data.len;
    }

    uint64_t dbg_off = 0, abbrev_off = 0, info_off = 0;
    if (has_dbg) {
        dbg_off = off;
        off += dbg_line.len;
        abbrev_off = off;
        off += dbg_abbrev.len;
        info_off = off;
        off += dbg_info.len;
    }

    uint64_t gnustack_off = off;

    off = align_up(off, 8);
    uint64_t symtab_off = off;
    uint64_t symtab_size = (uint64_t)st.count * sizeof(KElf64Sym);
    off += symtab_size;

    uint64_t strtab_off = off;
    off += st.str.len;

    uint64_t shstrtab_off = off;
    off += shstr.len;

    uint64_t rtext_off = 0, rtext_size = 0;
    if (has_trels) {
        off = align_up(off, 8);
        rtext_off = off;
        rtext_size = (uint64_t)obj->relocs.len * sizeof(KElf64Rela);
        off += rtext_size;
    }

    uint64_t rdata_off = 0, rdata_size = 0;
    if (has_drels) {
        off = align_up(off, 8);
        rdata_off = off;
        rdata_size = (uint64_t)obj->data_relocs.len * sizeof(KElf64Rela);
        off += rdata_size;
    }

    uint64_t rdbg_off = 0, rinfo_off = 0, rinfo_size = 0;
    if (has_dbg) {
        off = align_up(off, 8);
        rdbg_off = off;
        off += sizeof(KElf64Rela);
        off = align_up(off, 8);
        rinfo_off = off;
        rinfo_size = (uint64_t)nirels * sizeof(KElf64Rela);
        off += rinfo_size;
    }

    off = align_up(off, 8);
    uint64_t shoff = off;

    /* Populate section headers. */
    shdrs[text_shndx] = (KElf64Shdr){
        .sh_name = n_text, .sh_type = KELF_SHT_PROGBITS,
        .sh_flags = KELF_SHF_ALLOC | KELF_SHF_EXECINSTR,
        .sh_offset = text_off, .sh_size = obj->text.len, .sh_addralign = 16,
    };
    if (has_rodata) {
        shdrs[rodata_shndx] = (KElf64Shdr){
            .sh_name = n_rodata, .sh_type = KELF_SHT_PROGBITS,
            .sh_flags = KELF_SHF_ALLOC,
            .sh_offset = rodata_off, .sh_size = obj->rodata.len, .sh_addralign = 16,
        };
    }
    if (has_data) {
        shdrs[data_shndx] = (KElf64Shdr){
            .sh_name = n_data, .sh_type = KELF_SHT_PROGBITS,
            .sh_flags = KELF_SHF_ALLOC | KELF_SHF_WRITE,
            .sh_offset = data_off, .sh_size = obj->data.len, .sh_addralign = 8,
        };
    }
    if (has_dbg) {
        shdrs[dbg_shndx] = (KElf64Shdr){
            .sh_name = n_dbg, .sh_type = KELF_SHT_PROGBITS,
            .sh_flags = 0,
            .sh_offset = dbg_off, .sh_size = dbg_line.len, .sh_addralign = 1,
        };
        shdrs[abbrev_shndx] = (KElf64Shdr){
            .sh_name = n_abbrev, .sh_type = KELF_SHT_PROGBITS,
            .sh_flags = 0,
            .sh_offset = abbrev_off, .sh_size = dbg_abbrev.len, .sh_addralign = 1,
        };
        shdrs[info_shndx] = (KElf64Shdr){
            .sh_name = n_info, .sh_type = KELF_SHT_PROGBITS,
            .sh_flags = 0,
            .sh_offset = info_off, .sh_size = dbg_info.len, .sh_addralign = 1,
        };
    }
    shdrs[gnustack_shndx] = (KElf64Shdr){
        .sh_name = n_gnustack, .sh_type = KELF_SHT_PROGBITS,
        .sh_flags = 0, .sh_offset = gnustack_off, .sh_size = 0, .sh_addralign = 1,
    };
    shdrs[symtab_shndx] = (KElf64Shdr){
        .sh_name = n_symtab, .sh_type = KELF_SHT_SYMTAB,
        .sh_offset = symtab_off, .sh_size = symtab_size,
        .sh_link = strtab_shndx, .sh_info = first_global,
        .sh_addralign = 8, .sh_entsize = sizeof(KElf64Sym),
    };
    shdrs[strtab_shndx] = (KElf64Shdr){
        .sh_name = n_strtab, .sh_type = KELF_SHT_STRTAB,
        .sh_offset = strtab_off, .sh_size = st.str.len, .sh_addralign = 1,
    };
    shdrs[shstrtab_shndx] = (KElf64Shdr){
        .sh_name = n_shstrtab, .sh_type = KELF_SHT_STRTAB,
        .sh_offset = shstrtab_off, .sh_size = shstr.len, .sh_addralign = 1,
    };
    if (has_trels) {
        shdrs[rtext_shndx] = (KElf64Shdr){
            .sh_name = n_rtext, .sh_type = KELF_SHT_RELA,
            .sh_flags = KELF_SHF_INFO_LINK,
            .sh_offset = rtext_off, .sh_size = rtext_size,
            .sh_link = symtab_shndx, .sh_info = text_shndx,
            .sh_addralign = 8, .sh_entsize = sizeof(KElf64Rela),
        };
    }
    if (has_drels) {
        shdrs[rdata_shndx] = (KElf64Shdr){
            .sh_name = n_rdata, .sh_type = KELF_SHT_RELA,
            .sh_flags = KELF_SHF_INFO_LINK,
            .sh_offset = rdata_off, .sh_size = rdata_size,
            .sh_link = symtab_shndx, .sh_info = data_shndx,
            .sh_addralign = 8, .sh_entsize = sizeof(KElf64Rela),
        };
    }
    if (has_dbg) {
        shdrs[rdbg_shndx] = (KElf64Shdr){
            .sh_name = n_rdbg, .sh_type = KELF_SHT_RELA,
            .sh_flags = KELF_SHF_INFO_LINK,
            .sh_offset = rdbg_off, .sh_size = sizeof(KElf64Rela),
            .sh_link = symtab_shndx, .sh_info = dbg_shndx,
            .sh_addralign = 8, .sh_entsize = sizeof(KElf64Rela),
        };
        shdrs[rinfo_shndx] = (KElf64Shdr){
            .sh_name = n_rinfo, .sh_type = KELF_SHT_RELA,
            .sh_flags = KELF_SHF_INFO_LINK,
            .sh_offset = rinfo_off, .sh_size = rinfo_size,
            .sh_link = symtab_shndx, .sh_info = info_shndx,
            .sh_addralign = 8, .sh_entsize = sizeof(KElf64Rela),
        };
    }

    KElf64Ehdr ehdr = { 0 };
    ehdr.e_ident[0] = 0x7Fu;
    ehdr.e_ident[1] = 'E';
    ehdr.e_ident[2] = 'L';
    ehdr.e_ident[3] = 'F';
    ehdr.e_ident[4] = KELF_CLASS64;
    ehdr.e_ident[5] = KELF_DATA2LSB;
    ehdr.e_ident[6] = KELF_CURRENT;
    ehdr.e_type = KELF_ET_REL;
    ehdr.e_machine = (tgt->arch == TARGET_ARCH_AARCH64) ? KELF_EM_AARCH64 : KELF_EM_X86_64;
    ehdr.e_version = KELF_CURRENT;
    ehdr.e_shoff = shoff;
    ehdr.e_ehsize = (uint16_t)sizeof(KElf64Ehdr);
    ehdr.e_shentsize = (uint16_t)sizeof(KElf64Shdr);
    ehdr.e_shnum = nshdrs;
    ehdr.e_shstrndx = shstrtab_shndx;

    FILE *f = platform_open_write(path);
    if (!f) {
        free(dbg_line.data); free(dbg_abbrev.data); free(dbg_info.data);
        free(info_drels); free(irels); free(trels); free(drels); free(shdrs);
        free(st.syms); free(st.names); free(st.str.data); free(shstr.data);
        return false;
    }

    uint8_t zeros[16] = { 0 };
    bool ok = true;
    ok &= fwrite(&ehdr, sizeof ehdr, 1, f) == 1;

    long pos = ftell(f);
    if ((uint64_t)pos < text_off)
        ok &= fwrite(zeros, 1, (size_t)(text_off - (uint64_t)pos), f) == (size_t)(text_off - (uint64_t)pos);
    if (obj->text.len > 0)
        ok &= fwrite(obj->text.items, 1, obj->text.len, f) == obj->text.len;

    if (has_rodata) {
        pos = ftell(f);
        if ((uint64_t)pos < rodata_off)
            ok &= fwrite(zeros, 1, (size_t)(rodata_off - (uint64_t)pos), f) == (size_t)(rodata_off - (uint64_t)pos);
        ok &= fwrite(obj->rodata.items, 1, obj->rodata.len, f) == obj->rodata.len;
    }

    if (has_data) {
        pos = ftell(f);
        if ((uint64_t)pos < data_off)
            ok &= fwrite(zeros, 1, (size_t)(data_off - (uint64_t)pos), f) == (size_t)(data_off - (uint64_t)pos);
        /* Zero relocated 8-byte slots in a copy so ELF RELA is completely clean. */
        uint8_t *dcopy = malloc(obj->data.len);
        memcpy(dcopy, obj->data.items, obj->data.len);
        for (uint32_t i = 0; i < obj->data_relocs.len; i++) {
            uint32_t ro = obj->data_relocs.items[i].offset;
            if (ro + 8u <= obj->data.len)
                memset(dcopy + ro, 0, 8);
        }
        ok &= fwrite(dcopy, 1, obj->data.len, f) == obj->data.len;
        free(dcopy);
    }

    if (has_dbg) {
        ok &= fwrite(dbg_line.data, 1, dbg_line.len, f) == dbg_line.len;
        ok &= fwrite(dbg_abbrev.data, 1, dbg_abbrev.len, f) == dbg_abbrev.len;
        ok &= fwrite(dbg_info.data, 1, dbg_info.len, f) == dbg_info.len;
    }

    pos = ftell(f);
    if ((uint64_t)pos < symtab_off)
        ok &= fwrite(zeros, 1, (size_t)(symtab_off - (uint64_t)pos), f) == (size_t)(symtab_off - (uint64_t)pos);
    ok &= fwrite(st.syms, sizeof *st.syms, st.count, f) == st.count;
    ok &= fwrite(st.str.data, 1, st.str.len, f) == st.str.len;
    ok &= fwrite(shstr.data, 1, shstr.len, f) == shstr.len;

    if (has_trels) {
        pos = ftell(f);
        if ((uint64_t)pos < rtext_off)
            ok &= fwrite(zeros, 1, (size_t)(rtext_off - (uint64_t)pos), f) == (size_t)(rtext_off - (uint64_t)pos);
        ok &= fwrite(trels, sizeof *trels, obj->relocs.len, f) == obj->relocs.len;
    }
    if (has_drels) {
        pos = ftell(f);
        if ((uint64_t)pos < rdata_off)
            ok &= fwrite(zeros, 1, (size_t)(rdata_off - (uint64_t)pos), f) == (size_t)(rdata_off - (uint64_t)pos);
        ok &= fwrite(drels, sizeof *drels, obj->data_relocs.len, f) == obj->data_relocs.len;
    }
    if (has_dbg) {
        pos = ftell(f);
        if ((uint64_t)pos < rdbg_off)
            ok &= fwrite(zeros, 1, (size_t)(rdbg_off - (uint64_t)pos), f) == (size_t)(rdbg_off - (uint64_t)pos);
        ok &= fwrite(&dbg_rel, sizeof dbg_rel, 1, f) == 1;
        pos = ftell(f);
        if ((uint64_t)pos < rinfo_off)
            ok &= fwrite(zeros, 1, (size_t)(rinfo_off - (uint64_t)pos), f) == (size_t)(rinfo_off - (uint64_t)pos);
        if (nirels > 0)
            ok &= fwrite(irels, sizeof *irels, nirels, f) == nirels;
    }

    pos = ftell(f);
    if ((uint64_t)pos < shoff)
        ok &= fwrite(zeros, 1, (size_t)(shoff - (uint64_t)pos), f) == (size_t)(shoff - (uint64_t)pos);
    ok &= fwrite(shdrs, sizeof *shdrs, nshdrs, f) == nshdrs;

    ok &= fclose(f) == 0;
    free(dbg_line.data);
    free(dbg_abbrev.data);
    free(dbg_info.data);
    free(info_drels);
    free(irels);
    free(trels);
    free(drels);
    free(shdrs);
    free(st.syms);
    free(st.names);
    free(st.str.data);
    free(shstr.data);
    return ok;
}
