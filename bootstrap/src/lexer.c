/* The lexer: spec chapter 2. */
#include "lexer.h"

static const struct { const char *text; uint8_t len; uint8_t kind; } keywords[] = {
#define X(name, text) { text, sizeof text - 1, T_##name },
    BHOPC_KEYWORDS(X)
#undef X
};

static const struct { const char *text; uint8_t len; uint8_t kind; } puncts[] = {
#define X(name, text) { text, sizeof text - 1, T_##name },
    BHOPC_PUNCTS(X)
#undef X
};

const char *tok_kind_name(TokKind k)
{
    switch (k) {
    case T_EOF: return "end of file";
    case T_ERROR: return "invalid character";
    case T_IDENT: return "identifier";
    case T_INT: return "integer literal";
    case T_FLOAT: return "floating-point literal";
    case T_CHAR: return "character literal";
    case T_STRING: return "string literal";
    case T_CSTRING: return "C string literal";
    case T_BSTRING: return "byte string literal";
#define X(name, text) case T_##name: return "`" text "`";
    BHOPC_KEYWORDS(X)
    BHOPC_PUNCTS(X)
#undef X
    default: return "token";
    }
}

typedef struct Lexer {
    Compiler *c;
    const SourceFile *f;
    const unsigned char *s;
    uint32_t len;
    uint32_t pos;
    uint32_t line, line_start;
    Vec(Token) toks;
    Vec(DocLine) docs;
    uint32_t errors;
    uint32_t first_error;
    /* Each slug is reported at most once per line: the runner expects
     * exactly one diagnostic per annotation, and a line of garbage should
     * not produce a wall of identical errors. */
    uint32_t seen_line;
    const char *seen[8];
    int seen_count;
} Lexer;

static void lex_error(Lexer *L, const char *slug, uint32_t offset, uint32_t line,
                      uint32_t col, const char *msg)
{
    if (offset < L->first_error)
        L->first_error = offset;
    if (L->seen_line != line) {
        L->seen_line = line;
        L->seen_count = 0;
    }
    for (int i = 0; i < L->seen_count; i++)
        if (L->seen[i] == slug)
            return;
    if (L->seen_count < 8)
        L->seen[L->seen_count++] = slug;
    L->errors++;
    /* About what was read since offset, or the byte there. */
    uint32_t end = L->pos > offset ? L->pos : offset + 1;
    diag_report(L->c, SEV_ERROR, slug, L->f->id, offset, span_head_end(L->c, L->f->id, offset, end), line, col, "%s",
                msg);
}

static uint32_t col_of(const Lexer *L, uint32_t pos)
{
    return pos - L->line_start + 1;
}

/* Error at the current position. */
static void error_here(Lexer *L, const char *slug, uint32_t pos, const char *msg)
{
    lex_error(L, slug, pos, L->line, col_of(L, pos), msg);
}

static void newline_at(Lexer *L, uint32_t pos)
{
    L->line++;
    L->line_start = pos + 1;
}

static int at(const Lexer *L, uint32_t pos)
{
    return pos < L->len ? L->s[pos] : -1;
}

