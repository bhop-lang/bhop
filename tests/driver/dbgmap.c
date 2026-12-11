/* Compiler-unit fixtures, not language conformance tests. Both input
 * formats are exercised on every host, independent of its assembler. */
#include "dbgmap.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned passed;

static void require(bool ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        exit(1);
    }
}

static FILE *text_file(const char *text)
{
    FILE *f = tmpfile();
    require(f != NULL, "tmpfile");
    require(fputs(text, f) >= 0 && fseek(f, 0, SEEK_SET) == 0, "fixture write");
    return f;
}

static void check(const DbgMap *m, const char *name, const char *input,
                  bool macho, bool lines, const char *expected)
{
    FILE *in = text_file(input), *out = tmpfile();
    require(out != NULL, "tmpfile output");
    bool ok = dm_rewrite_asm(m, in, out, false, lines, macho);
    if (expected) {
        require(ok, name);
        require(fseek(out, 0, SEEK_END) == 0, "output seek");
        long size = ftell(out);
        require(size >= 0, "output size");
        char *actual = calloc((size_t)size + 1, 1);
        require(actual != NULL && fseek(out, 0, SEEK_SET) == 0, "output read setup");
        require(fread(actual, 1, (size_t)size, out) == (size_t)size, "output read");
        if (strcmp(actual, expected)) {
            fprintf(stderr, "%s\nexpected:\n%sactual:\n%s", name, expected, actual);
            exit(1);
        }
        free(actual);
    } else {
        require(!ok, name);
    }
    fclose(in);
    fclose(out);
    passed++;
}

#define STRINGS \
    ".section __DWARF,__debug_str,regular,debug\n" \
    "Lstrings:\n" \
    ".asciz \"kfoo\"\n" \
    ".asciz \"kshort\"\n" \
    ".asciz \"A\\\"B\\\\C\\n\\001\"\n" \
    ".asciz \"tail\"\n"
#define NEW_STRINGS \
    ".section __DWARF,__debug_str,regular,debug\n" \
    "Lstrings:\n" \
    ".asciz \"pkg.Foo#bar\"\n" \
    ".asciz \"x\"\n" \
    ".asciz \"A\\\"B\\\\C\\n\\001\"\n" \
    ".asciz \"tail\"\n"
#define TABLE ".section __DWARF,__debug_str_offs,regular,debug\n"
#define HEADER TABLE "Lheader:\n.long 20\n.short 5\n.short 0\nLbase:\n"
#define ENTRIES TABLE ".long 0\n.long 5\n.long 12\n.long 20\n"
#define NEW_ENTRIES TABLE ".long 0\n.long 12\n.long 14\n.long 22\n"

