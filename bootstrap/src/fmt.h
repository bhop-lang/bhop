/* Canonical source formatter (`bhopc fmt`) and `unformatted` warning check
 * (spec Appendix C). */
#ifndef BHOPC_FMT_H
#define BHOPC_FMT_H

#include "base.h"
#include "compiler.h"

/* Formats BunnyHopper source `text[0..len)` into its canonical layout.
 * Returns NULL if the source has lexical or syntax errors (leaving the input
 * untouched per Appendix C.1). On success returns a heap-allocated NUL-terminated
 * string (caller frees) and sets `*out_len`. */
char *fmt_source(const char *path, const unsigned char *text, uint32_t len, size_t *out_len);

/* Checks whether `sf` matches its canonical layout; if not, reports
 * `warning[unformatted]` at the first differing line/offset on `c`. */
void fmt_check_file_warning(Compiler *c, uint32_t file_id);

/* Implements `bhopc fmt [<path>...] [--check] [--diff]`. */
int bhopc_fmt(int argc, char **argv);

#endif
