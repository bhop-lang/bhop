#ifndef BHOPC_PARSER_H
#define BHOPC_PARSER_H

#include "ast.h"
#include "lexer.h"

/* Parses one file into `ast` (Appendix A). Returns false after reporting
 * the first syntax error, at the first token that no valid program can
 * continue with; the tree is then incomplete and must not be used. */
bool parse_file(Compiler *c, const SourceFile *f, const TokenList *toks, Ast *ast);

/* For a file with lexical errors: reports the syntax error, if any, at a
 * token before the first lexical error (where no valid program could
 * continue, whatever follows), and nothing else. Builds no tree. */
void parse_before_lex_error(Compiler *c, const SourceFile *f, const TokenList *toks);

#endif