int main(void)
{
    DbgMap m = {0};
    FILE *in = text_file("\x1e=kfoo \"pkg.Foo#bar\"\x1f\n"
                         "\x1e=kshort \"x\"\x1f\n");
    FILE *out = tmpfile();
    require(out != NULL && dm_convert(in, out, DM_NAMES, &m), "symbol fixture");
    fclose(in);
    fclose(out);
    m.n = 1;
    m.kline = calloc(1, sizeof *m.kline);
    m.segat = calloc(2, sizeof *m.segat);
    require(m.kline && m.segat, "line fixture");
    m.kline[0] = 7;

    /* The final line may span several buffer growths and end at EOF. */
    char long_line[8192];
    memset(long_line, ' ', sizeof long_line);
    memcpy(long_line + sizeof long_line - 6, "kfoo", 5);
    char expected_line[sizeof long_line + 32];
    snprintf(expected_line, sizeof expected_line, "%.*s\"pkg.Foo#bar\"\n",
             (int)sizeof long_line - 6, long_line);
    check(&m, "long unterminated assembly line", long_line, false, false, expected_line);

    check(&m, "ELF never treats underscore as ABI prefix",
          "call _kfoo\ncall kfoo\n", false, false,
          "call _kfoo\ncall \"pkg.Foo#bar\"\n");
    check(&m, "x86 immediate operands retain the dollar prefix",
          "movl $kfoo, %edi\nmovl $kfoo.isra.0, %edi\n.quad x$kfoo\n", false, false,
          "movl $\"pkg.Foo#bar\", %edi\nmovl $\"pkg.Foo#bar.isra.0\", %edi\n.quad x$kfoo\n");
    check(&m, "Mach-O immediate operands retain both prefixes",
          "movl $_kfoo, %edi\n", true, false,
          "movl $\"_pkg.Foo#bar\", %edi\n");
    check(&m, "Mach-O retains ABI prefix inside quotes",
          "bl _kfoo\nbl _kfoo.isra.0\nbl x_kfoo\n", true, false,
          "bl \"_pkg.Foo#bar\"\nbl \"_pkg.Foo#bar.isra.0\"\nbl x_kfoo\n");
    check(&m, "Mach-O semicolon attribute comments",
          ".section __DWARF,__debug_info,regular,debug\n"
          ".long 16777216 ; DW_AT_decl_line\n", true, true,
          ".section __DWARF,__debug_info,regular,debug\n"
          ".long 7 ; DW_AT_decl_line\n");
    check(&m, "GNU semicolon is not an attribute comment",
          ".section .debug_info\n.long 16777216 ; DW_AT_decl_line\n",
          false, false,
          ".section .debug_info\n.long 16777216 ; DW_AT_decl_line\n");
    check(&m, "GNU multistatement lines request safe fallback",
          ".section .debug_info\n.long 16777216; .long 2 # DW_AT_decl_line\n",
          false, true, NULL);
    check(&m, "GNU semicolon within a comment is harmless",
          ".section .debug_info\n.long 16777216 # DW_AT_decl_line; note\n",
          false, true,
          ".section .debug_info\n.long 7 # DW_AT_decl_line; note\n");
    check(&m, "GNU quoted semicolon is not a statement separator",
          ".asciz \"semicolon; text\"\n", false, true,
          ".asciz \"semicolon; text\"\n");
    check(&m, "ELF debug strings do not have ABI prefixes",
          ".section .debug_str\n.asciz \"kfoo\"\n.asciz \"_kfoo\"\n",
          false, false,
          ".section .debug_str\n.asciz \"pkg.Foo#bar\"\n.asciz \"_kfoo\"\n");
    check(&m, "No comment-dependent offsets or header inference",
          HEADER STRINGS ENTRIES, true, true,
          HEADER NEW_STRINGS NEW_ENTRIES);
    check(&m, "Names-only pass also relocates offsets",
          HEADER STRINGS ENTRIES, true, false,
          HEADER NEW_STRINGS NEW_ENTRIES);
    check(&m, "Offset entries can carry comments",
          HEADER STRINGS TABLE
          ".long 0 ; first\n.long 5 ; second\n.long 12 ; third\n.long 20 ; last\n",
          true, false,
          HEADER NEW_STRINGS TABLE
          ".long 0 ; first\n.long 12 ; second\n.long 14 ; third\n.long 22 ; last\n");
    check(&m, "Changed informational offset comments do not affect relocation",
          TABLE ".long 12\n.short 5\n.short 0\n"
          ".section __DWARF,__debug_str,regular,debug\n"
          ".asciz \"kfoo\" ; a future comment layout\n"
          ".asciz \"tail\" ; string offset=999\n"
          TABLE ".long 0\n.long 5\n", true, false,
          TABLE ".long 12\n.short 5\n.short 0\n"
          ".section __DWARF,__debug_str,regular,debug\n"
          ".asciz \"pkg.Foo#bar\" ; a future comment layout\n"
          ".asciz \"tail\" ; string offset=999\n"
          TABLE ".long 0\n.long 12\n");
    check(&m, "Missing offsets table requests fallback",
          STRINGS, true, false, NULL);
    check(&m, "Unknown escape requests fallback",
          ".section __DWARF,__debug_str,regular,debug\n.asciz \"\\x41\"\n",
          true, false, NULL);
    check(&m, "Unterminated string requests fallback",
          ".section __DWARF,__debug_str,regular,debug\n.asciz \"broken\n",
          true, false, NULL);
    check(&m, "Unknown string directive requests fallback",
          ".section __DWARF,__debug_str,regular,debug\n.byte 0\n",
          true, false, NULL);
    check(&m, "Offset must refer to an exact string start",
          HEADER STRINGS TABLE ".long 0\n.long 6\n.long 12\n.long 20\n",
          true, false, NULL);
    check(&m, "Truncated table requests fallback",
          HEADER STRINGS TABLE ".long 0\n", true, false, NULL);
    check(&m, "Oversized table requests fallback",
          HEADER STRINGS ENTRIES ".long 0\n", true, false, NULL);
    check(&m, "Unknown DWARF version requests fallback",
          TABLE ".long 20\n.short 6\n.short 0\n" STRINGS ENTRIES,
          true, false, NULL);
    check(&m, "Nonzero padding requests fallback",
          TABLE ".long 20\n.short 5\n.short 1\n" STRINGS ENTRIES,
          true, false, NULL);
    check(&m, "DWARF64 header requests fallback",
          TABLE ".long 4294967295\n.quad 20\n" STRINGS ENTRIES,
          true, false, NULL);
    check(&m, "Changed header directive requests fallback",
          TABLE ".quad 20\n.short 5\n.short 0\n" STRINGS ENTRIES,
          true, false, NULL);
    check(&m, "Malformed table entry requests fallback",
          HEADER STRINGS TABLE ".long symbol\n", true, false, NULL);
    dm_free(&m);
    printf("%u dbgmap unit tests passed\n", passed);
    return 0;
}
