/* Canonical source formatter (`bhopc fmt`) and `unformatted` warning check
 * (spec Appendix C). */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include "fmt.h"
#include "lexer.h"
#include "parser.h"

#include <ctype.h>
#include "platform.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Dynamic output buffer ---------------------------------------------- */

typedef struct FmtBuf {
    char *data;
    size_t len, cap;
} FmtBuf;

static void fb_grow(FmtBuf *b, size_t need)
{
    if (b->len + need + 1 <= b->cap)
        return;
    size_t ncap = b->cap ? b->cap * 2 : 512;
    while (ncap < b->len + need + 1)
        ncap *= 2;
    char *nd = realloc(b->data, ncap);
    if (!nd)
        fatal("out of memory");
    b->data = nd;
    b->cap = ncap;
}

static void fb_bytes(FmtBuf *b, const char *s, size_t n)
{
    if (n == 0)
        return;
    fb_grow(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void fb_char(FmtBuf *b, char ch)
{
    fb_grow(b, 1);
    b->data[b->len++] = ch;
    b->data[b->len] = '\0';
}

static void fb_indent(FmtBuf *b, int level)
{
    for (int i = 0; i < level; i++)
        fb_bytes(b, "    ", 4);
}

/* Strip trailing horizontal whitespace on the current unfinished line. */
static void fb_trim_line_end(FmtBuf *b)
{
    while (b->len > 0 && (b->data[b->len - 1] == ' ' || b->data[b->len - 1] == '\t'))
        b->len--;
    if (b->data)
        b->data[b->len] = '\0';
}

static void fb_newline(FmtBuf *b)
{
    fb_trim_line_end(b);
    fb_char(b, '\n');
}

/* ---- Trivia (comments & newlines) between adjacent tokens --------------- */

typedef enum TriviaKind {
    TR_LINE_COMMENT,    /* `//...` or `///...` (without trailing newline) */
    TR_BLOCK_COMMENT,   /* block comment */
} TriviaKind;

typedef struct Trivia {
    TriviaKind kind;
    uint32_t start, len;
    bool on_same_line_as_prev; /* true if no `\n` between previous token/trivia and this comment */
    bool blank_before;         /* true if >= 2 newlines preceded this comment */
} Trivia;

typedef struct Gap {
    Trivia *items;
    uint32_t len, cap;
    uint32_t newlines_total;   /* total `\n` across the gap */
    uint32_t trailing_newlines;/* `\n` after the last comment (or total if no comments) */
} Gap;

static void gap_push(Gap *g, Trivia t)
{
    if (g->len == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 4;
        g->items = realloc(g->items, g->cap * sizeof *g->items);
        if (!g->items)
            fatal("out of memory");
    }
    g->items[g->len++] = t;
}

static void scan_gap(const unsigned char *text, uint32_t start, uint32_t end, Gap *g)
{
    memset(g, 0, sizeof *g);
    uint32_t i = start;
    uint32_t nl_since = 0;
    while (i < end) {
        unsigned char ch = text[i];
        if (ch == '\r') {
            i++;
            continue;
        }
        if (ch == '\n') {
            g->newlines_total++;
            nl_since++;
            i++;
            continue;
        }
        if (ch == ' ' || ch == '\t') {
            i++;
            continue;
        }
        if (ch == '/' && i + 1 < end && text[i + 1] == '/') {
            uint32_t cs = i;
            i += 2;
            while (i < end && text[i] != '\n' && text[i] != '\r')
                i++;
            uint32_t clen = i - cs;
            /* Trim trailing spaces/tabs inside line comment. */
            while (clen > 2 && (text[cs + clen - 1] == ' ' || text[cs + clen - 1] == '\t'))
                clen--;
            Trivia t = {
                .kind = TR_LINE_COMMENT,
                .start = cs,
                .len = clen,
                .on_same_line_as_prev = (nl_since == 0),
                .blank_before = (nl_since >= 2),
            };
            gap_push(g, t);
            nl_since = 0;
            continue;
        }
        if (ch == '/' && i + 1 < end && text[i + 1] == '*') {
            uint32_t cs = i;
            int depth = 1;
            i += 2;
            while (i < end && depth > 0) {
                if (text[i] == '/' && i + 1 < end && text[i + 1] == '*') {
                    depth++;
                    i += 2;
                } else if (text[i] == '*' && i + 1 < end && text[i + 1] == '/') {
                    depth--;
                    i += 2;
                } else {
                    i++;
                }
            }
            Trivia t = {
                .kind = TR_BLOCK_COMMENT,
                .start = cs,
                .len = i - cs,
                .on_same_line_as_prev = (nl_since == 0),
                .blank_before = (nl_since >= 2),
            };
            gap_push(g, t);
            nl_since = 0;
            continue;
        }
        i++;
    }
    g->trailing_newlines = nl_since;
}

/* ---- Token classification for canonical spacing (Appendix C.4) ---------- */

static bool is_word_like(TokKind k)
{
    if (k == T_IDENT || k == T_INT || k == T_FLOAT || k == T_CHAR ||
        k == T_STRING || k == T_CSTRING || k == T_BSTRING)
        return true;
    return k >= T_AS && k <= T_WHILE;
}

static bool is_control_kw(TokKind k)
{
    return k == T_IF || k == T_WHILE || k == T_FOR || k == T_MATCH ||
           k == T_SELECT || k == T_CATCH || k == T_TASK_SCOPE || k == T_PARALLEL;
}

static bool is_decl_or_block_kw(TokKind k)
{
    return k == T_STRUCT || k == T_ENUM || k == T_UNION || k == T_INTERFACE ||
           k == T_FN || k == T_IF || k == T_ELSE || k == T_WHILE || k == T_FOR ||
           k == T_MATCH || k == T_SELECT || k == T_TASK_SCOPE || k == T_PARALLEL ||
           k == T_UNSAFE || k == T_DEFER || k == T_ERRDEFER || k == T_CATCH || k == T_DO;
}

static bool is_binary_op(TokKind k)
{
    switch (k) {
    case T_PLUS: case T_MINUS: case T_STAR: case T_SLASH: case T_PERCENT:
    case T_PLUS_PCT: case T_MINUS_PCT: case T_STAR_PCT:
    case T_EQ_EQ: case T_BANG_EQ: case T_LT: case T_LT_EQ: case T_GT: case T_GT_EQ:
    case T_DOT_EQ_EQ: case T_DOT_BANG_EQ: case T_DOT_LT: case T_DOT_LT_EQ: case T_DOT_GT: case T_DOT_GT_EQ:
    case T_AMP_AMP: case T_PIPE_PIPE: case T_AMP: case T_PIPE: case T_CARET:
    case T_SHL: case T_SHR:
    case T_EQ: case T_PLUS_EQ: case T_MINUS_EQ: case T_STAR_EQ: case T_SLASH_EQ: case T_PERCENT_EQ:
    case T_PLUS_PCT_EQ: case T_MINUS_PCT_EQ: case T_STAR_PCT_EQ:
    case T_AMP_EQ: case T_PIPE_EQ: case T_CARET_EQ: case T_SHL_EQ: case T_SHR_EQ:
    case T_QUEST_QUEST: case T_FAT_ARROW:
        return true;
    default:
        return false;
    }
}

static bool is_prefix_context(TokKind prev)
{
    if (prev == T_EOF)
        return true;
    switch (prev) {
    case T_LPAREN: case T_LBRACKET: case T_LBRACE:
    case T_COMMA: case T_SEMI: case T_COLON:
    case T_BANG: case T_TILDE: case T_QUEST:
    case T_DOTDOT: case T_DOTDOT_EQ:
    case T_RETURN: case T_FAIL: case T_IF: case T_WHILE: case T_FOR:
    case T_MATCH: case T_IN: case T_NOT: case T_CATCH: case T_TRY:
    case T_MOVE: case T_MUT: case T_SHARED: case T_DYN: case T_AS:
    case T_IS: case T_ELSE: case T_DO: case T_ASSERT: case T_CONST:
    case T_LET: case T_VAR: case T_FN: case T_PUB: case T_PURE:
    case T_HERMETIC: case T_STRUCT: case T_ENUM:
    case T_UNION: case T_INTERFACE: case T_TYPE: case T_DISTINCT:
        return true;
    default:
        return is_binary_op(prev);
    }
}

static bool is_type_start(TokKind k)
{
    return k == T_IDENT || k == T_SELF_TYPE || k == T_LPAREN || k == T_LBRACKET ||
           k == T_QUEST || k == T_AMP || k == T_SHARED || k == T_DYN || k == T_FN;
}

/* Returns true if `]` at `rbracket_idx` closes an index/slice expression
 * (like `a[i]` or `a[i][j]`) rather than a slice/array type (`[]T`, `[4]T`, `[4][4]&T`). */
static bool is_index_rbracket(const Token *toks, uint32_t rbracket_idx, bool in_header)
{
    if (in_header)
        return false;
    uint32_t idx = rbracket_idx;
    while (idx > 0 && toks[idx].kind == T_RBRACKET) {
        /* Empty `[]` is always a slice type, never an index expression. */
        if (toks[idx - 1].kind == T_LBRACKET)
            return false;
        int depth = 1;
        uint32_t j = idx;
        while (j > 0 && depth > 0) {
            j--;
            if (toks[j].kind == T_RBRACKET)
                depth++;
            else if (toks[j].kind == T_LBRACKET)
                depth--;
        }
        if (depth != 0 || j == 0)
            return false;
        TokKind before = toks[j - 1].kind;
        if (before == T_RBRACKET) {
            idx = j - 1;
            continue;
        }
        return before == T_IDENT || before == T_RPAREN || before == T_SELF ||
               before == T_SELF_TYPE || before == T_RBRACE || before == T_STRING ||
               before == T_BSTRING || before == T_BANG;
    }
    return false;
}

static bool is_unary_tok(const Token *toks, uint32_t ntoks, uint32_t idx)
{
    TokKind cur = toks[idx].kind;
    TokKind prev = idx > 0 ? toks[idx - 1].kind : T_EOF;
    TokKind next = idx + 1 < ntoks ? toks[idx + 1].kind : T_EOF;

    if (cur == T_TILDE)
        return true;
    if (cur == T_QUEST)
        return true; /* `?T` optional type (postfix uses `?.` / `??`) */
    if (cur == T_MINUS || cur == T_STAR) {
        if (cur == T_STAR && prev == T_RBRACKET && !is_index_rbracket(toks, idx - 1, false))
            return true; /* `[]*T` / `[4]*T` */
        return is_prefix_context(prev);
    }
    if (cur == T_AMP) {
        if (next == T_MUT)
            return true; /* `&mut T` / `&mut x` is always prefix */
        if (prev == T_RBRACKET && !is_index_rbracket(toks, idx - 1, false))
            return true; /* `[]&T` / `[4]&T` */
        return is_prefix_context(prev);
    }
    if (cur == T_BANG) {
        if (is_prefix_context(prev))
            return true; /* `!cond` */
        return false;    /* either `T ! E` (binary) or `x!` (postfix) */
    }
    return false;
}

static bool is_error_union_bang(const Token *toks, uint32_t ntoks, uint32_t idx)
{
    if (toks[idx].kind != T_BANG)
        return false;
    if (idx == 0 || is_prefix_context(toks[idx - 1].kind))
        return false;
    TokKind next = idx + 1 < ntoks ? toks[idx + 1].kind : T_EOF;
    return is_type_start(next);
}

static bool is_continuation_line(TokKind prev, TokKind cur)
{
    if (cur == T_RBRACE || cur == T_RPAREN || cur == T_RBRACKET || cur == T_LBRACE)
        return false;
    if (prev == T_SEMI || prev == T_LBRACE || prev == T_RBRACE || prev == T_COMMA ||
        prev == T_LPAREN || prev == T_LBRACKET)
        return false;
    if (is_binary_op(prev) || prev == T_DOT || prev == T_QUEST_DOT ||
        prev == T_DOTDOT || prev == T_DOTDOT_EQ ||
        prev == T_AS || prev == T_IS || prev == T_CATCH)
        return true;
    if (is_binary_op(cur) || cur == T_DOT || cur == T_QUEST_DOT ||
        cur == T_AS || cur == T_IS || cur == T_CATCH)
        return true;
    return false;
}

static bool need_space_between(const Token *toks, uint32_t ntoks, uint32_t prev_idx, uint32_t cur_idx,
                               bool in_header)
{
    TokKind prev = toks[prev_idx].kind;
    TokKind cur = toks[cur_idx].kind;
    TokKind next = cur_idx + 1 < ntoks ? toks[cur_idx + 1].kind : T_EOF;
    (void)next;

    /* Never space after `@` or before `,`, `;`, `:`, `)`, `]`. */
    if (prev == T_AT)
        return false;
    if (cur == T_COMMA || cur == T_SEMI || cur == T_COLON || cur == T_RPAREN || cur == T_RBRACKET)
        return false;

    /* Never space immediately after `(` or `[`. */
    if (prev == T_LPAREN || prev == T_LBRACKET)
        return false;

    /* Empty `{}` has no interior space; non-empty single-line `{ ... }` has single space inside. */
    if (prev == T_LBRACE && cur == T_RBRACE)
        return false;
    if (prev == T_LBRACE || cur == T_RBRACE)
        return true;

    /* `(` spacing: space after control-flow keywords, binary ops, `,`, `;`, `:`, `=`, etc.;
     * NO space after identifiers/types (`foo(x)`), `fn` (`fn(x)`), `do` (`do(x)`), `)`, `]`, `.`. */
    if (cur == T_LPAREN) {
        if (is_control_kw(prev))
            return true;
        if (prev == T_IDENT || prev == T_FN || prev == T_DO || prev == T_RPAREN ||
            prev == T_RBRACKET || prev == T_SELF || prev == T_SELF_TYPE || prev == T_DOT)
            return false;
        if (is_unary_tok(toks, ntoks, prev_idx))
            return false;
        if (prev == T_DOTDOT || prev == T_DOTDOT_EQ)
            return false;
        return true;
    }

    /* `[` spacing: no space after ident/type/keyword like `List[T]`, `xs[0]`, `tile[f32, 8, 8]`, `]`, `)`. */
    if (cur == T_LBRACKET) {
        if (prev == T_IDENT || prev == T_RBRACKET || prev == T_RPAREN ||
            prev == T_SELF || prev == T_SELF_TYPE || prev == T_QUEST_DOT)
            return false;
        if (is_unary_tok(toks, ntoks, prev_idx))
            return false;
        return true;
    }

    /* `{` spacing: space for declarations/blocks, NO space for composite literals (`Vec2{`, `[4]i64{`, `[_]{`). */
    if (cur == T_LBRACE) {
        if (in_header)
            return true;
        if (prev == T_RPAREN || prev == T_FAT_ARROW || prev == T_ELSE || prev == T_UNSAFE ||
            prev == T_DEFER || prev == T_ERRDEFER || prev == T_TASK_SCOPE || prev == T_PARALLEL ||
            prev == T_SELECT || prev == T_CATCH || prev == T_DO || prev == T_TRY)
            return true;
        if (prev == T_IDENT || prev == T_RBRACKET || prev == T_SELF_TYPE)
            return false;
        return true;
    }

    /* `.` and `?.` */
    if (prev == T_DOT || prev == T_QUEST_DOT)
        return false;
    if (cur == T_QUEST_DOT)
        return false;
    if (cur == T_DOT) {
        /* Member access (`a.b`, `f().b`, `xs[0].b`, `self.x`, `"abc".bytes()`, `t.0.1`)
         * vs leading-dot (`.None`, `= .Rect`). */
        if (prev == T_IDENT || prev == T_RPAREN || prev == T_RBRACKET ||
            prev == T_SELF || prev == T_SELF_TYPE || prev == T_RBRACE ||
            prev == T_STRING || prev == T_BSTRING || prev == T_CSTRING ||
            prev == T_INT || prev == T_FLOAT || prev == T_CHAR ||
            prev == T_TRUE || prev == T_FALSE)
            return false;
        if (prev == T_BANG && !is_error_union_bang(toks, ntoks, prev_idx) && !is_unary_tok(toks, ntoks, prev_idx))
            return false;
        return true;
    }

    /* `..` and `..=`: range `0..n`, slice `xs[1..]`, spread `..args` / `..dyn I`. */
    if (prev == T_DOTDOT || prev == T_DOTDOT_EQ)
        return false;
    if (cur == T_DOTDOT || cur == T_DOTDOT_EQ) {
        if (prev == T_COMMA || prev == T_COLON)
            return true;
        return false;
    }

    /* `,`, `;`, `:` always take a space after when on the same line. */
    if (prev == T_COMMA || prev == T_SEMI || prev == T_COLON)
        return true;

    /* Unary operators have no space after them. */
    if (is_unary_tok(toks, ntoks, prev_idx))
        return false;

    /* Postfix `!` (`x!`) has no space before it; error union `T ! E` has space on both sides. */
    if (cur == T_BANG) {
        if (is_unary_tok(toks, ntoks, cur_idx))
            return true;
        return is_error_union_bang(toks, ntoks, cur_idx);
    }
    if (prev == T_BANG) {
        if (is_error_union_bang(toks, ntoks, prev_idx))
            return true;
        /* Postfix `x!` followed by binary op/keyword gets a space (`x! + 1`, `x! as i64`). */
        return true;
    }

    /* Slice/array types: `[]T`, `[]mut T`, `[4]i64`, `[]?T`, `[]&T`, `[]*T`, `[4][4]f32`.
     * When `]` closes an indexing expression (`a[i] & b`, `a[i] * b`), `&`/`*` are binary. */
    if (prev == T_RBRACKET) {
        if ((cur == T_AMP || cur == T_STAR) && is_index_rbracket(toks, prev_idx, in_header))
            return true;
        if (cur == T_IDENT || cur == T_SELF_TYPE || cur == T_MUT ||
            cur == T_QUEST || cur == T_AMP || cur == T_STAR || cur == T_DYN || cur == T_SHARED || cur == T_FN)
            return false;
        return true;
    }

    /* `kernel? fn` contextual optional-kernel marker: no space between `kernel` and `?`. */
    if (prev == T_IDENT && cur == T_QUEST && cur_idx + 1 < ntoks &&
        (toks[cur_idx + 1].kind == T_FN || toks[cur_idx + 1].kind == T_UNSAFE ||
         toks[cur_idx + 1].kind == T_PURE || toks[cur_idx + 1].kind == T_HERMETIC))
        return false;

    /* Binary operators always take spaces on both sides. */
    if (is_binary_op(prev) || is_binary_op(cur))
        return true;

    /* Adjacent words/numbers/keywords (`pub fn`, `let x`, `return 0`, `a as i64`, `) i64`). */
    if (is_word_like(prev) || is_word_like(cur) || prev == T_RPAREN || cur == T_AT || cur == T_QUEST)
        return true;

    return false;
}

/* ---- Top-level import block sorting (Appendix C.5) ---------------------- */

typedef struct ImportEntry {
    uint32_t start_tok;     /* first token (possibly `@` of `@when` or `import`) */
    uint32_t end_tok;       /* token after `;` */
    int group;              /* 0 = std/, 1 = other, 2 = import c */
    const char *sort_key;   /* string literal path without quotes */
    uint32_t orig_index;
} ImportEntry;

static int cmp_import_entry(const void *a, const void *b)
{
    const ImportEntry *ea = a;
    const ImportEntry *eb = b;
    if (ea->group != eb->group)
        return ea->group - eb->group;
    int c = strcmp(ea->sort_key, eb->sort_key);
    if (c != 0)
        return c;
    return (int)ea->orig_index - (int)eb->orig_index;
}

/* Detects a contiguous top-level run of `import ...;` declarations starting at
 * token 0 (each optionally preceded by `@when(...)`). Returns the number of
 * entries found. */
static uint32_t detect_import_run(const unsigned char *text, const Token *toks, uint32_t ntoks,
                                  ImportEntry **out_entries, Arena *a)
{
    Vec(ImportEntry) entries = { 0 };
    uint32_t i = 0;
    while (i < ntoks && toks[i].kind != T_EOF) {
        uint32_t start = i;
        /* Optional leading `@when(...)` attributes on the import. */
        while (i < ntoks && toks[i].kind == T_AT) {
            i++;
            if (i < ntoks && toks[i].kind == T_IDENT)
                i++;
            if (i < ntoks && toks[i].kind == T_LPAREN) {
                int depth = 1;
                i++;
                while (i < ntoks && depth > 0) {
                    if (toks[i].kind == T_LPAREN) depth++;
                    else if (toks[i].kind == T_RPAREN) depth--;
                    i++;
                }
            }
        }
        if (i >= ntoks || toks[i].kind != T_IMPORT)
            break;
        i++; /* consume `import` */
        int group = 1;
        if (i < ntoks && toks[i].kind == T_IDENT && toks[i].len == 1 && text[toks[i].start] == 'c') {
            group = 2;
            i++;
        }
        if (i >= ntoks || toks[i].kind != T_STRING)
            break;
        Token st = toks[i];
        const char *key = "";
        if (st.len >= 2 && text[st.start] == '"') {
            key = arena_strndup(a, (const char *)(text + st.start + 1), st.len - 2);
            if (group != 2 && strncmp(key, "std/", 4) == 0)
                group = 0;
        }
        i++;
        /* Optional `as <ident>` */
        if (i < ntoks && toks[i].kind == T_AS) {
            i++;
            if (i < ntoks && toks[i].kind == T_IDENT)
                i++;
        }
        if (i >= ntoks || toks[i].kind != T_SEMI)
            break;
        i++; /* consume `;` */

        ImportEntry e = {
            .start_tok = start,
            .end_tok = i,
            .group = group,
            .sort_key = key,
            .orig_index = entries.len,
        };
        vec_push(a, &entries, e);
    }
    *out_entries = entries.items;
    return entries.len;
}

/* ---- Core formatting engine --------------------------------------------- */

typedef struct DelimFrame {
    TokKind open_kind;
    bool multiline;         /* true if a newline appeared inside this delimiter pair */
    bool saved_header;
} DelimFrame;

static void emit_trivia_list(FmtBuf *out, const unsigned char *text, const Gap *g,
                             int indent, bool at_file_start, bool at_line_start,
                             bool allow_blank_before_first, bool *out_at_line_start)
{
    bool ls = at_line_start;
    for (uint32_t k = 0; k < g->len; k++) {
        Trivia tr = g->items[k];
        if (tr.on_same_line_as_prev && !ls) {
            /* Trailing end-of-line comment or inline block comment. */
            fb_char(out, ' ');
            fb_bytes(out, (const char *)(text + tr.start), tr.len);
            if (tr.kind == TR_LINE_COMMENT) {
                fb_newline(out);
                ls = true;
            }
        } else {
            if (!ls) {
                fb_newline(out);
                ls = true;
            }
            if (tr.blank_before && (k > 0 || (allow_blank_before_first && !at_file_start)))
                fb_newline(out);
            fb_indent(out, indent);
            fb_bytes(out, (const char *)(text + tr.start), tr.len);
            fb_newline(out);
            ls = true;
        }
    }
    *out_at_line_start = ls;
}

/* Emit a range of tokens `[start_tok, end_tok)` using pre-scanned gaps. */
static void emit_token_range(FmtBuf *out, const unsigned char *text, const Token *toks, uint32_t ntoks,
                             const Gap *gaps, uint32_t start_tok, uint32_t end_tok,
                             int *indent, bool *at_line_start, bool *in_header,
                             DelimFrame *stack, int *sp, int max_stack)
{
    for (uint32_t i = start_tok; i < end_tok; i++) {
        TokKind cur = toks[i].kind;
        bool is_closing = (cur == T_RBRACE || cur == T_RPAREN || cur == T_RBRACKET);

        /* Handle gap before token `i` (skip gap[start_tok] when caller handled it). */
        if (i > start_tok) {
            const Gap *g = &gaps[i];
            TokKind prev = toks[i - 1].kind;
            bool opening_prev = (prev == T_LBRACE || prev == T_LPAREN || prev == T_LBRACKET);

            /* If the previous token opened a delimiter and a newline follows, mark it multiline. */
            if (opening_prev && *sp > 0 && (g->newlines_total > 0 || g->len > 0)) {
                if (!stack[*sp - 1].multiline) {
                    stack[*sp - 1].multiline = true;
                    (*indent)++;
                }
            }

            /* Closing delimiter on its own line dedents before emitting. */
            bool is_cont = is_continuation_line(prev, cur);
            int comment_indent = *indent + (is_cont ? 1 : 0);
            bool dedented_for_close = false;
            if (is_closing && *sp > 0) {
                DelimFrame top = stack[*sp - 1];
                if (top.multiline) {
                    (*indent)--;
                    *in_header = top.saved_header;
                    (*sp)--;
                    dedented_for_close = true;
                } else {
                    *in_header = top.saved_header;
                    (*sp)--;
                }
            }

            bool allow_blank = !opening_prev && !is_closing;
            if (g->len > 0) {
                emit_trivia_list(out, text, g, comment_indent, false, *at_line_start,
                                 allow_blank, at_line_start);
                if (!*at_line_start && g->trailing_newlines > 0) {
                    fb_newline(out);
                    *at_line_start = true;
                }
                if (*at_line_start && g->trailing_newlines >= 2 && allow_blank)
                    fb_newline(out);
            } else if (g->newlines_total > 0) {
                if (!*at_line_start) {
                    fb_newline(out);
                    *at_line_start = true;
                }
                if (g->newlines_total >= 2 && allow_blank)
                    fb_newline(out);
            } else if (dedented_for_close && !*at_line_start) {
                /* Closing brace of a multiline block always starts on a new line. */
                fb_newline(out);
                *at_line_start = true;
            }
        } else if (is_closing && *sp > 0) {
            DelimFrame top = stack[*sp - 1];
            if (top.multiline)
                (*indent)--;
            *in_header = top.saved_header;
            (*sp)--;
        }

        /* Emit indentation or horizontal spacing before token `i`. */
        if (*at_line_start) {
            int line_indent = *indent;
            if (i > start_tok && is_continuation_line(toks[i - 1].kind, cur))
                line_indent++;
            fb_indent(out, line_indent);
            *at_line_start = false;
        } else if (i > start_tok) {
            if (need_space_between(toks, ntoks, i - 1, i, *in_header))
                fb_char(out, ' ');
        }

        /* Emit token text verbatim. */
        fb_bytes(out, (const char *)(text + toks[i].start), toks[i].len);

        /* Update header & delimiter stack state. */
        if (cur == T_LBRACE || cur == T_LPAREN || cur == T_LBRACKET) {
            if (*sp < max_stack) {
                stack[(*sp)++] = (DelimFrame){
                    .open_kind = cur,
                    .multiline = false,
                    .saved_header = *in_header,
                };
            }
            *in_header = false;
        } else if (is_decl_or_block_kw(cur)) {
            *in_header = true;
        } else if (cur == T_SEMI || cur == T_EQ || cur == T_FAT_ARROW ||
                   cur == T_RETURN || cur == T_FAIL || cur == T_LET || cur == T_VAR || cur == T_CONST) {
            *in_header = false;
        }
    }
}

char *fmt_source(const char *path, const unsigned char *text, uint32_t len, size_t *out_len)
{
    if (out_len)
        *out_len = 0;

    /* Validate syntax with BunnyHopper's own lexer + parser (Appendix C.1). */
    Compiler c;
    compiler_init(&c);
    SourceFile *sf = compiler_add_bytes(&c, path ? path : "<fmt>", (const char *)text, len);
    TokenList tl = lex_file(&c, sf);
    if (tl.lex_errors > 0) {
        arena_release(&c.arena);
        return NULL;
    }
    Ast ast = { 0 };
    if (!parse_file(&c, sf, &tl, &ast) || c.error_count > 0) {
        arena_release(&c.arena);
        return NULL;
    }

    uint32_t ntoks = tl.len; /* includes T_EOF */
    uint32_t nreal = ntoks > 0 && tl.items[ntoks - 1].kind == T_EOF ? ntoks - 1 : ntoks;

    /* Scan all gaps: gap[i] is the text between token i-1 and token i;
     * gap[nreal] is trailing trivia before EOF. */
    Gap *gaps = calloc((size_t)nreal + 1, sizeof *gaps);
    if (!gaps)
        fatal("out of memory");
    uint32_t pos = 0;
    for (uint32_t i = 0; i < nreal; i++) {
        scan_gap(text, pos, tl.items[i].start, &gaps[i]);
        pos = tl.items[i].start + tl.items[i].len;
    }
    scan_gap(text, pos, len, &gaps[nreal]);

    FmtBuf out = { 0 };
    int indent = 0;
    bool at_line_start = true;
    bool in_header = false;
    DelimFrame stack[512];
    int sp = 0;

    /* Empty / comment-only file. */
    if (nreal == 0) {
        if (gaps[0].len > 0)
            emit_trivia_list(&out, text, &gaps[0], 0, true, true, false, &at_line_start);
        goto done;
    }

    /* Emit leading file comments before token 0.
     * If token 0 starts a sortable import block, separate file-header comments
     * (those followed by a blank line) from comments directly attached to import 0! */
    ImportEntry *imports = NULL;
    uint32_t nimports = detect_import_run(text, tl.items, nreal, &imports, &c.arena);

    uint32_t body_start = 0;
    if (nimports > 1) {
        /* Split gap[0] into file-header comments vs comments attached to imports[0]. */
        Gap *g0 = &gaps[0];
        uint32_t attach_from = g0->len;
        if (g0->trailing_newlines <= 1 && g0->len > 0) {
            /* Walk backward from the end of g0 while consecutive comment lines have no blank_before. */
            attach_from = g0->len - 1;
            while (attach_from > 0 && !g0->items[attach_from].blank_before)
                attach_from--;
            /* If attach_from == 0 and g0->trailing_newlines == 1, check if it looks like a file header
             * (only keep attached if there's a blank line separating it from an earlier header, or if
             * there is no trailing blank line). Actually if g0->trailing_newlines >= 2, nothing is attached. */
        }

        /* Emit file-header comments (0 .. attach_from). */
        for (uint32_t k = 0; k < attach_from; k++) {
            Trivia tr = g0->items[k];
            if (tr.blank_before && k > 0)
                fb_newline(&out);
            fb_bytes(&out, (const char *)(text + tr.start), tr.len);
            fb_newline(&out);
        }
        if (attach_from > 0)
            fb_newline(&out);

        /* Sort imports by (group, path, orig_index). */
        qsort(imports, nimports, sizeof *imports, cmp_import_entry);

        for (uint32_t idx = 0; idx < nimports; idx++) {
            ImportEntry ie = imports[idx];
            if (idx > 0 && ie.group != imports[idx - 1].group)
                fb_newline(&out);

            /* Emit attached leading comments for this import entry. */
            if (ie.start_tok == 0) {
                for (uint32_t k = attach_from; k < g0->len; k++) {
                    fb_bytes(&out, (const char *)(text + g0->items[k].start), g0->items[k].len);
                    fb_newline(&out);
                }
            } else {
                const Gap *gi = &gaps[ie.start_tok];
                for (uint32_t k = 0; k < gi->len; k++) {
                    if (gi->items[k].on_same_line_as_prev)
                        continue; /* already emitted as trailing comment of previous import */
                    fb_bytes(&out, (const char *)(text + gi->items[k].start), gi->items[k].len);
                    fb_newline(&out);
                }
            }

            at_line_start = true;
            in_header = false;
            emit_token_range(&out, text, tl.items, nreal, gaps, ie.start_tok, ie.end_tok,
                             &indent, &at_line_start, &in_header, stack, &sp, 512);

            /* Emit any same-line trailing comment immediately after this import's `;`. */
            const Gap *gafter = &gaps[ie.end_tok];
            for (uint32_t k = 0; k < gafter->len; k++) {
                if (!gafter->items[k].on_same_line_as_prev)
                    break;
                fb_char(&out, ' ');
                fb_bytes(&out, (const char *)(text + gafter->items[k].start), gafter->items[k].len);
            }
            fb_newline(&out);
            at_line_start = true;
        }

        body_start = imports[0].end_tok;
        for (uint32_t idx = 1; idx < nimports; idx++)
            if (imports[idx].end_tok > body_start)
                body_start = imports[idx].end_tok;

        /* Handle gap between import block and rest of file. */
        if (body_start < nreal) {
            const Gap *gb = &gaps[body_start];
            bool any_leading = false;
            for (uint32_t k = 0; k < gb->len; k++)
                if (!gb->items[k].on_same_line_as_prev) { any_leading = true; break; }
            fb_newline(&out); /* blank line after import block */
            if (any_leading) {
                for (uint32_t k = 0; k < gb->len; k++) {
                    if (gb->items[k].on_same_line_as_prev)
                        continue;
                    if (gb->items[k].blank_before && k > 0)
                        fb_newline(&out);
                    fb_bytes(&out, (const char *)(text + gb->items[k].start), gb->items[k].len);
                    fb_newline(&out);
                }
                if (gb->trailing_newlines >= 2)
                    fb_newline(&out);
            }
            at_line_start = true;
        }
    } else {
        /* Emit leading comments before token 0. */
        if (gaps[0].len > 0) {
            emit_trivia_list(&out, text, &gaps[0], 0, true, true, false, &at_line_start);
            if (gaps[0].trailing_newlines >= 2)
                fb_newline(&out);
        }
        body_start = 0;
    }

    if (body_start < nreal) {
        emit_token_range(&out, text, tl.items, nreal, gaps, body_start, nreal,
                         &indent, &at_line_start, &in_header, stack, &sp, 512);
    }

    /* Trailing trivia before EOF (skip same-line comment if already emitted for import-only file). */
    if (gaps[nreal].len > 0) {
        const Gap *ge = &gaps[nreal];
        bool skip_first_inline = (nimports > 1 && body_start == nreal);
        for (uint32_t k = 0; k < ge->len; k++) {
            Trivia tr = ge->items[k];
            if (skip_first_inline && tr.on_same_line_as_prev)
                continue;
            if (tr.on_same_line_as_prev && !at_line_start) {
                fb_char(&out, ' ');
                fb_bytes(&out, (const char *)(text + tr.start), tr.len);
                fb_newline(&out);
                at_line_start = true;
            } else {
                if (!at_line_start) {
                    fb_newline(&out);
                    at_line_start = true;
                }
                if (tr.blank_before && out.len > 0)
                    fb_newline(&out);
                fb_bytes(&out, (const char *)(text + tr.start), tr.len);
                fb_newline(&out);
                at_line_start = true;
            }
        }
    }

done:
    /* Ensure single trailing newline for non-empty files (Appendix C.2). */
    while (out.len > 0 && (out.data[out.len - 1] == ' ' || out.data[out.len - 1] == '\t'))
        out.len--;
    while (out.len >= 2 && out.data[out.len - 1] == '\n' && out.data[out.len - 2] == '\n')
        out.len--;
    if (out.len > 0 && out.data[out.len - 1] != '\n')
        fb_char(&out, '\n');
    if (out.data)
        out.data[out.len] = '\0';
    else {
        out.data = calloc(1, 1);
        out.len = 0;
    }

    for (uint32_t i = 0; i <= nreal; i++)
        free(gaps[i].items);
    free(gaps);
    arena_release(&c.arena);

    if (out_len)
        *out_len = out.len;
    return out.data;
}

/* ---- `warning[unformatted]` check --------------------------------------- */

void fmt_check_file_warning(Compiler *c, uint32_t file_id)
{
    if (file_id >= c->files.len)
        return;
    const SourceFile *sf = c->files.items[file_id];
    if (!sf || sf->generated || sf->stub || !sf->path || sf->path[0] == '<')
        return;

    size_t flen = 0;
    char *formatted = fmt_source(sf->path, sf->text, sf->len, &flen);
    if (!formatted)
        return; /* syntax errors are already reported separately */

    if (flen == sf->len && (flen == 0 || memcmp(formatted, sf->text, flen) == 0)) {
        free(formatted);
        return;
    }

    /* Find first differing byte offset to report the exact line. */
    size_t diff = 0;
    size_t min_len = flen < sf->len ? flen : sf->len;
    while (diff < min_len && (unsigned char)formatted[diff] == sf->text[diff])
        diff++;
    if (diff >= sf->len && sf->len > 0)
        diff = sf->len - 1;

    uint32_t off = (uint32_t)diff;
    uint32_t line = 1, col = 1;
    source_line_col(c, file_id, off, &line, &col);
    diag_report(c, SEV_WARNING, "unformatted", file_id, off, off, line, col,
                "file is not canonically formatted; run `bhopc fmt`");
    free(formatted);
}

/* ---- `bhopc fmt` CLI subcommand ----------------------------------------- */

typedef struct PathVec {
    char **items;
    uint32_t len, cap;
} PathVec;

static void pv_push(PathVec *v, char *owned)
{
    if (v->len == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->items = realloc(v->items, v->cap * sizeof *v->items);
        if (!v->items)
            fatal("out of memory");
    }
    v->items[v->len++] = owned;
}

static int cmp_str_ptr(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void collect_kee_files_rec(const char *path, PathVec *out, int depth)
{
    if (depth > 16)
        return;
    PlatformFileKind kind = platform_file_kind(path);
    if (kind == PLATFORM_FILE) {
        size_t n = strlen(path);
        if (n > 5 && strcmp(path + n - 5, ".bhop") == 0)
            pv_push(out, heap_strndup(path, n));
        return;
    }
    if (kind != PLATFORM_DIRECTORY)
        return;
    PlatformDir *d = platform_dir_open(path);
    if (!d)
        return;
    PathVec entries = { 0 };
    const char *entry;
    while ((entry = platform_dir_read(d)) != NULL) {
        if (entry[0] == '.')
            continue;
        if (strcmp(entry, "build") == 0 || strcmp(entry, "target") == 0 ||
            strcmp(entry, "node_modules") == 0)
            continue;
        size_t length = strlen(path) + strlen(entry) + 2;
        char *full = malloc(length);
        if (!full)
            fatal("out of memory");
        snprintf(full, length, "%s/%s", path, entry);
        pv_push(&entries, full);
    }
    platform_dir_close(d);
    if (entries.len > 1)
        qsort(entries.items, entries.len, sizeof(char *), cmp_str_ptr);
    for (uint32_t i = 0; i < entries.len; i++) {
        collect_kee_files_rec(entries.items[i], out, depth + 1);
        free(entries.items[i]);
    }
    free(entries.items);
}

static void print_simple_diff(const char *path, const char *orig, size_t olen,
                              const char *fmt, size_t flen)
{
    printf("--- %s\n+++ %s (formatted)\n", path, path);
    size_t oi = 0, fi = 0;
    uint32_t line = 1;
    while (oi < olen || fi < flen) {
        size_t oe = oi;
        while (oe < olen && orig[oe] != '\n') oe++;
        size_t fe = fi;
        while (fe < flen && fmt[fe] != '\n') fe++;
        size_t ol = oe - oi;
        size_t fl = fe - fi;
        if (ol != fl || memcmp(orig + oi, fmt + fi, ol) != 0) {
            printf("@@ line %u @@\n", line);
            if (oi < olen)
                printf("-%.*s\n", (int)ol, orig + oi);
            if (fi < flen)
                printf("+%.*s\n", (int)fl, fmt + fi);
        }
        oi = oe < olen ? oe + 1 : olen;
        fi = fe < flen ? fe + 1 : flen;
        line++;
    }
}

int bhopc_fmt(int argc, char **argv)
{
    bool check_only = false;
    bool show_diff = false;
    bool use_stdin = false;
    PathVec inputs = { 0 };

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--check") == 0)
            check_only = true;
        else if (strcmp(a, "--diff") == 0) {
            show_diff = true;
            check_only = true;
        } else if (strcmp(a, "--stdin") == 0 || strcmp(a, "-") == 0) {
            use_stdin = true;
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            printf("usage: bhopc fmt [<path>...] [--stdin|-] [--check] [--diff]\n"
                   "  Formats BunnyHopper source files to canonical layout (spec Appendix C).\n"
                   "  With --stdin or -, reads source from stdin and writes formatted source to stdout.\n"
                   "  With no paths, formats all `.bhop` files in the current project.\n");
            return 0;
        } else if (a[0] == '-') {
            fprintf(stderr, "bhopc fmt: unknown option: %s\n", a);
            return 2;
        } else {
            pv_push(&inputs, heap_strndup(a, strlen(a)));
        }
    }

    if (use_stdin) {
        if (inputs.len > 0) {
            fprintf(stderr, "bhopc fmt: cannot combine --stdin with file paths\n");
            for (uint32_t j = 0; j < inputs.len; j++) free(inputs.items[j]);
            free(inputs.items);
            return 2;
        }
        size_t cap = 4096, nr = 0;
        unsigned char *buf = malloc(cap);
        if (!buf)
            fatal("out of memory");
        for (;;) {
            if (nr + 1 >= cap) {
                if (cap >= (size_t)UINT32_MAX / 2) {
                    fprintf(stderr, "bhopc fmt: stdin source too large\n");
                    free(buf);
                    return 2;
                }
                cap *= 2;
                unsigned char *nb = realloc(buf, cap);
                if (!nb)
                    fatal("out of memory");
                buf = nb;
            }
            size_t got = fread(buf + nr, 1, cap - nr - 1, stdin);
            nr += got;
            if (got == 0) {
                if (ferror(stdin)) {
                    fprintf(stderr, "bhopc fmt: cannot read stdin: %s\n", strerror(errno));
                    free(buf);
                    return 2;
                }
                break;
            }
        }
        buf[nr] = '\0';
        size_t flen = 0;
        char *formatted = fmt_source("<stdin>", buf, (uint32_t)nr, &flen);
        if (!formatted) {
            fprintf(stderr, "bhopc fmt: syntax error in <stdin>\n");
            free(buf);
            return 1;
        }
        bool differs = (flen != nr || (flen > 0 && memcmp(formatted, buf, flen) != 0));
        int rc = 0;
        if (show_diff) {
            if (differs)
                print_simple_diff("<stdin>", (const char *)buf, nr, formatted, flen);
            rc = differs ? 1 : 0;
        } else if (check_only) {
            rc = differs ? 1 : 0;
        } else {
            if (flen > 0 && fwrite(formatted, 1, flen, stdout) != flen) {
                fprintf(stderr, "bhopc fmt: cannot write stdout: %s\n", strerror(errno));
                rc = 2;
            }
            fflush(stdout);
        }
        free(formatted);
        free(buf);
        return rc;
    }

    PathVec files = { 0 };
    if (inputs.len == 0) {
        collect_kee_files_rec(".", &files, 0);
    } else {
        for (uint32_t i = 0; i < inputs.len; i++) {
            if (platform_file_kind(inputs.items[i]) == PLATFORM_MISSING) {
                fprintf(stderr, "bhopc fmt: cannot find %s\n", inputs.items[i]);
                for (uint32_t j = 0; j < inputs.len; j++) free(inputs.items[j]);
                free(inputs.items);
                for (uint32_t j = 0; j < files.len; j++) free(files.items[j]);
                free(files.items);
                return 2;
            }
            collect_kee_files_rec(inputs.items[i], &files, 0);
        }
    }

    uint32_t changed = 0;
    uint32_t errors = 0;
    for (uint32_t i = 0; i < files.len; i++) {
        const char *p = files.items[i];
        uint64_t size;
        FILE *f = platform_open_regular(p, &size);
        if (!f) {
            fprintf(stderr, "bhopc fmt: cannot read %s: %s\n", p, strerror(errno));
            errors++;
            continue;
        }
        if (size > UINT32_MAX || size >= SIZE_MAX) {
            fprintf(stderr, "bhopc fmt: source too large: %s\n", p);
            fclose(f);
            errors++;
            continue;
        }
        size_t nr = (size_t)size;
        unsigned char *buf = malloc(nr + 1);
        if (!buf)
            fatal("out of memory");
        bool complete = fread(buf, 1, nr, f) == nr && fgetc(f) == EOF && !ferror(f);
        fclose(f);
        if (!complete) {
            fprintf(stderr, "bhopc fmt: cannot read complete source: %s\n", p);
            free(buf);
            errors++;
            continue;
        }
        buf[nr] = '\0';

        size_t flen = 0;
        char *formatted = fmt_source(p, buf, (uint32_t)nr, &flen);
        if (!formatted) {
            fprintf(stderr, "bhopc fmt: syntax error in %s (skipped)\n", p);
            free(buf);
            errors++;
            continue;
        }

        bool differs = (flen != nr || (flen > 0 && memcmp(formatted, buf, flen) != 0));
        if (differs) {
            changed++;
            if (show_diff) {
                print_simple_diff(p, (const char *)buf, nr, formatted, flen);
            } else if (check_only) {
                printf("%s\n", p);
            } else if (!platform_write_atomic(p, formatted, flen, NULL, 0, PLATFORM_REPLACE_SOURCE)) {
                fprintf(stderr, "bhopc fmt: cannot replace %s\n", p);
                errors++;
            }
        }
        free(formatted);
        free(buf);
    }

    for (uint32_t i = 0; i < inputs.len; i++) free(inputs.items[i]);
    free(inputs.items);
    for (uint32_t i = 0; i < files.len; i++) free(files.items[i]);
    free(files.items);

    if (errors > 0)
        return 2;
    if (check_only && changed > 0)
        return 1;
    return 0;
}
