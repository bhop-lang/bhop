/* Tokens of spec chapter 2. */
#ifndef BHOPC_TOKEN_H
#define BHOPC_TOKEN_H

#include "base.h"

/* Reserved words (2.5). Contextual keywords are IDENT tokens; the parser
 * checks their spelling where the grammar gives them a meaning. */
#define BHOPC_KEYWORDS(X)                                                    \
    X(AS, "as") X(ASM, "asm") X(ASSERT, "assert") X(BREAK, "break") X(CATCH, "catch")       \
    X(CONST, "const") X(CONTINUE, "continue") X(DEFER, "defer")               \
    X(DISTINCT, "distinct") X(DO, "do") X(DYN, "dyn") X(ELSE, "else")         \
    X(ENUM, "enum") X(ERRDEFER, "errdefer") X(EXTERN, "extern")               \
    X(FAIL, "fail") X(FALSE, "false") X(FN, "fn") X(FOR, "for")               \
    X(HERMETIC, "hermetic") X(IF, "if") X(IMPORT, "import") X(IN, "in")       \
    X(INTERFACE, "interface") X(IS, "is") X(LET, "let")                       \
    X(MATCH, "match") X(MOVE, "move") X(MUT, "mut") X(NOT, "not") X(NULL, "null") \
    X(PARALLEL, "parallel") X(PUB, "pub") X(PURE, "pure")                     \
    X(RETURN, "return") X(SELECT, "select")                                   \
    X(SELF, "self") X(SELF_TYPE, "Self") X(SHARED, "shared")                  \
    X(SPAWN, "spawn") X(STRUCT, "struct") X(TASK_SCOPE, "task_scope")         \
    X(TRUE, "true") X(TRY, "try") X(TYPE, "type") X(UNINIT, "uninit")         \
    X(UNION, "union") X(UNSAFE, "unsafe") X(VAR, "var")                       \
    X(WHILE, "while")

/* Operators and punctuation (2.6), longest first within each prefix so that
 * the lexer can take the first match greedily. */
#define BHOPC_PUNCTS(X)                                                      \
    X(PLUS_PCT_EQ, "+%=") X(MINUS_PCT_EQ, "-%=") X(STAR_PCT_EQ, "*%=")        \
    X(SHL_EQ, "<<=") X(SHR_EQ, ">>=") X(DOTDOT_EQ, "..=")                     \
    X(DOT_EQ_EQ, ".==") X(DOT_BANG_EQ, ".!=") X(DOT_LT_EQ, ".<=")             \
    X(DOT_GT_EQ, ".>=") X(DOT_LT, ".<") X(DOT_GT, ".>")                       \
    X(PLUS_EQ, "+=") X(MINUS_EQ, "-=") X(STAR_EQ, "*=") X(SLASH_EQ, "/=")     \
    X(PERCENT_EQ, "%=") X(AMP_EQ, "&=") X(PIPE_EQ, "|=") X(CARET_EQ, "^=")    \
    X(EQ_EQ, "==") X(BANG_EQ, "!=") X(LT_EQ, "<=") X(GT_EQ, ">=")             \
    X(AMP_AMP, "&&") X(PIPE_PIPE, "||") X(SHL, "<<") X(SHR, ">>")             \
    X(PLUS_PCT, "+%") X(MINUS_PCT, "-%") X(STAR_PCT, "*%") X(DOTDOT, "..")    \
    X(QUEST_QUEST, "??") X(QUEST_DOT, "?.") X(FAT_ARROW, "=>")                \
    X(PLUS, "+") X(MINUS, "-") X(STAR, "*") X(SLASH, "/") X(PERCENT, "%")     \
    X(AMP, "&") X(PIPE, "|") X(CARET, "^") X(TILDE, "~") X(BANG, "!")         \
    X(LT, "<") X(GT, ">") X(EQ, "=") X(DOT, ".") X(COMMA, ",") X(SEMI, ";")   \
    X(COLON, ":") X(QUEST, "?") X(AT, "@") X(LPAREN, "(") X(RPAREN, ")")      \
    X(LBRACKET, "[") X(RBRACKET, "]") X(LBRACE, "{") X(RBRACE, "}")

typedef enum TokKind {
    T_EOF,
    T_ERROR,    /* a character that begins no token; the parser rejects it */
    T_IDENT,
    T_INT,      /* includes byte literals (A.1) */
    T_FLOAT,
    T_CHAR,
    T_STRING,   /* includes raw strings */
    T_CSTRING,
    T_BSTRING,
#define X(name, text) T_##name,
    BHOPC_KEYWORDS(X)
    BHOPC_PUNCTS(X)
#undef X
    T_COUNT
} TokKind;

enum {
    TF_RAW = 1,     /* r"..." */
    TF_BYTE = 2,    /* b'x', an INT */
};

typedef struct Token {
    uint8_t kind;
    uint8_t flags;
    uint32_t start, len;    /* byte range in the file */
    uint32_t line, col;     /* 1-based; col counts bytes */
} Token;

const char *tok_kind_name(TokKind k);

#endif