static bool is_ident_start(int ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_'; }
static bool is_digit(int ch) { return ch >= '0' && ch <= '9'; }
static bool is_ident_char(int ch) { return is_ident_start(ch) || is_digit(ch); }
static bool is_hex(int ch) { return is_digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F'); }

static int hex_value(int ch)
{
    if (is_digit(ch))
        return ch - '0';
    return (ch | 0x20) - 'a' + 10;
}

/* Length of the valid UTF-8 sequence at pos, or 0 if it is not one. */
static uint32_t utf8_seq(const Lexer *L, uint32_t pos, uint32_t *cp)
{
    int b0 = at(L, pos);
    if (b0 < 0x80) {
        *cp = (uint32_t)b0;
        return 1;
    }
    uint32_t n, min;
    uint32_t v;
    if (b0 >= 0xc2 && b0 <= 0xdf) { n = 2; v = b0 & 0x1f; min = 0x80; }
    else if (b0 >= 0xe0 && b0 <= 0xef) { n = 3; v = b0 & 0x0f; min = 0x800; }
    else if (b0 >= 0xf0 && b0 <= 0xf4) { n = 4; v = b0 & 0x07; min = 0x10000; }
    else return 0;
    for (uint32_t i = 1; i < n; i++) {
        int b = at(L, pos + i);
        if (b < 0 || (b & 0xc0) != 0x80)
            return 0;
        v = (v << 6) | (b & 0x3f);
    }
    if (v < min || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff))
        return 0;
    *cp = v;
    return n;
}

/* Skips one character of comment or literal content; reports invalid UTF-8.
 * Does not handle '\n' (callers do). */
static void skip_content_char(Lexer *L)
{
    uint32_t cp;
    uint32_t n = utf8_seq(L, L->pos, &cp);
    if (n == 0) {
        error_here(L, "invalid-utf8", L->pos, "invalid UTF-8 byte");
        n = 1;
    }
    L->pos += n;
}

static void push(Lexer *L, TokKind kind, uint8_t flags, uint32_t start, uint32_t line, uint32_t col)
{
    Token t = { .kind = (uint8_t)kind, .flags = flags, .start = start,
                .len = L->pos - start, .line = line, .col = col };
    vec_push(&L->c->arena, &L->toks, t);
}

/* ---- Comments --------------------------------------------------------- */

static void line_comment(Lexer *L)
{
    while (L->pos < L->len && L->s[L->pos] != '\n')
        skip_content_char(L);
}

static void block_comment(Lexer *L)
{
    uint32_t start = L->pos, line = L->line, col = col_of(L, start);
    L->pos += 2;
    for (;;) {
        if (L->pos >= L->len) {
            lex_error(L, "unterminated-comment", start, line, col,
                      "block comment is not closed before the end of the file");
            return;
        }
        int ch = L->s[L->pos];
        if (ch == '*' && at(L, L->pos + 1) == '/') {
            L->pos += 2;
            return;
        }
        if (ch == '\n') {
            newline_at(L, L->pos);
            L->pos++;
        } else {
            skip_content_char(L);
        }
    }
}

/* ---- Literals --------------------------------------------------------- */

/* Reads the escape at L->pos (a backslash). Returns false and reports
 * invalid-escape if it is not one of 2.7. `*unicode` is set for \u{...}.
 * `bytes` allows `\x80`-`\xFF`: those are bytes, not characters, so they
 * belong only in literals of bytes (`b"..."`, `c"..."`, `b'...'`). In a
 * `str`, which is UTF-8 (2.7), and in a `char`, a Unicode scalar, `\xHH`
 * is limited to ASCII so that it means the same character in both. */
static bool escape(Lexer *L, bool *unicode, bool bytes)
{
    uint32_t start = L->pos;
    int ch = at(L, start + 1);
    *unicode = false;
    switch (ch) {
    case 'n': case 'r': case 't': case '0': case '\\': case '"': case '\'':
        L->pos += 2;
        return true;
    case 'x':
        L->pos += 2;
        for (int i = 0; i < 2; i++) {
            if (!is_hex(at(L, L->pos))) {
                error_here(L, "invalid-escape", start, "`\\x` needs two hexadecimal digits");
                return false;
            }
            L->pos++;
        }
        if (!bytes && hex_value(L->s[start + 2]) > 7) {
            error_here(L, "invalid-escape", start,
                       "`\\x` above `\\x7F` is a byte, allowed only in `b\"\"`, `c\"\"` and `b''`; "
                       "write the character as `\\u{...}`");
            return false;
        }
        return true;
    case 'u': {
        *unicode = true;
        L->pos += 2;
        if (at(L, L->pos) != '{') {
            error_here(L, "invalid-escape", start, "`\\u` needs a value in braces: `\\u{...}`");
            return false;
        }
        L->pos++;
        uint32_t value = 0, digits = 0;
        while (is_hex(at(L, L->pos))) {
            if (value <= 0x10ffff)
                value = value * 16 + (uint32_t)hex_value(L->s[L->pos]);
            digits++;
            L->pos++;
        }
        if (at(L, L->pos) != '}') {
            error_here(L, "invalid-escape", start, "`\\u{` is not closed with `}`");
            return false;
        }
        L->pos++;
        if (digits == 0 || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
            error_here(L, "invalid-escape", start, "`\\u{...}` is not a Unicode scalar value");
            return false;
        }
        return true;
    }
    default:
        L->pos++;
        if (ch >= 0 && ch != '\n')
            skip_content_char(L);
        error_here(L, "invalid-escape", start, "unknown escape");
        return false;
    }
}

/* "...", c"..." and b"...": one line, with escapes. L->pos is at the quote. */
static void quoted_string(Lexer *L, TokKind kind, uint32_t start)
{
    uint32_t line = L->line, col = col_of(L, start);
    L->pos++;
    for (;;) {
        int ch = at(L, L->pos);
        if (ch < 0 || ch == '\n') {
            lex_error(L, "unterminated-string", start, line, col,
                      "string literal is not closed on its line");
            break;
        }
        if (ch == '"') {
            L->pos++;
            break;
        }
        if (ch == '\\') {
            bool u;
            escape(L, &u, kind != T_STRING);
        } else {
            skip_content_char(L);
        }
    }
    push(L, kind, 0, start, line, col);
}

/* r"..." and r#"..."#: no escapes, may span lines. L->pos is at the 'r'. */
static void raw_string(Lexer *L, uint32_t hashes)
{
    uint32_t start = L->pos, line = L->line, col = col_of(L, start);
    L->pos += 2 + hashes;
    for (;;) {
        if (L->pos >= L->len) {
            lex_error(L, "unterminated-string", start, line, col,
                      "raw string is not closed before the end of the file");
            break;
        }
        int ch = L->s[L->pos];
        if (ch == '"') {
            uint32_t n = 0;
            while (n < hashes && at(L, L->pos + 1 + n) == '#')
                n++;
            L->pos += 1 + n;
            if (n == hashes)
                break;
        } else if (ch == '\n') {
            newline_at(L, L->pos);
            L->pos++;
        } else {
            skip_content_char(L);
        }
    }
    push(L, T_STRING, TF_RAW, start, line, col);
}

/* 'x' and b'x'. L->pos is at the quote. */
static void char_literal(Lexer *L, bool byte, uint32_t start)
{
    uint32_t line = L->line, col = col_of(L, start);
    L->pos++;
    uint32_t count = 0;
    bool bad = false, reported = false, non_ascii = false;
    for (;;) {
        int ch = at(L, L->pos);
        if (ch == '\'') {
            L->pos++;
            break;
        }
        if (ch < 0 || ch == '\n' || (count >= 1 && ch != '\\' && !is_ident_char(ch) && ch < 0x80)) {
            /* No closing quote nearby: a lone quote, not a long literal. */
            bad = true;
            break;
        }
        if (ch == '\\') {
            bool u;
            if (!escape(L, &u, byte))
                reported = true;
            if (u && byte)
                bad = true;
        } else {
            uint32_t cp;
            if (utf8_seq(L, L->pos, &cp) == 0)
                reported = true;
            if (ch >= 0x80)
                non_ascii = true;
            skip_content_char(L);
        }
        count++;
    }
    if (count != 1 || (byte && non_ascii))
        bad = true;
    if (bad && !reported)
        lex_error(L, "invalid-char-literal", start, line, col,
                  byte ? "a byte literal holds one ASCII character or escape"
                       : "a character literal holds exactly one character or escape");
    push(L, byte ? T_INT : T_CHAR, byte ? TF_BYTE : 0, start, line, col);
}

static uint32_t scan_while(Lexer *L, bool (*pred)(int))
{
    uint32_t n = 0;
    while (pred(at(L, L->pos))) {
        L->pos++;
        n++;
    }
    return n;
}

static bool is_hex_or_us(int ch) { return is_hex(ch) || ch == '_'; }
static bool is_dec_or_us(int ch) { return is_digit(ch) || ch == '_'; }
static bool is_oct_or_us(int ch) { return (ch >= '0' && ch <= '7') || ch == '_'; }
static bool is_bin_or_us(int ch) { return ch == '0' || ch == '1' || ch == '_'; }

/* Whether s[from, to) is a run of digits in which each `_` stands between
 * two digits (2.7): `1_000` and `FF_FF`, not ``, `_FF`, `1_` or `1__0`. */
static bool digit_run_ok(const Lexer *L, uint32_t from, uint32_t to)
{
    if (from == to || L->s[from] == '_' || L->s[to - 1] == '_')
        return false;
    for (uint32_t i = from + 1; i < to; i++)
        if (L->s[i] == '_' && L->s[i - 1] == '_')
            return false;
    return true;
}

/* A decimal integer literal other than `0` that begins with `0`, s[start,
 * L->pos) (2.7). C reads `0777` as octal, so the message names both
 * readings, and only the decimal one when a digit is 8 or 9. */
static void leading_zero(Lexer *L, bool tuple_index, uint32_t start, uint32_t line, uint32_t col)
{
    uint32_t len = L->pos - start, skip = 0;
    while (skip < len && (L->s[start + skip] == '0' || L->s[start + skip] == '_'))
        skip++;
    bool octal = true;
    for (uint32_t i = start; i < L->pos; i++)
        if (L->s[i] == '8' || L->s[i] == '9')
            octal = false;
    /* The literal without its leading zeros, or `0` when it is all zeros. */
    const char *digits = skip == len ? "0" : (const char *)L->s + start + skip;
    int n = skip == len ? 1 : (int)(len - skip);
    /* The longest suggestion quotes the significant digits twice. */
    enum { max_digits = 40 };
    char msg[128 + 2 * max_digits];
    if (n > max_digits)
        snprintf(msg, sizeof msg, "leading zeros in %s are not permitted%s",
                 tuple_index ? "a tuple index" : "decimal integer literals",
                 octal && !tuple_index ? "; use an `0o` prefix for octal" : "");
    else if (tuple_index || !octal)
        snprintf(msg, sizeof msg, "leading zeros in %s are not permitted; write `%.*s`",
                 tuple_index ? "a tuple index" : "decimal integer literals", n, digits);
    else
        snprintf(msg, sizeof msg,
                 "leading zeros in decimal integer literals are not permitted; "
                 "write `0o%.*s` for octal or `%.*s` for decimal",
                 n, digits, n, digits);
    lex_error(L, "leading-zero", start, line, col, msg);
}

static void number(Lexer *L, bool after_dot)
{
    uint32_t start = L->pos, line = L->line, col = col_of(L, start);
    TokKind kind = T_INT;
    bool bad = false;
    int next = at(L, start + 1);
    if (after_dot) {
        /* Digits after a `.` token are a tuple index, a decimal integer
         * literal (2.7, A.8 rule 12). */
        uint32_t from = L->pos;
        scan_while(L, is_dec_or_us);
        bad = !digit_run_ok(L, from, L->pos);
    } else if (L->s[start] == '0' && (next == 'x' || next == 'o' || next == 'b')) {
        L->pos += 2;
        bool (*pred)(int) = next == 'x' ? is_hex_or_us : next == 'o' ? is_oct_or_us : is_bin_or_us;
        uint32_t from = L->pos;
        scan_while(L, pred);
        bad = !digit_run_ok(L, from, L->pos);
        if (!bad && next == 'x' && at(L, L->pos) == '.' && is_hex(at(L, L->pos + 1))) {
            /* A hexadecimal float needs its `p` exponent; otherwise the
             * `.` is a separate token, as in `0xFF.max()`. */
            uint32_t frac = L->pos + 1, q = frac;
            while (is_hex_or_us(at(L, q)))
                q++;
            if (at(L, q) == 'p') {
                uint32_t frac_end = q;
                q++;
                if (at(L, q) == '+' || at(L, q) == '-')
                    q++;
                if (is_digit(at(L, q))) {
                    if (!digit_run_ok(L, frac, frac_end))
                        bad = true;
                    while (is_digit(at(L, q)))
                        q++;
                    L->pos = q;
                    kind = T_FLOAT;
                }
            }
        }
    } else {
        scan_while(L, is_dec_or_us);
        bad = !digit_run_ok(L, start, L->pos);
        if (at(L, L->pos) == '.' && is_digit(at(L, L->pos + 1))) {
            uint32_t from = ++L->pos;
            scan_while(L, is_dec_or_us);
            if (!digit_run_ok(L, from, L->pos))
                bad = true;
            kind = T_FLOAT;
        }
        int e = at(L, L->pos);
        if (e == 'e' || e == 'E') {
            uint32_t q = L->pos + 1;
            if (at(L, q) == '+' || at(L, q) == '-')
                q++;
            if (is_digit(at(L, q))) {
                while (is_digit(at(L, q)))
                    q++;
                L->pos = q;
                kind = T_FLOAT;
            } else {
                bad = true;
            }
        }
    }
    /* Letters or digits glued to a literal make it malformed, rather than a
     * literal followed by a name (docs/diagnostics.md, malformed-number). */
    if (is_ident_char(at(L, L->pos)))
        bad = true;
    if (bad) {
        while (is_ident_char(at(L, L->pos)))
            L->pos++;
        lex_error(L, "malformed-number", start, line, col, "malformed numeric literal");
    } else if (kind == T_INT && L->s[start] == '0' && is_dec_or_us(at(L, start + 1))) {
        leading_zero(L, after_dot, start, line, col);
    }
    push(L, kind, 0, start, line, col);
}

/* An identifier, or a run of non-ASCII text where code is expected. */
static void identifier(Lexer *L)
{
    uint32_t start = L->pos, line = L->line, col = col_of(L, start);
    bool non_ascii = false;
    /* A private identifier prefix used only by trusted generated source.
     * Keep it in the interned symbol: ordinary source can never bind it. */
    if (L->f->generated && at(L, L->pos) == 1)
        L->pos++;
    for (;;) {
        int ch = at(L, L->pos);
        if (is_ident_char(ch)) {
            L->pos++;
        } else if (ch >= 0x80) {
            uint32_t cp;
            if (utf8_seq(L, L->pos, &cp))
                non_ascii = true;
            skip_content_char(L);
        } else {
            break;
        }
    }
    if (non_ascii)
        lex_error(L, "non-ascii-identifier", start, line, col,
                  "identifiers are ASCII only");
    TokKind kind = T_IDENT;
    uint32_t n = L->pos - start;
    for (size_t i = 0; i < sizeof keywords / sizeof *keywords; i++)
        if (keywords[i].len == n && memcmp(keywords[i].text, L->s + start, n) == 0)
            kind = keywords[i].kind;
    push(L, kind, 0, start, line, col);
}

TokenList lex_file(Compiler *c, const SourceFile *f)
{
    Lexer L = { .c = c, .f = f, .s = f->text, .len = f->len, .line = 1, .first_error = UINT32_MAX };
    /* Typical code has a token per four or five bytes. */
    vec_reserve(&c->arena, &L.toks, L.len / 4 + 16);
    if (L.len >= 3 && L.s[0] == 0xef && L.s[1] == 0xbb && L.s[2] == 0xbf) {
        lex_error(&L, "byte-order-mark", 0, 1, 1, "a source file must not begin with a byte order mark");
        L.pos = 3;
    }
    while (L.pos < L.len) {
        uint32_t start = L.pos;
        int ch = L.s[start];
        int next = at(&L, start + 1);
        if (ch == ' ' || ch == '\t' || ch == '\r') {
            L.pos++;
        } else if (f->generated && ch == 1 && is_ident_start(next)) {
            identifier(&L);
        } else if (ch < 0x20 && ch != '\n') {
            /* 2.1: the only whitespace is space, tab, LF and CR. A run of
             * control characters is one error. */
            while (L.pos < L.len && L.s[L.pos] < 0x20 && L.s[L.pos] != '\n' &&
                   L.s[L.pos] != '\t' && L.s[L.pos] != '\r')
                L.pos++;
            error_here(&L, "invalid-character", start,
                       "a control character outside a comment or literal; whitespace is "
                       "space, tab, LF and CR");
        } else if (ch == 0x7f) {
            L.pos++;
            error_here(&L, "invalid-character", start,
                       "a control character outside a comment or literal");
        } else if (ch == '\n') {
            newline_at(&L, start);
            L.pos++;
        } else if (ch == '/' && next == '/') {
            line_comment(&L);
            if (at(&L, start + 2) == '/') {
                DocLine d = { start, L.pos - start, L.line, L.toks.len };
                vec_push(&c->arena, &L.docs, d);
            }
        } else if (ch == '/' && next == '*') {
            block_comment(&L);
        } else if (ch == '"') {
            quoted_string(&L, T_STRING, start);
        } else if (ch == '\'') {
            char_literal(&L, false, start);
        } else if ((ch == 'c' || ch == 'b') && next == '"') {
            L.pos++;
            quoted_string(&L, ch == 'c' ? T_CSTRING : T_BSTRING, start);
        } else if (ch == 'b' && next == '\'') {
            L.pos++;
            char_literal(&L, true, start);
        } else if (ch == 'r' && (next == '"' || next == '#')) {
            uint32_t hashes = 0;
            while (at(&L, start + 1 + hashes) == '#')
                hashes++;
            if (at(&L, start + 1 + hashes) == '"')
                raw_string(&L, hashes);
            else
                identifier(&L);
        } else if (is_ident_start(ch) || ch >= 0x80) {
            identifier(&L);
        } else if (is_digit(ch)) {
            bool after_dot = L.toks.len > 0 && (L.toks.items[L.toks.len - 1].kind == T_DOT
                                                 || L.toks.items[L.toks.len - 1].kind == T_QUEST_DOT);
            number(&L, after_dot);
        } else {
            TokKind kind = T_ERROR;
            uint32_t n = 1;
            for (size_t i = 0; i < sizeof puncts / sizeof *puncts; i++) {
                if (L.len - start >= puncts[i].len &&
                    memcmp(puncts[i].text, L.s + start, puncts[i].len) == 0) {
                    kind = puncts[i].kind;
                    n = puncts[i].len;
                    break;
                }
            }
            L.pos += n;
            push(&L, kind, 0, start, L.line, col_of(&L, start));
        }
    }
    Token eof = { .kind = T_EOF, .start = L.len, .line = 1, .col = 1 };
    if (L.toks.len) {
        const Token *last = &L.toks.items[L.toks.len - 1];
        eof.line = last->line;
        eof.col = last->col;
    }
    vec_push(&c->arena, &L.toks, eof);
    return (TokenList){ L.toks.items, L.toks.len, L.errors, L.first_error, L.docs.items, L.docs.len };
}
