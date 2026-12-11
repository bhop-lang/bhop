#ifndef BHOPC_LEXER_H
#define BHOPC_LEXER_H

#include "compiler.h"
#include "token.h"

/* One `///` line (2.3). The parser attaches runs of them to the
 * declarations that follow. */
typedef struct DocLine {
    uint32_t start, len;    /* the whole comment, `///` included */
    uint32_t line;
    uint32_t next_tok;      /* index of the first token after the comment */
} DocLine;

typedef struct TokenList {
    Token *items;
    uint32_t len;           /* includes the final T_EOF */
    uint32_t lex_errors;    /* lexical diagnostics reported for the file */
    uint32_t first_error;   /* the smallest offset of a lexical error, or
                               UINT32_MAX */
    DocLine *docs;          /* in source order */
    uint32_t ndocs;
} TokenList;

/* Splits a file into tokens, reporting lexical errors (chapter 2). It never
 * fails: every byte ends up in some token, comment or diagnostic. */
TokenList lex_file(Compiler *c, const SourceFile *f);

#endif
