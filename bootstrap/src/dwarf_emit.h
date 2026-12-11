/* Shared DWARF v4 .debug_line builder for ELF and Mach-O object writers. */
#ifndef BHOPC_DWARF_EMIT_H
#define BHOPC_DWARF_EMIT_H

#include <stdint.h>
#include "native.h"

typedef struct NativeByteBuf {
    uint8_t *data;
    uint32_t len, cap;
} NativeByteBuf;

typedef struct NativeDwarfReloc {
    uint32_t offset;
    const char *symbol; /* NULL => text base ("bhop_text") */
} NativeDwarfReloc;

/* Builds a DWARF v4 .debug_line program for `obj` into `out`.
 * Returns the byte offset within `out->data` of the 8-byte DW_LNE_set_address
 * operand that must be relocated against the start of `.text` / `__text`. */
uint32_t dwarf_build_debug_line(const TargetSpec *tgt, const NativeObj *obj, NativeByteBuf *out);

/* Builds minimal DWARF v4 .debug_abbrev and .debug_info sections (compile unit
 * + subprograms) so dsymutil, llvm-symbolizer, and debuggers attach .debug_line.
 * Returns a malloc'd array of relocations in `*out_relocs` (count `*out_nrelocs`). */
void dwarf_build_debug_abbrev(NativeByteBuf *out);
void dwarf_build_debug_info(const TargetSpec *tgt, const NativeObj *obj, NativeByteBuf *out,
                            NativeDwarfReloc **out_relocs, uint32_t *out_nrelocs);

/* Rewrites internal LIR function names (kf_*) in `obj` to their canonical BunnyHopper
 * debug symbol names (`LirFunc.debug_sym`) before object file emission. */
void native_apply_debug_syms(const LirProgram *lp, NativeObj *obj);

#endif
