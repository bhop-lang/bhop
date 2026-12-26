/* .bhop columns in the line table (bootstrap/DESIGN.md 6.1, "Columns").
 *
 * cgen writes the C of a translation unit with `.bhop` lines (`#line N
 * "file"`) and marks in it: the C lines that put_pinned joins into one,
 * so that they share the `#line`, are joined with DM_JOIN, and the
 * column of the span the C after it was made from is a DM_MARK, the
 * column in decimal (with --emit-c, then the end's line and column), and
 * DM_MARK_END. A `#col N` line, which the C text of a body holds until
 * put_pinned makes it a mark, counts as a mark before the next line.
 * Neither byte is otherwise in the generated C, whose strings escape
 * control characters. dm_convert writes C from that text:
 *
 * - DM_IDS: each `#line` names an ID in place of the line, BASE plus the
 *   number of the C line it names, so that every C line after the first
 *   `#line` has an ID of its own, and each joined line is a C line again.
 *   The map records each ID's `.bhop` line and, by C column, the `.bhop`
 *   column of each mark. dm_rewrite_asm then writes the compiler's
 *   assembly with the IDs and C columns replaced by `.bhop` lines and
 *   columns. BASE is above any line of a real file, and makes the C
 *   compiler use 4-byte forms for the line attributes it writes, which a
 *   `.bhop` line then fits.
 * - DM_NAMES: `.bhop` lines and no columns, for when the assembly holds
 *   what dm_rewrite_asm does not know; m gets the symbols only.
 * - DM_PLAIN: the C as compiled without the assembly, `.bhop` lines and no
 *   columns, when the C compiler is neither gcc nor clang or compiling
 *   through the assembly failed.
 * - DM_COMMENTS: DM_PLAIN with each mark written as a comment giving its
 *   span, for --emit-c.
 * - DM_STRIP: no symbol renaming or column marks; strips symbol marks so
 *   the C compiler compiles plain C identifiers directly (--no-debug).
 *
 * Symbols. A declaration of a function of the program is followed by a
 * symbol mark, DM_MARK `=` its C identifier, a space, its symbol in
 * double quotes (which hold neither a quote nor a backslash) and
 * DM_MARK_END. DM_IDS and DM_NAMES write nothing for it and record the
 * pair in m, and dm_rewrite_asm renames the identifier to the symbol
 * wherever the assembly names it, a clone of the function (`.isra.0`,
 * `.cold`) too: `kf_<h>_mark.isra.0` is `pkg/json.Decoder.mark.isra.0`.
 * DM_PLAIN and DM_COMMENTS write it as an asm label, `BHOP_SYM("sym")`, or
 * BHOP_SYMQ for a symbol that the assembler takes only quoted. DM_STRIP
 * omits it. */
#ifndef BHOP_DBGMAP_H
#define BHOP_DBGMAP_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define DM_JOIN '\x1d'
#define DM_MARK '\x1e'
#define DM_MARK_END '\x1f'
#define DM_BASE (1u << 24)

typedef enum { DM_IDS, DM_NAMES, DM_PLAIN, DM_COMMENTS, DM_STRIP } DmMode;

typedef struct DmSeg {
    uint32_t ccol;              /* the C column where it starts, from 1 */
    uint32_t kcol;              /* its .bhop column, 0 for unknown */
} DmSeg;

/* For the C lines from `first` (the number of the line after the first
 * `#line`) on: each one's .bhop line (0 for none) and its segments,
 * seg[segat[i]] .. seg[segat[i + 1]), by C column. */
/* The symbols: C identifier to symbol, an open-addressed table of
 * offsets into pool, which holds each pair as `cname\0sym\0`; 0 is an
 * empty slot (pool[0] is unused). */
typedef struct DmSyms {
    char *pool;
    size_t npool, poolcap;
    uint32_t *slot;
    uint32_t nslot, n;
} DmSyms;

typedef struct DbgMap {
    DmSyms syms;
    uint32_t first, n, cap;
    uint32_t *kline, *segat;
    DmSeg *seg;
    uint32_t nseg, segcap;
} DbgMap;

/* Writes `in` to `out` as `mode` says; m is filled for DM_IDS and
 * DM_NAMES. False when
 * the text cannot be written so (the IDs would pass the C compiler's
 * largest line), or on an error of writing. */
bool dm_convert(FILE *in, FILE *out, DmMode mode, DbgMap *m);
void dm_free(DbgMap *m);

/* Collect another translation unit's symbol marks, optionally copying
 * just the marks to a cache file. */
bool dm_collect_symbols(DbgMap *m, FILE *in, FILE *copy);
/* Convert nm's sorted symbol names to objcopy response-file options. */
bool dm_write_symbol_renames(const DbgMap *m, FILE *in, FILE *out);
/* Restore GCC's early DWARF strings, leaving all LTO identifiers intact. */
bool dm_rewrite_lto_debug(const DbgMap *m, FILE *in, FILE *out);

/* Writes the assembly `in` (from `gcc -S -dA` when gcc is set, or from
 * `clang -S`) to `out` with the C identifiers of m's symbols renamed and,
 * when lines is set, the IDs of m replaced by .bhop lines and columns.
 * False when the assembly holds an ID that m does not know, or anything
 * about lines that it does not understand: its output is then not to be
 * used. macho selects Mach-O symbol prefixes and Apple assembly comments.
 * An unsupported Mach-O string/offset layout also fails, even without lines,
 * rather than writing stale offsets after renaming debug strings. */
bool dm_rewrite_asm(const DbgMap *m, FILE *in, FILE *out, bool gcc, bool lines, bool macho);

#endif
