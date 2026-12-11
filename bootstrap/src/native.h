/* Native code generation & object emission entry points. */
#ifndef BHOPC_NATIVE_H
#define BHOPC_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lir.h"
#include "target.h"

typedef enum NativeRelocKind {
    NREL_ARM64_BRANCH26 = 0,   /* BL target (CALL26) */
    NREL_ARM64_JUMP26,         /* B target (tail call / JUMP26) */
    NREL_ARM64_PAGE21,         /* ADRP target@PAGE */
    NREL_ARM64_PAGEOFF12,      /* ADD target@PAGEOFF */
    NREL_ARM64_GOT_PAGE21,     /* ADRP target@GOTPAGE (ELF PIE external symbol) */
    NREL_ARM64_GOT_PAGEOFF12,  /* LDR target@GOTPAGEOFF (ELF PIE external symbol) */
    NREL_ARM64_UNSIGNED,       /* 8-byte absolute pointer in .data / __DATA,__data */
    NREL_X86_GOTPCREL,
    NREL_X86_PLT32,
    NREL_X86_PC32,
    NREL_X86_64,
    NREL_COFF_SECTION,
    NREL_COFF_SECREL,
    NREL_COFF_ADDR32NB,
} NativeRelocKind;

typedef struct NativeReloc {
    uint32_t offset;          /* byte offset in section */
    uint8_t kind;             /* NativeRelocKind */
    const char *symbol;       /* target symbol name (without leading '_') */
    int64_t addend;           /* explicit addend (used by ELF RELA; Mach-O uses in-place) */
    bool is_rodata;           /* if true, targets bhop_rodata */
    bool is_data;             /* if true, targets bhop_data */
} NativeReloc;

typedef struct NativeSym {
    const char *name;         /* without leading '_' */
    uint32_t offset;          /* byte offset in .text / __text */
    uint32_t size;            /* byte length in .text (for ELF st_size) */
    bool exported;
    bool keep;
} NativeSym;

typedef struct NativeLineEntry {
    uint32_t pc_off;          /* byte offset in .text */
    uint32_t file_id;         /* 1-based index into debug_files */
    uint32_t line;            /* 1-based source line */
    uint32_t col;             /* 1-based source column, or 0 */
} NativeLineEntry;

typedef struct NativeFuncSpan {
    uint32_t start_off;       /* byte offset in .text */
    uint32_t size;            /* byte length in .text */
} NativeFuncSpan;

typedef struct NativeWinSave {
    uint8_t reg;
    bool fp, pair;
} NativeWinSave;

typedef struct NativeWinFrame {
    uint32_t start, size, count;
    NativeWinSave saves[18]; /* x19..x28 and d8..d15, in prologue order */
    Vec(uint32_t) epilogues;
} NativeWinFrame;

typedef struct NativeDebugVar {
    uint32_t sym_idx;         /* index into NativeObj.syms */
    const char *name;
    int32_t loc_val;          /* fp_offset (kind 0), GPR num (kind 1), or FPR num (kind 2) */
    uint8_t loc_kind;         /* 0 = fp_offset, 1 = gpr, 2 = fpr */
    uint32_t dbg_type;        /* LirDebugType or >= LDT_COUNT */
    bool is_param;
    bool by_ptr;
} NativeDebugVar;

typedef struct NativeObj {
    Vec(uint8_t) text;
    Vec(uint8_t) rodata;
    Vec(uint8_t) data;
    Vec(NativeSym) syms;
    Vec(NativeReloc) relocs;
    Vec(NativeReloc) data_relocs;
    Vec(const char *) debug_files;
    Vec(NativeLineEntry) debug_lines;
    Vec(NativeDebugVar) debug_vars;
    Vec(LirDebugCompType) debug_types;
    Vec(LirDebugField) debug_fields;
    Vec(NativeFuncSpan) func_spans;
    Vec(NativeWinFrame) win_frames;
} NativeObj;

typedef struct ArchBackend {
    TargetArch arch;
    TargetAbi abi;
    TargetObjFmt fmt;
    const char *name;
    bool (*emit_program)(Compiler *c, const TargetSpec *tgt, const LirProgram *lp, NativeObj *obj);
} ArchBackend;

typedef struct ObjWriter {
    TargetObjFmt fmt;
    const char *name;
    bool (*write_obj)(const TargetSpec *tgt, const NativeObj *obj, const char *path);
} ObjWriter;

/* Architecture emitter implementations. */
bool arm64_emit_program(Compiler *c, const TargetSpec *tgt, const LirProgram *lp, NativeObj *obj);

void x86_64_vectorize_scans(Arena *arena, LirProgram *program);
bool x86_64_emit_program(Compiler *c, const TargetSpec *tgt, const LirProgram *lp, NativeObj *obj);

/* Host-independent object file writers. */
bool coff_write_obj(const TargetSpec *tgt, const NativeObj *obj, const char *path);
bool macho_write_obj(const TargetSpec *tgt, const NativeObj *obj, const char *path);
bool elf_write_obj(const TargetSpec *tgt, const NativeObj *obj, const char *path);

/* Registry lookups. */
const ArchBackend *native_arch_backend(const TargetSpec *tgt);
const ObjWriter *native_obj_writer(TargetObjFmt fmt);

#endif
