/* Recursive-descent parser for Appendix A, with precedence climbing for the
 * binary operators of 5.2.
 *
 * The grammar is LALR(1), and the parser makes every decision from the
 * current token, and in three places (labels, named initializers, select
 * bindings: `IDENT :` and `IDENT =`) from the token after it. It consumes a
 * token only when the token can continue the program, so the first syntax
 * error is reported at the same token where an LR parser for Appendix A
 * would detect it, which docs/diagnostics.md requires. Parsing stops at
 * the first error: later errors in the same file would mostly be
 * consequences of the first. */
#include "parser.h"

#include <setjmp.h>
#include <stdio.h>

/* Nesting limit for recursive constructs. Real programs stay far below it;
 * it keeps deeply nested input from overflowing the C stack, even under
 * AddressSanitizer, whose frames are larger. */
enum { MAX_DEPTH = 4096 };

typedef struct Parser {
    Compiler *c;
    const SourceFile *f;
    Ast *ast;
    const Token *toks;
    uint32_t ntoks;
    uint32_t pos;
    uint32_t depth;
    /* Token index + 1: a possible angle-bracket typo after a type name,
     * or at the close of type arguments. A hint is emitted only on failure;
     * a cast followed by `<` may instead continue as a valid comparison. */
    uint32_t type_arg_open_hint;
    uint32_t type_arg_close_hint;
    const DocLine *docs;
    uint32_t ndocs;
    uint32_t doc_pos;       /* first doc line not yet attached or passed */
    uint32_t quiet_from;    /* errors at this token index or later are not
                               reported (parse_before_lex_error) */
    Vec(char) doc_text;
    Vec(uint32_t) scratch;  /* elements of lists being built, as a stack */
    jmp_buf bail;
} Parser;

/* ---- Errors ----------------------------------------------------------- */

BHOPC_NORETURN static void bail_out(Parser *P, const char *slug, const char *msg)
{
    const Token *t = &P->toks[P->pos];
    if (P->pos < P->quiet_from)
        diag_report(P->c, SEV_ERROR, slug, P->f->id, t->start, t->start + t->len, t->line, t->col, "%s", msg);
    longjmp(P->bail, 1);
}

/* Reports a syntax error at the current token. */
BHOPC_NORETURN static void fail(Parser *P, const char *expected)
{
    const Token *t = &P->toks[P->pos];
    char found[4 * 40 + 3];
    if (t->kind == T_IDENT || t->kind == T_INT || t->kind == T_FLOAT || t->kind == T_ERROR) {
        /* Control bytes, such as a NUL, are shown escaped so that the
         * message stays one readable line. */
        uint32_t n = t->len < 40 ? t->len : 40, k = 0;
        found[k++] = '`';
        for (uint32_t i = 0; i < n; i++) {
            unsigned char ch = P->f->text[t->start + i];
            if (ch < 0x20 || ch == 0x7f)
                k += (uint32_t)snprintf(found + k, sizeof found - k, "\\x%02X", ch);
            else
                found[k++] = (char)ch;
        }
        found[k++] = '`';
        found[k] = 0;
    } else {
        snprintf(found, sizeof found, "%s", tok_kind_name(t->kind));
    }
    char msg[256];
    if (expected)
        snprintf(msg, sizeof msg, "expected %s, found %s", expected, found);
    else
        snprintf(msg, sizeof msg, "unexpected %s", found);
    const char *hint = NULL;
    if (t->kind == T_LT && P->type_arg_open_hint == P->pos + 1)
        hint = "; type arguments use square brackets: write `[` instead of `<`";
    else if ((t->kind == T_GT || t->kind == T_SHR) && P->type_arg_close_hint == P->pos + 1)
        hint = "; type arguments use square brackets: write `]` to close them";
    if (hint) {
        size_t used = strlen(msg);
        snprintf(msg + used, sizeof msg - used, "%s", hint);
    }
    bail_out(P, "syntax-error", msg);
}

static void enter(Parser *P)
{
    if (++P->depth > MAX_DEPTH || stack_deep())
        bail_out(P, "nesting-too-deep", "constructs are nested too deeply");
}

static void leave(Parser *P)
{
    P->depth--;
}

/* ---- Tokens ----------------------------------------------------------- */

static TokKind peek(const Parser *P)
{
    return P->toks[P->pos].kind;
}

static TokKind peek2(const Parser *P)
{
    return P->pos + 1 < P->ntoks ? P->toks[P->pos + 1].kind : T_EOF;
}

static bool at(const Parser *P, TokKind k)
{
    return peek(P) == k;
}

static bool accept(Parser *P, TokKind k)
{
    if (!at(P, k))
        return false;
    P->pos++;
    return true;
}

static void expect(Parser *P, TokKind k)
{
    if (!accept(P, k))
        fail(P, tok_kind_name(k));
}

/* An IDENT spelled `w`: a contextual keyword in a position that gives it a
 * meaning (A.1). */
static bool at_word(const Parser *P, const char *w)
{
    const Token *t = &P->toks[P->pos];
    size_t n = strlen(w);
    return t->kind == T_IDENT && t->len == n && memcmp(P->f->text + t->start, w, n) == 0;
}

static Sym token_sym(Parser *P, uint32_t index)
{
    const Token *t = &P->toks[index];
    return intern(&P->c->names, (const char *)P->f->text + t->start, t->len);
}

static Sym ident(Parser *P)
{
    if (!at(P, T_IDENT))
        fail(P, "a name");
    return token_sym(P, P->pos++);
}

/* ---- Nodes ------------------------------------------------------------ */

/* The span start of the current token. */
static Span here(const Parser *P)
{
    const Token *t = &P->toks[P->pos];
    return (Span){ .file = P->f->id, .start = t->start, .end = t->start, .line = t->line, .col = t->col };
}

static Span span_of(const Parser *P, NodeId id)
{
    return ast_span(P->ast, id);
}

/* Adds a node spanning from `from` to the end of the last consumed token. */
static NodeId mk(Parser *P, NodeKind kind, uint16_t op, uint32_t flags,
                 uint32_t a, uint32_t b, uint32_t c, Span from)
{
    if (P->pos > 0) {
        const Token *last = &P->toks[P->pos - 1];
        uint32_t end = last->start + last->len;
        from.end = end > from.start ? end : from.start;
    }
    return ast_add(P->ast, kind, op, flags, a, b, c, from);
}

static uint32_t mark(const Parser *P)
{
    return P->scratch.len;
}

static void push(Parser *P, uint32_t x)
{
    vec_push(&P->c->arena, &P->scratch, x);
}

/* Turns the elements pushed since `m` into a list. */
static ListId finish(Parser *P, uint32_t m)
{
    ListId l = ast_add_list(P->ast, P->scratch.items + m, P->scratch.len - m);
    P->scratch.len = m;
    return l;
}

/* ---- First sets ------------------------------------------------------- */

/* Tokens that can begin a `unary` (and so `or_expr`, `bit_or`). */
static bool starts_operand(TokKind k)
{
    switch (k) {
    case T_MINUS: case T_BANG: case T_TILDE: case T_STAR: case T_SELECT: case T_SPAWN: case T_MOVE:
    case T_INT: case T_FLOAT: case T_CHAR: case T_STRING: case T_CSTRING: case T_BSTRING:
    case T_TRUE: case T_FALSE: case T_NULL: case T_IDENT: case T_SELF: case T_SELF_TYPE:
    case T_DOT: case T_LPAREN: case T_LBRACKET: case T_FN: case T_MATCH: case T_UNSAFE:
    case T_PURE: case T_HERMETIC: case T_AMP: case T_AT:
        return true;
    default:
        return false;
    }
}

static bool starts_type(TokKind k)
{
    switch (k) {
    case T_QUEST: case T_STAR: case T_LBRACKET: case T_SHARED: case T_AMP:
    case T_DYN: case T_IDENT: case T_SELF_TYPE: case T_LPAREN: case T_FN: case T_EXTERN:
    case T_PURE: case T_HERMETIC: case T_DO:
        return true;
    default:
        return false;
    }
}

static bool starts_jump(TokKind k)
{
    return k == T_RETURN || k == T_FAIL || k == T_BREAK || k == T_CONTINUE;
}

/* ---- Forward declarations --------------------------------------------- */

static NodeId parse_expr(Parser *P);
static NodeId parse_expr_from(Parser *P, NodeId pre);
static NodeId parse_or(Parser *P, NodeId pre);
static NodeId parse_range(Parser *P, NodeId pre);
static NodeId parse_binary(Parser *P, int min_prec, NodeId pre);
static NodeId parse_unary(Parser *P, NodeId pre);
static NodeId parse_index_arg(Parser *P, bool *is_type);
static NodeId parse_type(Parser *P);
static NodeId parse_element_type(Parser *P, bool named_only, bool *is_fn);
static NodeId parse_named_type(Parser *P);
static NodeId parse_stmt(Parser *P, NodeId *final);
static NodeId parse_block(Parser *P);
static NodeId parse_value_block(Parser *P, bool discard);
static ListId parse_patterns(Parser *P);
static ListId parse_fn_params(Parser *P);

/* ---- Shared pieces ---------------------------------------------------- */

static ListId parse_initializers(Parser *P)
{
    expect(P, T_LBRACE);
    uint32_t m = mark(P);
    while (!at(P, T_RBRACE)) {
        if (at(P, T_IDENT) && peek2(P) == T_EQ) {
            Span from = here(P);
            Sym name = ident(P);
            P->pos++;
            NodeId value = parse_expr(P);
            push(P, mk(P, N_NAMED_INIT, 0, 0, name, value, 0, from));
        } else {
            push(P, parse_expr(P));
        }
        if (!accept(P, T_COMMA))
            break;
    }
    expect(P, T_RBRACE);
    return finish(P, m);
}

/* `( option (, option)* )` of spawn and scope. */
static ListId parse_options(Parser *P)
{
    expect(P, T_LPAREN);
    uint32_t m = mark(P);
    do {
        Span from = here(P);
        Sym name = ident(P);
        NodeId value = accept(P, T_EQ) ? parse_expr(P) : 0;
        push(P, mk(P, N_OPTION, 0, 0, name, value, 0, from));
    } while (accept(P, T_COMMA));
    expect(P, T_RPAREN);
    return finish(P, m);
}

static NodeId parse_argument(Parser *P)
{
    if (at(P, T_MUT)) {
        Span from = here(P);
        P->pos++;
        NodeId e = parse_expr(P);
        return mk(P, N_MUT_ARG, 0, 0, e, 0, 0, from);
    }
    if (at(P, T_UNINIT)) {
        Span from = here(P);
        P->pos++;
        NodeId e = parse_expr(P);
        return mk(P, N_MUT_ARG, 0, NF_OUT, e, 0, 0, from);
    }
    if (at(P, T_DOTDOT)) {
        /* A spread: `..` and a range bound, nothing more (A.8 rule 13),
         * so `f(..a >= b)` is a syntax error, and so is a bare `..`
         * (`index_arg \ ".."`). */
        Span from = here(P);
        P->pos++;
        if (!starts_operand(peek(P)))
            fail(P, "an expression after `..`");
        NodeId hi = parse_binary(P, 1, 0);
        return mk(P, N_RANGE, 0, 0, 0, hi, 0, from);
    }
    return parse_index_arg(P, NULL);
}

/* ---- Types (A.3) ------------------------------------------------------ */

/* `[ type_arg (, type_arg)* ]` inside a type (A.8 rules 6 and 11). */
static NodeId parse_type_arg(Parser *P)
{
    switch (peek(P)) {
    case T_IDENT: case T_SELF_TYPE: case T_FN: case T_EXTERN: case T_LBRACKET: case T_DO:
    case T_AMP: case T_STAR: case T_QUEST: case T_SHARED: case T_DYN: case T_PURE: case T_HERMETIC:
        return parse_type(P);
    case T_LPAREN: {
        /* A tuple, which may be followed by `! E`, or a parenthesized
         * constant expression. */
        Span from = here(P);
        P->pos++;
        bool is_type;
        NodeId first = parse_index_arg(P, &is_type);
        if (at(P, T_COMMA)) {
            uint32_t m = mark(P);
            push(P, first);
            while (accept(P, T_COMMA))
                push(P, parse_index_arg(P, NULL));
            expect(P, T_RPAREN);
            NodeId tuple = mk(P, N_TUPLE, 0, 0, finish(P, m), 0, 0, from);
            if (accept(P, T_BANG)) {
                bool is_fn;
                NodeId err = parse_element_type(P, true, &is_fn);
                return mk(P, N_TYPE_ERROR_UNION, 0, 0, tuple, err, 0, from);
            }
            return parse_expr_from(P, tuple);
        }
        if (is_type)
            fail(P, "`,`");
        expect(P, T_RPAREN);
        /* A constant expression that goes on after the `)`: `(N) * 2`. */
        return parse_expr_from(P, mk(P, N_PAREN, 0, 0, first, 0, 0, from));
    }
    default:
        return parse_expr(P);
    }
}

static NodeId parse_type_args(Parser *P, NodeId base)
{
    expect(P, T_LBRACKET);
    uint32_t m = mark(P);
    do {
        push(P, parse_type_arg(P));
    } while (accept(P, T_COMMA));
    if (at(P, T_GT) || at(P, T_SHR))
        P->type_arg_close_hint = P->pos + 1;
    expect(P, T_RBRACKET);
    return mk(P, N_INDEX, 0, 0, base, finish(P, m), 0, span_of(P, base));
}

/* named_type: a path with type arguments, or `Self`. */
static NodeId parse_named_type(Parser *P)
{
    Span from = here(P);
    if (accept(P, T_SELF_TYPE))
        return mk(P, N_SELF_TYPE, 0, 0, 0, 0, 0, from);
    if (!at(P, T_IDENT))
        fail(P, "a type name");
    NodeId t = mk(P, N_NAME, 0, 0, ident(P), 0, 0, from);
    if (at(P, T_LBRACKET))
        t = parse_type_args(P, t);
    while (accept(P, T_DOT)) {
        Sym s = ident(P);
        t = mk(P, N_MEMBER, 0, 0, t, s, 0, from);
        if (at(P, T_LBRACKET))
            t = parse_type_args(P, t);
    }
    if (at(P, T_LT))
        P->type_arg_open_hint = P->pos + 1;
    return t;
}

static NodeId parse_fn_type(Parser *P)
{
    Span from = here(P);
    uint32_t flags = at_word(P, "once") ? (P->pos++, NF_ONCE) : accept(P, T_EXTERN) ? NF_EXTERN : accept(P, T_PURE) ? NF_PURE
                   : accept(P, T_HERMETIC) ? NF_HERMETIC : 0;
    expect(P, T_FN);
    expect(P, T_LPAREN);
    ListId params = parse_fn_params(P);
    expect(P, T_RPAREN);
    NodeId ret = starts_type(peek(P)) ? parse_type(P) : 0;
    return mk(P, N_TYPE_FN, 0, flags, params, ret, 0, from);
}

/* block_type: `do ( fn_param, ... )` (A.3), with no prefix and no result. */
static NodeId parse_block_type(Parser *P)
{
    Span from = here(P);
    expect(P, T_DO);
    expect(P, T_LPAREN);
    ListId params = parse_fn_params(P);
    expect(P, T_RPAREN);
    return mk(P, N_TYPE_BLOCK, 0, 0, params, 0, 0, from);
}

enum { PRE_OPTIONAL, PRE_PTR, PRE_PTR_CONST, PRE_ARRAY, PRE_ARRAY_MUT, PRE_SHARED, PRE_DYN,
       PRE_VIEW, PRE_VIEW_MUT, PRE_LEXICAL, PRE_LEXICAL_MUT };

/* After `[rank`: the concrete integer rank and closing bracket (3.6).
 * Keep the literal node, rather than truncating its value into Node.op. */
static NodeId parse_view_rank(Parser *P)
{
    P->pos++; /* contextual rank */
    Span from = here(P);
    if (!at(P, T_INT))
        fail(P, "an integer rank");
    uint32_t flags = (P->toks[P->pos].flags & TF_BYTE) ? NF_BYTE : 0;
    Sym value = token_sym(P, P->pos++);
    NodeId rank = mk(P, N_INT_LIT, 0, flags, value, 0, 0, from);
    expect(P, T_RBRACKET);
    return rank;
}

/* element_type: type prefixes and a base type, without `! E`. With
 * `named_only`, the base must be a named type (error_type). */
static NodeId parse_element_type(Parser *P, bool named_only, bool *is_fn)
{
    enter(P);
    *is_fn = false;
    uint32_t m = mark(P);
    /* Each prefix is pushed as (code, length expression, token index), and
     * applied from the innermost outwards once the base is known. */
    for (;;) {
        uint32_t tok = P->pos;
        uint32_t code, len = 0;
        switch (peek(P)) {
        case T_AMP:
            P->pos++;
            code = accept(P, T_MUT) ? PRE_LEXICAL_MUT : PRE_LEXICAL;
            break;
        case T_QUEST: P->pos++; code = PRE_OPTIONAL; break;
        case T_STAR: P->pos++; code = accept(P, T_CONST) ? PRE_PTR_CONST : PRE_PTR; break;
        case T_LBRACKET:
            P->pos++;
            if (at_word(P, "rank") && peek2(P) == T_INT) {
                len = parse_view_rank(P);
                code = accept(P, T_MUT) ? PRE_VIEW_MUT : PRE_VIEW;
                break;
            }
            if (!at(P, T_RBRACKET))
                len = parse_expr(P);
            expect(P, T_RBRACKET);
            code = accept(P, T_MUT) ? PRE_ARRAY_MUT : PRE_ARRAY;
            break;
        case T_SHARED: P->pos++; code = PRE_SHARED; break;
        case T_DYN: P->pos++; code = PRE_DYN; break;
        default: goto base;
        }
        push(P, code);
        push(P, len);
        push(P, tok);
    }
base:;
    NodeId t;
    if (!named_only && at_word(P, "once") && peek2(P) == T_FN) {
        t = parse_fn_type(P);
        *is_fn = true;
    } else switch (peek(P)) {
    case T_IDENT: case T_SELF_TYPE:
        t = parse_named_type(P);
        break;
    case T_LPAREN:
        if (!named_only) {
            /* A tuple type has at least two elements; there are no
             * parenthesized types. */
            Span from = here(P);
            P->pos++;
            uint32_t em = mark(P);
            push(P, parse_type(P));
            if (!at(P, T_COMMA))
                fail(P, "`,`");
            while (accept(P, T_COMMA))
                push(P, parse_type(P));
            expect(P, T_RPAREN);
            t = mk(P, N_TUPLE, 0, 0, finish(P, em), 0, 0, from);
            break;
        }
        fail(P, "a type name");
    case T_FN: case T_EXTERN: case T_PURE: case T_HERMETIC:
        if (!named_only) {
            t = parse_fn_type(P);
            *is_fn = true;
            break;
        }
        fail(P, "a type name");
    default:
        fail(P, named_only ? "a type name" : "a type");
    }
    while (P->scratch.len > m) {
        uint32_t tok = P->scratch.items[P->scratch.len - 1];
        uint32_t len = P->scratch.items[P->scratch.len - 2];
        uint32_t code = P->scratch.items[P->scratch.len - 3];
        P->scratch.len -= 3;
        const Token *tk = &P->toks[tok];
        Span from = { .file = P->f->id, .start = tk->start, .line = tk->line, .col = tk->col };
        switch (code) {
        case PRE_OPTIONAL: t = mk(P, N_TYPE_OPTIONAL, 0, 0, t, 0, 0, from); break;
        case PRE_PTR: t = mk(P, N_UNARY, UOP_DEREF, 0, t, 0, 0, from); break;
        case PRE_PTR_CONST: t = mk(P, N_TYPE_PTR_CONST, 0, 0, t, 0, 0, from); break;
        case PRE_ARRAY: t = mk(P, N_TYPE_ARRAY, 0, 0, len, t, 0, from); break;
        case PRE_ARRAY_MUT: t = mk(P, N_TYPE_ARRAY, 0, NF_MUT, len, t, 0, from); break;
        case PRE_SHARED: t = mk(P, N_TYPE_SHARED, 0, 0, t, 0, 0, from); break;
        case PRE_DYN: t = mk(P, N_TYPE_DYN, 0, 0, t, 0, 0, from); break;
        case PRE_LEXICAL: t = mk(P, N_TYPE_LEXICAL, 0, 0, t, 0, 0, from); break;
        case PRE_LEXICAL_MUT: t = mk(P, N_TYPE_LEXICAL, 0, NF_MUT, t, 0, 0, from); break;
        case PRE_VIEW: t = mk(P, N_TYPE_VIEW, 0, 0, t, len, 0, from); break;
        default: t = mk(P, N_TYPE_VIEW, 0, NF_MUT, t, len, 0, from); break;
        }
    }
    leave(P);
    return t;
}

/* type: `! E` binds more loosely than the prefixes, and a function type's
 * return type absorbs a following `!` (A.3). A block type stands alone. */
static NodeId parse_type(Parser *P)
{
    if (at(P, T_DO))
        return parse_block_type(P);
    Span from = here(P);
    bool is_fn;
    NodeId t = parse_element_type(P, false, &is_fn);
    if (!is_fn && accept(P, T_BANG)) {
        NodeId err = parse_element_type(P, true, &is_fn);
        t = mk(P, N_TYPE_ERROR_UNION, 0, 0, t, err, 0, from);
    }
    return t;
}

/* ---- Expressions (A.5) ------------------------------------------------ */

enum FnMode { FN_OPERAND, FN_EXPR, FN_INDEX_ARG };
enum FnForm { FORM_LITERAL, FORM_ARROW, FORM_TYPE };

/* Everything that begins with `fn` in an expression: a literal with a block
 * body, `fn(x) => e` (only where a whole `expr` may stand), or, among index
 * arguments, a function type. They share their start up to the `)`. */
static NodeId parse_fn(Parser *P, enum FnMode mode, enum FnForm *form)
{
    Span from = here(P);
    /* `pure fn` and `hermetic fn` literals (5.11), and function types
     * among index arguments. */
    uint32_t pf = accept(P, T_PURE) ? NF_PURE : accept(P, T_HERMETIC) ? NF_HERMETIC : 0;
    expect(P, T_FN);
    expect(P, T_LPAREN);
    ListId params = parse_fn_params(P);
    expect(P, T_RPAREN);
    if (mode != FN_OPERAND && accept(P, T_FAT_ARROW)) {
        NodeId body = parse_expr(P);
        *form = FORM_ARROW;
        return mk(P, N_FN_LIT, 0, NF_ARROW | pf, params, 0, body, from);
    }
    NodeId ret = starts_type(peek(P)) ? parse_type(P) : 0;
    if (at(P, T_LBRACE)) {
        NodeId body = parse_block(P);
        *form = FORM_LITERAL;
        return mk(P, N_FN_LIT, 0, pf, params, ret, body, from);
    }
    if (mode != FN_INDEX_ARG)
        fail(P, "`{`");
    *form = FORM_TYPE;
    return mk(P, N_TYPE_FN, 0, pf, params, ret, 0, from);
}

/* `( index_arg )` or a tuple `( index_arg , index_arg ... )`. */
static NodeId parse_paren(Parser *P)
{
    Span from = here(P);
    expect(P, T_LPAREN);
    bool is_type;
    NodeId first = parse_index_arg(P, &is_type);
    if (at(P, T_COMMA)) {
        uint32_t m = mark(P);
        push(P, first);
        while (accept(P, T_COMMA))
            push(P, parse_index_arg(P, NULL));
        expect(P, T_RPAREN);
        return mk(P, N_TUPLE, 0, 0, finish(P, m), 0, 0, from);
    }
    if (is_type)
        fail(P, "`,`");
    expect(P, T_RPAREN);
    return mk(P, N_PAREN, 0, 0, first, 0, 0, from);
}

/* `[N]T{ ... }` or `[N]{ ... }`, or among index arguments also the types `[N]T`,
 * `[]T` and `[]mut T`. */
static NodeId parse_bracket(Parser *P, bool allow_type, bool *is_type)
{
    Span from = here(P);
    expect(P, T_LBRACKET);
    bool is_fn;
    if (allow_type && at_word(P, "rank") && peek2(P) == T_INT) {
        uint32_t rank = parse_view_rank(P);
        uint32_t flags = accept(P, T_MUT) ? NF_MUT : 0;
        NodeId elem = parse_element_type(P, false, &is_fn);
        *is_type = true;
        return mk(P, N_TYPE_VIEW, 0, flags, elem, rank, 0, from);
    }
    NodeId len = at(P, T_RBRACKET) ? 0 : parse_expr(P);
    expect(P, T_RBRACKET);
    if (len && at(P, T_LBRACE)) {
        /* `[N]{ ... }`: the element type is inferred (5.8). */
        ListId inits = parse_initializers(P);
        *is_type = false;
        return mk(P, N_ARRAY_LIT, 0, 0, len, 0, inits, from);
    }
    if (allow_type && accept(P, T_MUT)) {
        NodeId elem = parse_element_type(P, false, &is_fn);
        *is_type = true;
        return mk(P, N_TYPE_ARRAY, 0, NF_MUT, len, elem, 0, from);
    }
    NodeId elem = parse_element_type(P, false, &is_fn);
    if (at(P, T_LBRACE)) {
        ListId inits = parse_initializers(P);
        *is_type = false;
        return mk(P, N_ARRAY_LIT, 0, 0, len, elem, inits, from);
    }
    if (!allow_type)
        fail(P, "`{`");
    *is_type = true;
    return mk(P, N_TYPE_ARRAY, 0, 0, len, elem, 0, from);
}

static NodeId parse_literal(Parser *P, NodeKind kind, uint16_t op, uint32_t flags)
{
    Span from = here(P);
    Sym s = token_sym(P, P->pos++);
    return mk(P, kind, op, flags, s, 0, 0, from);
}

static NodeId parse_match(Parser *P, bool is_stmt);

static NodeId parse_primary(Parser *P)
{
    Span from = here(P);
    const Token *t = &P->toks[P->pos];
    switch ((TokKind)t->kind) {
    case T_SELECT: {
        P->pos++;
        expect(P, T_LPAREN);
        expect(P, T_MUT);
        NodeId set = parse_expr(P);
        bool timed = accept(P, T_COMMA);
        uint32_t m = mark(P);
        if (timed)
            push(P, parse_expr(P));
        expect(P, T_RPAREN);
        ListId args = finish(P, m);
        const char *name = timed ? "wait_for_event" : "wait_event";
        Sym member = intern(&P->c->names, name, strlen(name));
        NodeId fn = mk(P, N_MEMBER, 0, 0, set, member, 0, from);
        return mk(P, N_CALL, 0, NF_SELECT_EXPR, fn, args, 0, from);
    }
    case T_AT: {
        P->pos++;
        Sym name = ident(P);
        expect(P, T_LPAREN);
        uint32_t m = mark(P);
        if (!at(P, T_RPAREN)) {
            do { push(P, parse_argument(P)); } while (accept(P, T_COMMA));
        }
        ListId args = finish(P, m);
        expect(P, T_RPAREN);
        return mk(P, N_EMBED, 0, 0, name, args, 0, from);
    }
    case T_INT: return parse_literal(P, N_INT_LIT, 0, (t->flags & TF_BYTE) ? NF_BYTE : 0);
    case T_FLOAT: return parse_literal(P, N_FLOAT_LIT, 0, 0);
    case T_CHAR: return parse_literal(P, N_CHAR_LIT, 0, 0);
    case T_STRING: return parse_literal(P, N_STRING_LIT, SK_PLAIN, (t->flags & TF_RAW) ? NF_RAW : 0);
    case T_CSTRING: return parse_literal(P, N_STRING_LIT, SK_C, 0);
    case T_BSTRING: return parse_literal(P, N_STRING_LIT, SK_BYTES, 0);
    case T_TRUE: P->pos++; return mk(P, N_BOOL_LIT, 1, 0, 0, 0, 0, from);
    case T_FALSE: P->pos++; return mk(P, N_BOOL_LIT, 0, 0, 0, 0, 0, from);
    case T_NULL: P->pos++; return mk(P, N_NULL_LIT, 0, 0, 0, 0, 0, from);
    case T_IDENT: return mk(P, N_NAME, 0, 0, ident(P), 0, 0, from);
    case T_SELF: P->pos++; return mk(P, N_SELF_VALUE, 0, 0, 0, 0, 0, from);
    case T_SELF_TYPE: P->pos++; return mk(P, N_SELF_TYPE, 0, 0, 0, 0, 0, from);
    case T_DOT:
        P->pos++;
        if (at(P, T_IDENT))
            return mk(P, N_DOT_NAME, 0, 0, ident(P), 0, 0, from);
        if (at(P, T_LBRACE)) {
            ListId inits = parse_initializers(P);
            return mk(P, N_DOT_LIT, 0, 0, inits, 0, 0, from);
        }
        fail(P, "a name or `{`");
    case T_LPAREN:
        return parse_paren(P);
    case T_LBRACKET: {
        bool is_type;
        return parse_bracket(P, false, &is_type);
    }
    case T_PURE: case T_HERMETIC:
        /* fallthrough */
    case T_FN: {
        enum FnForm form;
        return parse_fn(P, FN_OPERAND, &form);
    }
    case T_MATCH:
        return parse_match(P, false);
    case T_UNSAFE: {
        P->pos++;
        NodeId block = parse_value_block(P, false);
        return mk(P, N_UNSAFE_EXPR, 0, 0, block, 0, 0, from);
    }
    default:
        fail(P, "an expression");
    }
}

/* The postfix operations after a primary. A `?.` or `?[` makes the whole
 * postfix expression an optional chain (5.5): its links are UNWRAP nodes
 * flagged CHAIN, and the expression is wrapped in one CHAIN node, so that
 * `a?.b?.c` is one chain and parentheses end one (`(a?.b).c`). */
static NodeId parse_postfix(Parser *P, NodeId e)
{
    Span from = span_of(P, e);
    bool chained = false;
    for (;;) {
        switch (peek(P)) {
        case T_DOT: case T_QUEST_DOT:
            if (at(P, T_QUEST_DOT)) {
                e = mk(P, N_UNWRAP, 0, NF_CHAIN, e, 0, 0, from);
                chained = true;
            }
            P->pos++;
            if (at(P, T_IDENT)) {
                Sym s = ident(P);
                e = mk(P, N_MEMBER, 0, 0, e, s, 0, from);
            } else if (at(P, T_INT)) {
                Sym s = token_sym(P, P->pos++);
                e = mk(P, N_TUPLE_INDEX, 0, 0, e, s, 0, from);
            } else {
                fail(P, "a field name or tuple index");
            }
            break;
        case T_QUEST:
            /* `?[` begins a chain; any other `?` here is the removed
             * postfix propagation (A.8 rule 14). */
            if (peek2(P) != T_LBRACKET) {
                /* At the token after `?`, where the grammar rejects. */
                P->pos++;
                bail_out(P, "postfix-question", "there is no postfix `?`; propagate an error with `try` before "
                         "the expression (`try f()`), or chain an optional with `?.` or `?[`");
            }
            P->pos++;
            e = mk(P, N_UNWRAP, 0, NF_CHAIN, e, 0, 0, from);
            chained = true;
            break;
        case T_BANG:
            /* Not after a parenthesized tuple, which is never optional:
             * so `(A, B) ! E` is an error union in a type argument (A.8
             * rule 14). */
            if (ast_node(P->ast, e)->kind == N_TUPLE)
                fail(P, "an operation on the tuple other than `!` (a tuple is never optional)");
            P->pos++;
            e = mk(P, N_UNWRAP, 0, 0, e, 0, 0, from);
            break;
        case T_LPAREN: {
            P->pos++;
            uint32_t m = mark(P);
            while (!at(P, T_RPAREN)) {
                push(P, parse_argument(P));
                if (!accept(P, T_COMMA))
                    break;
            }
            expect(P, T_RPAREN);
            ListId args = finish(P, m);
            NodeId blk = 0;
            if (at(P, T_DO)) {
                /* A block argument (A.8 rule 15): `do`, its parameters,
                 * always in parentheses, and a block. */
                Span bfrom = here(P);
                P->pos++;
                expect(P, T_LPAREN);
                ListId params = parse_fn_params(P);
                expect(P, T_RPAREN);
                NodeId body = parse_block(P);
                blk = mk(P, N_BLOCK_ARG, 0, 0, params, body, 0, bfrom);
            }
            e = mk(P, N_CALL, 0, 0, e, args, blk, from);
            break;
        }
        case T_LBRACKET: {
            P->pos++;
            uint32_t m = mark(P);
            do {
                push(P, parse_index_arg(P, NULL));
            } while (accept(P, T_COMMA));
            expect(P, T_RBRACKET);
            e = mk(P, N_INDEX, 0, 0, e, finish(P, m), 0, from);
            break;
        }
        case T_LBRACE: {
            ListId inits = parse_initializers(P);
            e = mk(P, N_COMPOSITE, 0, 0, e, inits, 0, from);
            break;
        }
        default:
            return chained ? mk(P, N_CHAIN, 0, 0, e, 0, 0, from) : e;
        }
    }
}

/* `pre`, when not 0, is an already parsed primary that begins the
 * expression; it lets a caller that had to look inside parentheses to
 * decide between a type and an expression continue with the expression. */
static NodeId parse_unary(Parser *P, NodeId pre)
{
    if (pre)
        return parse_postfix(P, pre);
    Span from = here(P);
    UnaryOp op;
    switch (peek(P)) {
    case T_MINUS: op = UOP_NEG; break;
    case T_BANG: op = UOP_NOT; break;
    case T_TILDE: op = UOP_BITNOT; break;
    case T_STAR: op = UOP_DEREF; break;
    case T_AMP: P->pos++; op = accept(P, T_MUT) ? UOP_LEXICAL_MUT : UOP_LEXICAL_REF; goto operand;
    case T_MOVE: op = UOP_MOVE; break;
    case T_SPAWN: {
        /* `spawn (` always begins options (A.8 rule 3). */
        P->pos++;
        ListId opts = 0;
        uint32_t flags = 0;
        if (at(P, T_LPAREN)) {
            opts = parse_options(P);
            flags = NF_HAS_OPTIONS;
            if (at(P, T_LPAREN))
                fail(P, "the spawned call");
        }
        enter(P);
        NodeId e = parse_unary(P, 0);
        leave(P);
        return mk(P, N_SPAWN, 0, flags, opts, e, 0, from);
    }
    default:
        return parse_postfix(P, parse_primary(P));
    }
    P->pos++;
operand:
    enter(P);
    NodeId e = parse_unary(P, 0);
    leave(P);
    return mk(P, N_UNARY, (uint16_t)op, 0, e, 0, 0, from);
}

static NodeId parse_cast(Parser *P, NodeId pre)
{
    Span from = pre ? span_of(P, pre) : here(P);
    NodeId e = parse_unary(P, pre);
    while (accept(P, T_AS)) {
        NodeId t = parse_named_type(P);
        e = mk(P, N_CAST, 0, 0, e, t, 0, from);
    }
    return e;
}

/* Precedence of the left-associative binary operators from `|` (lowest) to
 * `*` (highest), levels 9 to 4 of 5.2; 0 for other tokens. */
static int binary_prec(TokKind k, BinaryOp *op)
{
    switch (k) {
    case T_PIPE: *op = BOP_BIT_OR; return 1;
    case T_CARET: *op = BOP_BIT_XOR; return 2;
    case T_AMP: *op = BOP_BIT_AND; return 3;
    case T_SHL: *op = BOP_SHL; return 4;
    case T_SHR: *op = BOP_SHR; return 4;
    case T_PLUS: *op = BOP_ADD; return 5;
    case T_MINUS: *op = BOP_SUB; return 5;
    case T_PLUS_PCT: *op = BOP_ADD_WRAP; return 5;
    case T_MINUS_PCT: *op = BOP_SUB_WRAP; return 5;
    case T_STAR: *op = BOP_MUL; return 6;
    case T_SLASH: *op = BOP_DIV; return 6;
    case T_PERCENT: *op = BOP_REM; return 6;
    case T_STAR_PCT: *op = BOP_MUL_WRAP; return 6;
    default: return 0;
    }
}

static NodeId parse_binary(Parser *P, int min_prec, NodeId pre)
{
    Span from = pre ? span_of(P, pre) : here(P);
    NodeId lhs = parse_cast(P, pre);
    for (;;) {
        BinaryOp op;
        int prec = binary_prec(peek(P), &op);
        if (prec == 0 || prec < min_prec)
            return lhs;
        P->pos++;
        NodeId rhs = parse_binary(P, prec + 1, 0);
        lhs = mk(P, N_BINARY, (uint16_t)op, 0, lhs, rhs, 0, from);
    }
}

/* range: ranges do not chain, and either bound may be omitted. */
static NodeId parse_range(Parser *P, NodeId pre)
{
    Span from = pre ? span_of(P, pre) : here(P);
    NodeId lo = 0;
    if (pre || !(at(P, T_DOTDOT) || at(P, T_DOTDOT_EQ))) {
        lo = parse_binary(P, 1, pre);
        if (!at(P, T_DOTDOT) && !at(P, T_DOTDOT_EQ))
            return lo;
    }
    uint32_t flags = at(P, T_DOTDOT_EQ) ? NF_INCLUSIVE : 0;
    P->pos++;
    NodeId hi = starts_operand(peek(P)) ? parse_binary(P, 1, 0) : 0;
    return mk(P, N_RANGE, 0, flags, lo, hi, 0, from);
}

/* comparison: comparisons do not chain. */
static NodeId parse_comparison(Parser *P, NodeId pre)
{
    Span from = pre ? span_of(P, pre) : here(P);
    NodeId lhs = parse_range(P, pre);
    BinaryOp op;
    switch (peek(P)) {
    case T_EQ_EQ: op = BOP_EQ; break;
    case T_BANG_EQ: op = BOP_NE; break;
    case T_LT: op = BOP_LT; break;
    case T_LT_EQ: op = BOP_LE; break;
    case T_GT: op = BOP_GT; break;
    case T_GT_EQ: op = BOP_GE; break;
    case T_DOT_EQ_EQ: op = BOP_LANE_EQ; break;
    case T_DOT_BANG_EQ: op = BOP_LANE_NE; break;
    case T_DOT_LT: op = BOP_LANE_LT; break;
    case T_DOT_LT_EQ: op = BOP_LANE_LE; break;
    case T_DOT_GT: op = BOP_LANE_GT; break;
    case T_DOT_GT_EQ: op = BOP_LANE_GE; break;
    case T_IS: {
        /* `range "is" "not"? variant_ref` (A.5): the variant reference
         * is a pattern without a payload, `.V` or `E.V`. */
        P->pos++;
        uint16_t neg = accept(P, T_NOT) ? 1 : 0;
        Span vf = here(P);
        NodeId pat;
        if (accept(P, T_DOT)) {
            Sym name = ident(P);
            pat = mk(P, N_PAT_DOT, 0, 0, name, 0, 0, vf);
        } else {
            uint32_t m = mark(P);
            push(P, ident(P));
            expect(P, T_DOT);
            push(P, ident(P));
            while (accept(P, T_DOT))
                push(P, ident(P));
            pat = mk(P, N_PAT_PATH, 0, 0, finish(P, m), 0, 0, vf);
        }
        return mk(P, N_IS, neg, 0, lhs, pat, 0, from);
    }
    default: return lhs;
    }
    P->pos++;
    NodeId rhs = parse_range(P, 0);
    return mk(P, N_BINARY, (uint16_t)op, 0, lhs, rhs, 0, from);
}

static NodeId parse_and(Parser *P, NodeId pre)
{
    Span from = pre ? span_of(P, pre) : here(P);
    NodeId lhs = parse_comparison(P, pre);
    while (accept(P, T_AMP_AMP)) {
        NodeId rhs = parse_comparison(P, 0);
        lhs = mk(P, N_BINARY, BOP_AND, 0, lhs, rhs, 0, from);
    }
    return lhs;
}

static NodeId parse_or(Parser *P, NodeId pre)
{
    Span from = pre ? span_of(P, pre) : here(P);
    NodeId lhs = parse_and(P, pre);
    while (accept(P, T_PIPE_PIPE)) {
        NodeId rhs = parse_and(P, 0);
        lhs = mk(P, N_BINARY, BOP_OR, 0, lhs, rhs, 0, from);
    }
    return lhs;
}

/* jump: `return`, `fail`, `break`, `continue` as an operand of `??` or
 * `catch`, or as the value of a match arm. The operand of `return` or
 * `fail` is a whole expression, as in a statement, so it extends over a
 * following `??` or `catch` (9.4). */
static NodeId parse_jump(Parser *P)
{
    Span from = here(P);
    switch (peek(P)) {
    case T_RETURN: {
        P->pos++;
        /* An expression can also begin with `try`, `if` or a range that has
         * no low bound. */
        bool value = starts_operand(peek(P)) || at(P, T_TRY) || at(P, T_IF) || at(P, T_DOTDOT)
                     || at(P, T_DOTDOT_EQ);
        NodeId v = value ? parse_expr(P) : 0;
        return mk(P, N_RETURN, 0, 0, v, 0, 0, from);
    }
    case T_FAIL: {
        P->pos++;
        NodeId v = parse_expr(P);
        return mk(P, N_FAIL, 0, 0, v, 0, 0, from);
    }
    default: {
        NodeKind kind = at(P, T_BREAK) ? N_BREAK : N_CONTINUE;
        P->pos++;
        Sym label = at(P, T_IDENT) ? ident(P) : 0;
        return mk(P, kind, 0, 0, label, 0, 0, from);
    }
    }
}

/* coalesce: `??` and `catch` are right-associative. A chain is not
 * nesting (diagnostics.md, nesting-too-deep): its operands are read in a
 * loop, and the right-nested tree is built from its end. */
typedef struct CoalOp {
    uint16_t kind;              /* N_COALESCE or N_CATCH */
    NodeId lhs, bind;
    Span from;
} CoalOp;

static NodeId parse_coalesce(Parser *P, NodeId pre)
{
    Vec(CoalOp) ops = { 0 };
    Span from = pre ? span_of(P, pre) : here(P);
    NodeId last;
    for (;;) {
        NodeId lhs = parse_or(P, pre);
        pre = 0;
        if (accept(P, T_QUEST_QUEST)) {
            vec_push(&P->c->arena, &ops, ((CoalOp){ N_COALESCE, lhs, 0, from }));
            if (starts_jump(peek(P))) {
                last = parse_jump(P);
                break;
            }
            from = here(P);
            continue;
        }
        if (accept(P, T_CATCH)) {
            /* `catch (` always binds the error (A.8 rule 2). */
            NodeId bind = 0;
            if (accept(P, T_LPAREN)) {
                Span bs = here(P);
                bind = mk(P, N_BIND_NAME, 0, 0, ident(P), 0, 0, bs);
                expect(P, T_RPAREN);
            }
            vec_push(&P->c->arena, &ops, ((CoalOp){ N_CATCH, lhs, bind, from }));
            if (at(P, T_LBRACE) || starts_jump(peek(P))) {
                enter(P);
                last = at(P, T_LBRACE) ? parse_block(P) : parse_jump(P);
                leave(P);
                break;
            }
            /* An `if` expression, whose branches may be jumps (5.12, 9.4). */
            if (at(P, T_IF)) {
                last = parse_expr(P);
                break;
            }
            from = here(P);
            continue;
        }
        last = lhs;
        break;
    }
    while (ops.len) {
        CoalOp op = ops.items[--ops.len];
        last = op.kind == N_COALESCE ? mk(P, N_COALESCE, 0, 0, op.lhs, last, 0, op.from)
                                     : mk(P, N_CATCH, 0, 0, op.lhs, op.bind, last, op.from);
    }
    return last;
}

/* branch: an expression, or a jump of type `never` (5.12). The operand
 * of a `return` or `fail` in the first branch ends at `else`, which no
 * expression continues over. */
static NodeId parse_branch(Parser *P)
{
    return starts_jump(peek(P)) ? parse_jump(P) : parse_expr(P);
}

/* `if (c) a else b`; the `else` branch extends as far right as possible,
 * and the first branch cannot begin with `{` (A.8 rule 10). */
/* The rest of an `if` expression after `if (cond)`. An `else if` chain is
 * read in a loop into a flat list of arms, so that its length is not
 * limited by the nesting limit. */
/* A branch of an `if` expression written as a block (5.12). */
static void if_block_branch(Parser *P)
{
    if (at(P, T_LBRACE))
        bail_out(P, "syntax-error", "expected an expression, found `{`: the branches of an `if` "
                 "expression are expressions, not blocks (5.12); for statements, write an `if` "
                 "statement, `match (c) { true => { ...; a }, false => b }`, or a function");
}

static NodeId parse_if_expr_rest(Parser *P, Span from, NodeId cond)
{
    Span first = from;
    uint32_t m = mark(P);
    for (;;) {
        if_block_branch(P);
        NodeId then = parse_branch(P);
        push(P, mk(P, N_IF_ARM, 0, 0, cond, then, 0, from));
        expect(P, T_ELSE);
        if (!at(P, T_IF))
            break;
        from = here(P);
        P->pos++;
        expect(P, T_LPAREN);
        cond = parse_expr(P);
        expect(P, T_RPAREN);
    }
    if_block_branch(P);
    NodeId els = parse_branch(P);
    ListId arms = finish(P, m);
    return mk(P, N_IF_EXPR, 0, 0, arms, els, 0, first);
}

static NodeId parse_expr_from(Parser *P, NodeId pre)
{
    enter(P);
    NodeId e;
    if (pre) {
        e = parse_coalesce(P, pre);
    } else {
        switch (peek(P)) {
        case T_TRY: {
            /* `try` covers the whole expression to its right (9.3). */
            Span from = here(P);
            P->pos++;
            NodeId x = parse_expr(P);
            e = mk(P, N_TRY, 0, 0, x, 0, 0, from);
            break;
        }
        case T_IF: {
            Span from = here(P);
            P->pos++;
            expect(P, T_LPAREN);
            NodeId cond = parse_expr(P);
            expect(P, T_RPAREN);
            e = parse_if_expr_rest(P, from, cond);
            break;
        }
        case T_PURE: case T_HERMETIC:
            if (peek2(P) != T_FN) {
                e = parse_coalesce(P, 0);
                break;
            }
            /* fallthrough */
        case T_FN: {
            enum FnForm form;
            e = parse_fn(P, FN_EXPR, &form);
            if (form != FORM_ARROW)
                e = parse_coalesce(P, e);
            break;
        }
        default:
            e = parse_coalesce(P, 0);
            break;
        }
    }
    leave(P);
    return e;
}

static NodeId parse_expr(Parser *P)
{
    return parse_expr_from(P, 0);
}

/* index_arg: an expression, or a form that can only be a type (A.7). */
static NodeId parse_index_arg(Parser *P, bool *is_type)
{
    bool dummy;
    if (!is_type)
        is_type = &dummy;
    *is_type = false;
    if (at_word(P, "once") && peek2(P) == T_FN) {
        *is_type = true;
        return parse_fn_type(P);
    }
    switch (peek(P)) {
    case T_STAR:
        if (peek2(P) != T_CONST)
            return parse_expr(P);
        /* fallthrough */
    case T_QUEST: case T_SHARED: case T_DYN: {
        bool is_fn;
        *is_type = true;
        return parse_element_type(P, false, &is_fn);
    }
    case T_EXTERN:
        *is_type = true;
        return parse_fn_type(P);
    case T_PURE: case T_HERMETIC:
        if (peek2(P) != T_FN) {
            *is_type = true;
            return parse_fn_type(P);
        }
        /* fallthrough */
    case T_FN: {
        enum FnForm form;
        NodeId e = parse_fn(P, FN_INDEX_ARG, &form);
        if (form == FORM_TYPE) {
            *is_type = true;
            return e;
        }
        return form == FORM_ARROW ? e : parse_expr_from(P, e);
    }
    case T_LBRACKET: {
        NodeId e = parse_bracket(P, true, is_type);
        return *is_type ? e : parse_expr_from(P, e);
    }
    default:
        return parse_expr(P);
    }
}

/* fn_param, shared by function types and literals (A.7). */
static ListId parse_fn_params(Parser *P)
{
    uint32_t m = mark(P);
    if (!at(P, T_RPAREN)) {
        do {
            Span from = here(P);
            Sym name = 0;
            if (at(P, T_IDENT) && peek2(P) == T_COLON) {
                name = ident(P);
                P->pos++;
            }
            uint32_t flags = accept(P, T_MUT) ? NF_MUT : accept(P, T_MOVE) ? NF_MOVE : accept(P, T_UNINIT) ? NF_OUT : 0;
            NodeId type = parse_type(P);
            push(P, mk(P, N_FN_PARAM, 0, flags, name, type, 0, from));
        } while (accept(P, T_COMMA));
    }
    return finish(P, m);
}

/* ---- Patterns (A.6) --------------------------------------------------- */

static NodeId parse_literal_pattern(Parser *P)
{
    Span from = here(P);
    switch (peek(P)) {
    case T_INT: case T_FLOAT: case T_CHAR: case T_STRING: case T_TRUE: case T_FALSE:
        return parse_primary(P);
    case T_MINUS: {
        P->pos++;
        if (!at(P, T_INT) && !at(P, T_FLOAT))
            fail(P, "a numeric literal");
        NodeId lit = parse_primary(P);
        return mk(P, N_UNARY, UOP_NEG, 0, lit, 0, 0, from);
    }
    default:
        fail(P, "a literal");
    }
}

static NodeId parse_pattern(Parser *P);

/* `( pattern )` after a pattern path (A.6): the sub-pattern of a variant's
 * payload, or of `ok`, `err`. */
static NodeId parse_sub_pattern(Parser *P, uint32_t *flags)
{
    if (!accept(P, T_LPAREN))
        return 0;
    NodeId sub = parse_pattern(P);
    expect(P, T_RPAREN);
    *flags |= NF_HAS_BINDING;
    return sub;
}

static NodeId parse_pattern(Parser *P)
{
    enter(P);
    Span from = here(P);
    NodeId p;
    uint32_t flags = 0;
    switch (peek(P)) {
    case T_IDENT: {
        uint32_t m = mark(P);
        push(P, ident(P));
        while (accept(P, T_DOT))
            push(P, ident(P));
        ListId path = finish(P, m);
        NodeId sub = parse_sub_pattern(P, &flags);
        p = mk(P, N_PAT_PATH, 0, flags, path, sub, 0, from);
        break;
    }
    case T_DOT: {
        P->pos++;
        Sym name = ident(P);
        NodeId sub = parse_sub_pattern(P, &flags);
        p = mk(P, N_PAT_DOT, 0, flags, name, sub, 0, from);
        break;
    }
    case T_NULL:
        P->pos++;
        p = mk(P, N_PAT_NULL, 0, 0, 0, 0, 0, from);
        break;
    case T_LPAREN: {
        P->pos++;
        uint32_t m = mark(P);
        push(P, parse_pattern(P));
        if (!at(P, T_COMMA))
            fail(P, "`,`");
        while (accept(P, T_COMMA))
            push(P, parse_pattern(P));
        expect(P, T_RPAREN);
        p = mk(P, N_PAT_TUPLE, 0, 0, finish(P, m), 0, 0, from);
        break;
    }
    case T_INT: case T_FLOAT: case T_CHAR: case T_STRING: case T_TRUE: case T_FALSE:
    case T_MINUS: {
        NodeId lo = parse_literal_pattern(P);
        if (accept(P, T_DOTDOT_EQ)) {
            NodeId hi = parse_literal_pattern(P);
            p = mk(P, N_PAT_RANGE, 0, 0, lo, hi, 0, from);
        } else {
            p = mk(P, N_PAT_LIT, 0, 0, lo, 0, 0, from);
        }
        break;
    }
    default:
        fail(P, "a pattern");
    }
    leave(P);
    return p;
}

static ListId parse_patterns(Parser *P)
{
    uint32_t m = mark(P);
    do {
        push(P, parse_pattern(P));
    } while (accept(P, T_COMMA));
    return finish(P, m);
}

static NodeId parse_guard(Parser *P)
{
    if (!accept(P, T_IF))
        return 0;
    expect(P, T_LPAREN);
    NodeId g = parse_expr(P);
    expect(P, T_RPAREN);
    return g;
}

/* The body of a `match` or `select` arm (6.6, 11.5), after its `=>`: an
 * expression, a jump without its `;`, or a block that may end in an
 * expression. In a `match` statement and a `select` (`is_stmt`) no arm
 * gives a value: an expression body, and the expression a block body ends
 * in, is an expression statement without its `;`, and is stored as one,
 * so that the rules of 6.9 apply to it where they apply to any other.
 * Returns whether the arm list goes on: a comma follows every body, and
 * may be left out after a block body and after the last arm. */
static bool parse_arm_body(Parser *P, bool is_stmt, NodeId *body)
{
    bool block = at(P, T_LBRACE);
    if (block) {
        *body = parse_value_block(P, is_stmt);
    } else if (starts_jump(peek(P))) {
        *body = parse_jump(P);
    } else {
        Span from = here(P);
        NodeId e = parse_expr(P);
        *body = is_stmt ? mk(P, N_EXPR_STMT, 0, 0, e, 0, 0, from) : e;
    }
    if (accept(P, T_COMMA) || block)
        return true;
    if (!at(P, T_RBRACE))
        fail(P, "`,`");
    return false;
}

/* A `match` statement and a `match` expression are written the same way
 * (6.6, 5.12). */
static NodeId parse_match(Parser *P, bool is_stmt)
{
    Span from = here(P);
    expect(P, T_MATCH);
    expect(P, T_LPAREN);
    uint32_t flags = accept(P, T_MUT) ? NF_MUT : 0;
    NodeId scrutinee = parse_expr(P);
    expect(P, T_RPAREN);
    expect(P, T_LBRACE);
    uint32_t m = mark(P);
    while (!at(P, T_RBRACE)) {
        Span arm_from = here(P);
        ListId pats = parse_patterns(P);
        NodeId guard = parse_guard(P);
        expect(P, T_FAT_ARROW);
        NodeId body;
        bool more = parse_arm_body(P, is_stmt, &body);
        push(P, mk(P, N_MATCH_ARM, 0, 0, pats, guard, body, arm_from));
        if (!more)
            break;
    }
    expect(P, T_RBRACE);
    return mk(P, is_stmt ? N_MATCH_STMT : N_MATCH_EXPR, 0, flags, scrutinee, finish(P, m), 0, from);
}

/* ---- Statements (A.4) ------------------------------------------------- */

static NodeId parse_block(Parser *P)
{
    Span from = here(P);
    expect(P, T_LBRACE);
    uint32_t m = mark(P);
    while (!at(P, T_RBRACE))
        push(P, parse_stmt(P, NULL));
    P->pos++;
    return mk(P, N_BLOCK, 0, 0, finish(P, m), 0, 0, from);
}

/* The block of an `unsafe` expression or of a `match` or `select` arm,
 * which may end in an expression. With `discard` that expression is the
 * block's last statement, an expression statement without its `;` (6.6). */
static NodeId parse_value_block(Parser *P, bool discard)
{
    Span from = here(P);
    expect(P, T_LBRACE);
    uint32_t m = mark(P);
    NodeId final = 0;
    while (!at(P, T_RBRACE)) {
        Span sf = here(P);
        NodeId s = parse_stmt(P, &final);
        if (final) {
            if (discard) {
                push(P, mk(P, N_EXPR_STMT, 0, 0, final, 0, 0, sf));
                final = 0;
            }
            break;
        }
        push(P, s);
    }
    expect(P, T_RBRACE);
    return mk(P, N_BLOCK, 0, 0, finish(P, m), final, 0, from);
}

static BindKind binding_kind(TokKind k)
{
    return k == T_LET ? BK_LET : k == T_CONST ? BK_CONST : BK_VAR;
}

static NodeId parse_binding_name(Parser *P)
{
    enter(P);
    Span from = here(P);
    NodeId n;
    if (accept(P, T_LPAREN)) {
        uint32_t m = mark(P);
        push(P, parse_binding_name(P));
        if (!at(P, T_COMMA))
            fail(P, "`,`");
        while (accept(P, T_COMMA))
            push(P, parse_binding_name(P));
        expect(P, T_RPAREN);
        n = mk(P, N_BIND_TUPLE, 0, 0, finish(P, m), 0, 0, from);
    } else {
        n = mk(P, N_BIND_NAME, 0, 0, ident(P), 0, 0, from);
    }
    leave(P);
    return n;
}

/* let_binding and var_binding; the current token is `let`, `const` or
 * `var`. A missing initializer is checked after parsing (A.7). */
static NodeId parse_binding(Parser *P, uint32_t flags, Span from)
{
    BindKind kind = binding_kind(peek(P));
    P->pos++;
    NodeId name = parse_binding_name(P);
    NodeId type = accept(P, T_COLON) ? parse_type(P) : 0;
    NodeId init = accept(P, T_EQ) ? parse_expr(P) : 0;
    expect(P, T_SEMI);
    return mk(P, N_BINDING, (uint16_t)kind, flags, name, type, init, from);
}

static int assign_op(TokKind k)
{
    switch (k) {
    case T_EQ: return AOP_ASSIGN;
    case T_PLUS_EQ: return AOP_ADD;
    case T_MINUS_EQ: return AOP_SUB;
    case T_STAR_EQ: return AOP_MUL;
    case T_SLASH_EQ: return AOP_DIV;
    case T_PERCENT_EQ: return AOP_REM;
    case T_PLUS_PCT_EQ: return AOP_ADD_WRAP;
    case T_MINUS_PCT_EQ: return AOP_SUB_WRAP;
    case T_STAR_PCT_EQ: return AOP_MUL_WRAP;
    case T_AMP_EQ: return AOP_BIT_AND;
    case T_PIPE_EQ: return AOP_BIT_OR;
    case T_CARET_EQ: return AOP_BIT_XOR;
    case T_SHL_EQ: return AOP_SHL;
    case T_SHR_EQ: return AOP_SHR;
    default: return -1;
    }
}

/* The rest of a statement that began with expression `e`: an assignment,
 * an expression statement, or, in a value block, the final expression. */
static NodeId parse_expr_stmt_rest(Parser *P, NodeId e, NodeId *final, Span from)
{
    if (final && at(P, T_RBRACE)) {
        *final = e;
        return 0;
    }
    int op = assign_op(peek(P));
    if (op >= 0) {
        P->pos++;
        NodeId value = parse_expr(P);
        expect(P, T_SEMI);
        return mk(P, N_ASSIGN, (uint16_t)op, 0, e, value, 0, from);
    }
    if (!at(P, T_SEMI))
        fail(P, "`;`");
    P->pos++;
    return mk(P, N_EXPR_STMT, 0, 0, e, 0, 0, from);
}

/* One arm of an `if` statement, after its `if`: `(cond) { ... }` or
 * `let (pattern = value) { ... }`. */
static NodeId parse_if_arm(Parser *P, Span from)
{
    if (accept(P, T_LET)) {
        expect(P, T_LPAREN);
        ListId pats = parse_patterns(P);
        expect(P, T_EQ);
        uint32_t flags = accept(P, T_MUT) ? NF_LET | NF_MUT : NF_LET;
        NodeId value = parse_expr(P);
        expect(P, T_RPAREN);
        NodeId then = parse_block(P);
        return mk(P, N_IF_ARM, 0, flags, pats, then, value, from);
    }
    expect(P, T_LPAREN);
    NodeId cond = parse_expr(P);
    expect(P, T_RPAREN);
    if (!at(P, T_LBRACE))
        fail(P, "`{`");
    NodeId then = parse_block(P);
    return mk(P, N_IF_ARM, 0, 0, cond, then, 0, from);
}

/* The `else if` arms and the final `else` of an `if` statement whose first
 * arm is `first`. A loop rather than recursion: an `else if` chain may be
 * arbitrarily long, and nesting limits only apply to real nesting. */
static NodeId finish_if_stmt(Parser *P, NodeId first, Span from)
{
    uint32_t m = mark(P);
    push(P, first);
    NodeId els = 0;
    Vec(NodeId) elses = { 0 };
    while (at(P, T_ELSE)) {
        Span else_from = here(P);
        P->pos++;
        vec_push(&P->c->arena, &elses, mk(P, N_ELSE, 0, 0, 0, 0, 0, else_from));
        if (at(P, T_LBRACE)) {
            els = parse_block(P);
            break;
        }
        if (!at(P, T_IF))
            fail(P, "`{` or `if`");
        Span arm_from = here(P);
        P->pos++;
        push(P, parse_if_arm(P, arm_from));
    }
    ListId arms = finish(P, m);
    uint32_t me = mark(P);
    for (uint32_t i = 0; i < elses.len; i++)
        push(P, elses.items[i]);
    ListId el = finish(P, me);
    return mk(P, N_IF_STMT, 0, 0, arms, els, el, from);
}

/* At the start of a statement, `if (c) {` begins an `if` statement and
 * `if (c) x else y` an expression (A.8 rule 10). */
static NodeId parse_if_at_stmt(Parser *P, NodeId *final)
{
    Span from = here(P);
    expect(P, T_IF);
    if (at(P, T_LET))
        return finish_if_stmt(P, parse_if_arm(P, from), from);
    expect(P, T_LPAREN);
    NodeId cond = parse_expr(P);
    expect(P, T_RPAREN);
    if (at(P, T_LBRACE)) {
        NodeId then = parse_block(P);
        NodeId first = mk(P, N_IF_ARM, 0, 0, cond, then, 0, from);
        return finish_if_stmt(P, first, from);
    }
    NodeId e = parse_if_expr_rest(P, from, cond);
    return parse_expr_stmt_rest(P, e, final, from);
}

static NodeId parse_while(Parser *P, Sym label, uint32_t unroll, Span from)
{
    expect(P, T_WHILE);
    expect(P, T_LPAREN);
    NodeId cond = parse_expr(P);
    expect(P, T_RPAREN);
    NodeId body = parse_block(P);
    uint32_t rec[3] = { label, 0, unroll };
    uint32_t r = ast_add_record(P->ast, rec, 3);
    return mk(P, N_WHILE, 0, 0, cond, body, r, from);
}

static NodeId parse_for_var(Parser *P)
{
    enter(P);
    Span from = here(P);
    NodeId v;
    if (accept(P, T_LPAREN)) {
        uint32_t m = mark(P);
        push(P, parse_for_var(P));
        if (!at(P, T_COMMA))
            fail(P, "`,`");
        while (accept(P, T_COMMA))
            push(P, parse_for_var(P));
        expect(P, T_RPAREN);
        v = mk(P, N_FOR_TUPLE, 0, 0, finish(P, m), 0, 0, from);
    } else {
        uint32_t flags = accept(P, T_MUT) ? NF_MUT : accept(P, T_AMP) ? NF_FOR_REF : 0;
        v = mk(P, N_FOR_VAR, 0, flags, ident(P), 0, 0, from);
    }
    leave(P);
    return v;
}

static bool starts_for(const Parser *P, uint32_t pos)
{
    return P->toks[pos].kind == T_FOR ||
           (P->toks[pos].kind == T_TRY && P->toks[pos + 1].kind == T_FOR);
}

static NodeId parse_for(Parser *P, Sym label, uint32_t unroll, Span from)
{
    bool propagate = accept(P, T_TRY);
    expect(P, T_FOR);
    expect(P, T_LPAREN);
    /* At most two variables: an optional count and the element. */
    uint32_t m = mark(P);
    push(P, parse_for_var(P));
    if (accept(P, T_COMMA))
        push(P, parse_for_var(P));
    ListId vars = finish(P, m);
    expect(P, T_IN);
    NodeId iter = parse_expr(P);
    expect(P, T_RPAREN);
    NodeId body = parse_block(P);
    uint32_t rec[3] = { label, vars, unroll };
    uint32_t r = ast_add_record(P->ast, rec, 3);
    return mk(P, N_FOR, 0, propagate ? NF_TRY_FOR : 0, iter, body, r, from);
}

static NodeId parse_select(Parser *P)
{
    Span from = here(P);
    expect(P, T_SELECT);
    expect(P, T_LBRACE);
    uint32_t m = mark(P);
    while (!at(P, T_RBRACE)) {
        Span arm_from = here(P);
        Sym bind = 0;
        if (at(P, T_IDENT) && peek2(P) == T_EQ) {
            bind = ident(P);
            P->pos++;
        }
        NodeId op = parse_expr(P);
        expect(P, T_FAT_ARROW);
        NodeId body;
        bool more = parse_arm_body(P, true, &body);
        push(P, mk(P, N_SELECT_ARM, 0, 0, bind, op, body, arm_from));
        if (!more)
            break;
    }
    expect(P, T_RBRACE);
    return mk(P, N_SELECT, 0, 0, finish(P, m), 0, 0, from);
}

/* `final` is non-NULL in a block with a value; an expression directly
 * before its `}` is then stored there and 0 returned. */
static NodeId parse_stmt(Parser *P, NodeId *final)
{
    enter(P);
    Span from = here(P);
    NodeId s;
    switch (peek(P)) {
    case T_AT:
        if (peek2(P) == T_IDENT && P->toks[P->pos + 2].kind == T_VAR) {
            const Token *at = &P->toks[P->pos];
            P->pos++;
            Sym aname = ident(P);
            if (strcmp(sym_text(&P->c->names, aname), "workgroup") != 0)
                diag_report(P->c, SEV_ERROR, "invalid-attribute", P->f->id,
                            at->start, at->start + at->len, at->line, at->col,
                            "only `@workgroup` may precede a local `var`");
            s = parse_binding(P, NF_WORKGROUP, from);
            break;
        }
        if (peek2(P) == T_IDENT) {
            const Token *at_tok = &P->toks[P->pos];
            const Token *id_tok = &P->toks[P->pos + 1];
            bool is_unroll = id_tok->len == 6
                && memcmp(P->f->text + id_tok->start, "unroll", 6) == 0;
            uint32_t after = P->pos + 2;
            if (!is_unroll && P->toks[after].kind == T_LPAREN
                && P->toks[after + 1].kind == T_INT
                && P->toks[after + 2].kind == T_RPAREN)
                after += 3;
            bool precedes_loop = starts_for(P, after)
                || P->toks[after].kind == T_WHILE
                || (P->toks[after].kind == T_IDENT
                    && P->toks[after + 1].kind == T_COLON
                    && (starts_for(P, after + 2)
                        || P->toks[after + 2].kind == T_WHILE));
            if (is_unroll || precedes_loop) {
                P->pos++;
                Sym aname = ident(P);
                uint32_t unroll = 0xFFFFu;
                if (!is_unroll) {
                    diag_report(P->c, SEV_ERROR, "invalid-attribute", P->f->id,
                                at_tok->start, at_tok->start + at_tok->len, at_tok->line, at_tok->col,
                                "only `@unroll` may precede a loop (found `@%s`)",
                                sym_text(&P->c->names, aname));
                    unroll = 0;
                }
                if (accept(P, T_LPAREN)) {
                    if (at(P, T_INT)) {
                        const Token *nt = &P->toks[P->pos++];
                        uint64_t val = 0;
                        bool ok = nt->len > 0;
                        for (uint32_t k = 0; k < nt->len; k++) {
                            char ch = (char)P->f->text[nt->start + k];
                            if (ch == '_')
                                continue;
                            if (ch < '0' || ch > '9') {
                                ok = false;
                                break;
                            }
                            val = val * 10 + (uint64_t)(ch - '0');
                            if (val > 64) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok || val < 1 || val > 64) {
                            diag_report(P->c, SEV_ERROR, "invalid-attribute-argument", P->f->id,
                                        nt->start, nt->start + nt->len, nt->line, nt->col,
                                        "`@unroll` factor must be an integer literal in 1..64");
                            unroll = 0;
                        } else if (is_unroll) {
                            unroll = (uint32_t)val;
                        }
                    } else {
                        const Token *bt = &P->toks[P->pos];
                        diag_report(P->c, SEV_ERROR, "invalid-attribute-argument", P->f->id,
                                    bt->start, bt->start + bt->len, bt->line, bt->col,
                                    "`@unroll` expects an integer literal in 1..64");
                        while (!at(P, T_RPAREN) && !at(P, T_EOF))
                            P->pos++;
                        unroll = 0;
                    }
                    expect(P, T_RPAREN);
                }
                Sym label = 0;
                if (at(P, T_IDENT) && peek2(P) == T_COLON) {
                    label = ident(P);
                    P->pos++;
                }
                if (at(P, T_WHILE))
                    s = parse_while(P, label, unroll, from);
                else if (starts_for(P, P->pos))
                    s = parse_for(P, label, unroll, from);
                else
                    fail(P, "`for` or `while` after `@unroll`");
                break;
            }
        }
        goto stmt_expr;
    case T_LET: case T_CONST: case T_VAR:
        s = parse_binding(P, 0, from);
        break;
    case T_LBRACE:
        s = parse_block(P);
        break;
    case T_UNSAFE: {
        /* A statement beginning with `unsafe` is an unsafe block statement
         * (A.8 rule 5). */
        P->pos++;
        NodeId b = parse_block(P);
        s = mk(P, N_UNSAFE_STMT, 0, 0, b, 0, 0, from);
        break;
    }
    case T_IF:
        s = parse_if_at_stmt(P, final);
        break;
    case T_WHILE:
        s = parse_while(P, 0, 0, from);
        break;
    case T_TRY:
        if (peek2(P) != T_FOR)
            goto stmt_expr;
        /* fallthrough */
    case T_FOR:
        s = parse_for(P, 0, 0, from);
        break;
    case T_MATCH:
        s = parse_match(P, true);
        break;
    case T_SELECT:
        if (peek2(P) == T_LPAREN) {
            NodeId e = parse_expr(P);
            s = parse_expr_stmt_rest(P, e, final, from);
            break;
        }
        s = parse_select(P);
        break;
    case T_TASK_SCOPE: {
        P->pos++;
        ListId opts = 0;
        uint32_t flags = 0;
        if (at(P, T_LPAREN)) {
            opts = parse_options(P);
            flags = NF_HAS_OPTIONS;
        }
        NodeId b = parse_block(P);
        s = mk(P, N_SCOPE, 0, flags, opts, b, 0, from);
        break;
    }
    case T_PARALLEL: {
        P->pos++;
        expect(P, T_LPAREN);
        Sym idx = 0;
        if (at(P, T_IDENT)) {
            idx = ident(P);
            expect(P, T_COMMA);
        }
        uint32_t m = mark(P);
        do {
            Span bf = here(P);
            expect(P, T_MUT);
            Sym bname = ident(P);
            expect(P, T_IN);
            NodeId src = parse_expr(P);
            push(P, mk(P, N_PAR_BIND, 0, 0, bname, src, 0, bf));
        } while (accept(P, T_COMMA));
        expect(P, T_RPAREN);
        NodeId b = parse_block(P);
        s = mk(P, N_PARALLEL, 0, 0, finish(P, m), b, idx, from);
        break;
    }
    case T_RETURN: {
        P->pos++;
        NodeId v = at(P, T_SEMI) ? 0 : parse_expr(P);
        expect(P, T_SEMI);
        s = mk(P, N_RETURN, 0, 0, v, 0, 0, from);
        break;
    }
    case T_FAIL: {
        P->pos++;
        NodeId v = parse_expr(P);
        expect(P, T_SEMI);
        s = mk(P, N_FAIL, 0, 0, v, 0, 0, from);
        break;
    }
    case T_BREAK: case T_CONTINUE: {
        NodeKind kind = at(P, T_BREAK) ? N_BREAK : N_CONTINUE;
        P->pos++;
        Sym label = at(P, T_IDENT) ? ident(P) : 0;
        expect(P, T_SEMI);
        s = mk(P, kind, 0, 0, label, 0, 0, from);
        break;
    }
    case T_DEFER: {
        P->pos++;
        NodeId inner = parse_stmt(P, NULL);
        s = mk(P, N_DEFER, 0, 0, inner, 0, 0, from);
        break;
    }
    case T_ERRDEFER: {
        /* `errdefer (` always binds the error (A.8 rule 4). */
        P->pos++;
        NodeId bind = 0;
        if (accept(P, T_LPAREN)) {
            Span bs = here(P);
            bind = mk(P, N_BIND_NAME, 0, 0, ident(P), 0, 0, bs);
            expect(P, T_RPAREN);
            if (at(P, T_LPAREN))
                fail(P, "a statement");
        }
        NodeId inner = parse_stmt(P, NULL);
        s = mk(P, N_ERRDEFER, 0, 0, bind, inner, 0, from);
        break;
    }
    case T_ASSERT: {
        P->pos++;
        expect(P, T_LPAREN);
        NodeId e = parse_expr(P);
        expect(P, T_RPAREN);
        expect(P, T_SEMI);
        s = mk(P, N_ASSERT, 0, 0, e, 0, 0, from);
        break;
    }
    case T_ASM: {
        P->pos++;
        uint32_t aflags = 0;
        Sym bad_mod = 0;
        if (at(P, T_IDENT)) {
            if (at_word(P, "volatile")) {
                aflags |= NF_MUT;
                P->pos++;
            } else {
                bad_mod = ident(P);
            }
        }
        expect(P, T_LPAREN);
        if (!at(P, T_STRING))
            fail(P, "an asm template string");
        NodeId tmpl = parse_primary(P);
        uint32_t am = mark(P);
        while (accept(P, T_COMMA)) {
            if (at(P, T_RPAREN))
                break;
            Span ofrom = here(P);
            Sym bname = 0;
            if (at(P, T_IDENT) && peek2(P) == T_EQ) {
                bname = ident(P);
                P->pos++;
            }
            uint8_t dir = 255;
            Sym reg_sym = 0;
            uint32_t cls_flags = 0; /* 1=freg, 2=bad_class */
            NodeId in_e = 0, out_e = 0;
            uint32_t oflags = 0;
            if (accept(P, T_CONST)) {
                dir = 4; /* ASM_CONST */
                in_e = parse_expr(P);
            } else {
                Sym kw = 0;
                if (at(P, T_IN)) { P->pos++; dir = 0; }
                else if (at(P, T_IDENT)) {
                    kw = ident(P);
                    const char *ks = sym_text(&P->c->names, kw);
                    if (!strcmp(ks, "out")) dir = 1;
                    else if (!strcmp(ks, "lateout")) dir = 2;
                    else if (!strcmp(ks, "inout")) dir = 3;
                    else if (!strcmp(ks, "clobber")) dir = 5;
                } else {
                    fail(P, "an asm operand");
                }
                expect(P, T_LPAREN);
                if (dir == 5) {
                    in_e = parse_expr(P);
                } else if (at(P, T_STRING)) {
                    NodeId sn = parse_primary(P);
                    reg_sym = ast_node(P->ast, sn)->a;
                } else if (at(P, T_IDENT)) {
                    Sym cs = ident(P);
                    const char *cst = sym_text(&P->c->names, cs);
                    if (!strcmp(cst, "reg")) cls_flags = 0;
                    else if (!strcmp(cst, "freg")) cls_flags = 1;
                    else cls_flags = 2;
                } else {
                    fail(P, "an asm register class or register name");
                }
                expect(P, T_RPAREN);
                if (dir != 5) {
                    if (dir == 1 || dir == 2) {
                        if (accept(P, T_MUT)) oflags |= NF_MUT;
                        out_e = parse_expr(P);
                    } else if (dir == 3) {
                        if (accept(P, T_MUT)) {
                            oflags |= NF_MUT;
                            out_e = parse_expr(P);
                            in_e = out_e;
                        } else {
                            in_e = parse_expr(P);
                            if (accept(P, T_FAT_ARROW)) {
                                if (accept(P, T_MUT)) oflags |= NF_MUT;
                                out_e = parse_expr(P);
                            }
                        }
                    } else if (dir == 0) {
                        in_e = parse_expr(P);
                    } else if (bname || (!at(P, T_COMMA) && !at(P, T_RPAREN))) {
                        if (accept(P, T_MUT)) oflags |= NF_MUT;
                        in_e = parse_expr(P);
                    }
                }
            }
            if (!bname) {
                NodeId src_e = out_e ? out_e : in_e;
                if (src_e && ast_node(P->ast, src_e)->kind == N_NAME)
                    bname = ast_node(P->ast, src_e)->a;
            }
            uint32_t orec[3] = { bname, reg_sym, cls_flags };
            uint32_t or_id = ast_add_record(P->ast, orec, 3);
            push(P, mk(P, N_ASM_OP, dir, oflags, in_e, out_e, or_id, ofrom));
        }
        ListId ops = finish(P, am);
        expect(P, T_RPAREN);
        expect(P, T_SEMI);
        s = mk(P, N_ASM, 0, aflags, tmpl, ops, bad_mod, from);
        break;
    }
    case T_IDENT:
        if (at_word(P, "static_assert") && peek2(P) == T_LPAREN) {
            P->pos++;
            expect(P, T_LPAREN);
            NodeId cond = parse_expr(P);
            NodeId msg = accept(P, T_COMMA) ? parse_expr(P) : 0;
            expect(P, T_RPAREN);
            expect(P, T_SEMI);
            s = mk(P, N_STATIC_ASSERT, 0, 0, cond, msg, 0, from);
            break;
        }
        if (peek2(P) == T_COLON) {
            /* Only loops are labeled. */
            Sym label = ident(P);
            P->pos++;
            if (at(P, T_WHILE))
                s = parse_while(P, label, 0, from);
            else if (starts_for(P, P->pos))
                s = parse_for(P, label, 0, from);
            else
                fail(P, "`while` or `for` after a label");
            break;
        }
        /* fallthrough */
    default:
    stmt_expr: {
        NodeId e = parse_expr(P);
        s = parse_expr_stmt_rest(P, e, final, from);
        break;
    }
    }
    leave(P);
    return s;
}

/* ---- Declarations (A.2) ----------------------------------------------- */

static ListId parse_generic_params(Parser *P)
{
    if (!at(P, T_LBRACKET))
        return 0;
    P->pos++;
    uint32_t m = mark(P);
    do {
        Span from = here(P);
        uint32_t flags = 0;
        if (at_word(P, "scoped") && peek2(P) == T_IDENT) {
            P->pos++;
            flags |= NF_SCOPED;
        }
        Sym name = ident(P);
        uint32_t cm = mark(P);
        if (accept(P, T_COLON)) {
            do {
                push(P, parse_type(P));
            } while (accept(P, T_PLUS));
        }
        ListId constraints = finish(P, cm);
        push(P, mk(P, N_GENERIC_PARAM, 0, flags, name, constraints, 0, from));
    } while (accept(P, T_COMMA));
    expect(P, T_RBRACKET);
    return finish(P, m);
}

static ListId parse_conformance(Parser *P)
{
    if (!accept(P, T_COLON))
        return 0;
    uint32_t m = mark(P);
    do {
        push(P, parse_type(P));
    } while (accept(P, T_COMMA));
    return finish(P, m);
}

static NodeId parse_param(Parser *P)
{
    Span from = here(P);
    uint32_t flags = 0;
    if (at(P, T_MUT) || at(P, T_MOVE)) {
        flags = at(P, T_MUT) ? NF_MUT : NF_MOVE;
        P->pos++;
        expect(P, T_SELF);
        return mk(P, N_PARAM, 0, flags | NF_SELF, 0, 0, 0, from);
    }
    if (accept(P, T_SELF))
        return mk(P, N_PARAM, 0, NF_SELF, 0, 0, 0, from);
    Sym name = ident(P);
    expect(P, T_COLON);
    if (accept(P, T_DOTDOT)) {
        expect(P, T_DYN);
        NodeId iface = parse_type(P);
        return mk(P, N_PARAM, 0, NF_PACK, name, iface, 0, from);
    }
    if (accept(P, T_MUT))
        flags = NF_MUT;
    else if (accept(P, T_MOVE))
        flags = NF_MOVE;
    else if (accept(P, T_UNINIT))
        flags = NF_OUT;
    NodeId type = parse_type(P);
    NodeId pred = 0;
    if (at_word(P, "where")) {
        P->pos++;
        expect(P, T_LPAREN);
        pred = parse_expr(P);
        expect(P, T_RPAREN);
    }
    return mk(P, N_PARAM, 0, flags, name, type, pred, from);
}

/* return_type (A.2): a type other than a block type. */
static NodeId parse_return_type(Parser *P)
{
    return starts_type(peek(P)) && !at(P, T_DO) ? parse_type(P) : 0;
}

static NodeId parse_function(Parser *P, Span from)
{
    uint32_t flags = 0;
    for (;;) {
        if (at_word(P, "kernel")) {
            flags |= NF_KERNEL;
            if (P->pos + 1 < P->ntoks && P->toks[P->pos + 1].kind == T_QUEST) {
                flags |= NF_KERNEL_POLY;
                P->pos++;
            }
            P->pos++;
            continue;
        }
        switch (peek(P)) {
        case T_UNSAFE: flags |= NF_UNSAFE; break;
        case T_PURE: case T_HERMETIC:
            /* At most one of `pure` and `hermetic`, once (14.1). */
            if (flags & (NF_PURE | NF_HERMETIC))
                bail_out(P, "syntax-error", "a function is declared at most one of `pure` and `hermetic`");
            flags |= peek(P) == T_PURE ? NF_PURE : NF_HERMETIC;
            break;
        case T_FN: goto name;
        default: fail(P, "`fn`");
        }
        P->pos++;
    }
name:
    P->pos++;
    Sym name = ident(P);
    ListId generics = parse_generic_params(P);
    Sym receiver = 0;
    ListId receiver_generics = 0;
    if (accept(P, T_DOT)) {
        receiver = name;
        receiver_generics = generics;
        name = ident(P);
        generics = parse_generic_params(P);
    }
    NodeId specialization = 0;
    Span key = here(P);
    if (accept(P, T_COLON)) {
        expect(P, T_COLON);
        expect(P, T_LBRACKET);
        uint32_t mark_key = mark(P);
        do {
            push(P, parse_type_arg(P));
        } while (accept(P, T_COMMA));
        expect(P, T_RBRACKET);
        specialization = mk(P, N_INDEX, 0, 0, 0, finish(P, mark_key), 0, key);
    }
    expect(P, T_LPAREN);
    uint32_t m = mark(P);
    if (!at(P, T_RPAREN)) {
        do {
            push(P, parse_param(P));
        } while (accept(P, T_COMMA) && !at(P, T_RPAREN));
    }
    ListId params = finish(P, m);
    expect(P, T_RPAREN);
    NodeId ret = parse_return_type(P);
    NodeId body = 0;
    if (at(P, T_LBRACE)) {
        body = parse_block(P);
        flags |= NF_HAS_BODY;
    } else if (!accept(P, T_SEMI)) {
        fail(P, "a function body");
    }
    uint32_t rec[] = { receiver, receiver_generics, generics, params, ret, specialization };
    uint32_t r = ast_add_record(P->ast, rec, 6);
    return mk(P, N_FN_DECL, 0, flags, name, body, r, from);
}

/* extern_function (A.2, 13.4): `extern [kernel] fn name(params, ..) R;`, never
 * with a body; a final `..` marks a C variadic function. */
static NodeId parse_extern_function(Parser *P, Span from)
{
    expect(P, T_EXTERN);
    bool kernel = at_word(P, "kernel");
    if (kernel) P->pos++;
    expect(P, T_FN);
    Sym name = ident(P);
    expect(P, T_LPAREN);
    uint32_t flags = NF_EXTERN | (kernel ? NF_KERNEL : 0);
    uint32_t m = mark(P);
    if (accept(P, T_DOTDOT)) {
        flags |= NF_VARIADIC;
    } else if (!at(P, T_RPAREN)) {
        push(P, parse_param(P));
        while (accept(P, T_COMMA) && !at(P, T_RPAREN)) {
            if (accept(P, T_DOTDOT)) {
                flags |= NF_VARIADIC;
                break;
            }
            push(P, parse_param(P));
        }
    }
    ListId params = finish(P, m);
    expect(P, T_RPAREN);
    NodeId ret = parse_return_type(P);
    expect(P, T_SEMI);
    uint32_t rec[] = { 0, 0, 0, params, ret, 0 };
    uint32_t r = ast_add_record(P->ast, rec, 6);
    return mk(P, N_FN_DECL, 0, flags, name, 0, r, from);
}

static NodeId parse_attribute(Parser *P)
{
    Span from = here(P);
    expect(P, T_AT);
    uint32_t m = mark(P);
    push(P, ident(P));
    while (accept(P, T_DOT))
        push(P, ident(P));
    ListId path = finish(P, m);
    ListId args = 0;
    uint32_t flags = 0;
    if (accept(P, T_LPAREN)) {
        const char *name = sym_text(&P->c->names, ast_list(P->ast, path)[0]);
        bool named = ast_list_len(P->ast, path) == 1 && (!strcmp(name, "optimize") || !strcmp(name, "expect_codegen"));
        flags = NF_HAS_ARGS;
        m = mark(P);
        if (!at(P, T_RPAREN)) {
            do {
                if (at(P, T_IDENT) && peek2(P) == T_EQ) {
                    if (!named) {
                        const Token *key = &P->toks[P->pos];
                        diag_report(P->c, SEV_ERROR, "invalid-attribute-argument", P->f->id,
                                    key->start, key->start + key->len, key->line, key->col,
                                    "only @optimize and @expect_codegen take named arguments");
                    }
                    Span start = here(P);
                    Sym key = ident(P);
                    P->pos++;
                    NodeId value = parse_expr(P);
                    push(P, mk(P, N_NAMED_INIT, 0, 0, key, value, 0, start));
                } else push(P, parse_argument(P));
            } while (accept(P, T_COMMA));
        }
        args = finish(P, m);
        expect(P, T_RPAREN);
    }
    return mk(P, N_ATTRIBUTE, 0, flags, path, args, 0, from);
}

/* The documentation comment (2.3) of an item whose first token, an
 * attribute or the declaration itself, is at `first`, called when the
 * parser is at the declaration. It is the last run of consecutive `///`
 * lines before the declaration; `///` lines elsewhere are ignored. */
static Sym take_doc(Parser *P, uint32_t first)
{
    while (P->doc_pos < P->ndocs && P->docs[P->doc_pos].next_tok < first)
        P->doc_pos++;
    uint32_t end = P->doc_pos;
    while (end < P->ndocs && P->docs[end].next_tok <= P->pos)
        end++;
    if (end == P->doc_pos)
        return 0;
    uint32_t begin = end - 1;
    while (begin > P->doc_pos && P->docs[begin - 1].line + 1 == P->docs[begin].line)
        begin--;
    P->doc_pos = end;
    P->doc_text.len = 0;
    for (uint32_t i = begin; i < end; i++) {
        const char *t = (const char *)P->f->text + P->docs[i].start + 3;
        uint32_t n = P->docs[i].len - 3;
        if (n && *t == ' ') {
            t++;
            n--;
        }
        if (i > begin)
            vec_push(&P->c->arena, &P->doc_text, '\n');
        for (uint32_t k = 0; k < n; k++)
            vec_push(&P->c->arena, &P->doc_text, t[k]);
    }
    return intern(&P->c->names, P->doc_text.items, P->doc_text.len);
}

static ListId parse_attributes(Parser *P)
{
    uint32_t m = mark(P);
    while (at(P, T_AT))
        push(P, parse_attribute(P));
    return finish(P, m);
}

/* field: attribute* pub? IDENT ":" type ("=" expr)? ";" */
static NodeId parse_field_item(Parser *P)
{
    Span from = here(P);
    uint32_t first = P->pos;
    ListId attrs = parse_attributes(P);
    uint32_t flags = accept(P, T_PUB) ? NF_PUB : 0;
    Sym doc = take_doc(P, first);
    Span field_from = here(P);
    Sym name = ident(P);
    expect(P, T_COLON);
    NodeId type = parse_type(P);
    NodeId value = accept(P, T_EQ) ? parse_expr(P) : 0;
    expect(P, T_SEMI);
    NodeId field = mk(P, N_FIELD, 0, 0, name, type, value, field_from);
    return mk(P, N_ITEM, 0, flags, attrs, field, doc, from);
}

static ListId parse_fields(Parser *P)
{
    expect(P, T_LBRACE);
    uint32_t m = mark(P);
    while (!at(P, T_RBRACE))
        push(P, parse_field_item(P));
    P->pos++;
    return finish(P, m);
}

static NodeId parse_variant_item(Parser *P)
{
    Span from = here(P);
    uint32_t first = P->pos;
    ListId attrs = parse_attributes(P);
    Sym doc = take_doc(P, first);
    Span variant_from = here(P);
    Sym name = ident(P);
    NodeId v;
    if (at(P, T_LBRACE)) {
        ListId fields = parse_fields(P);
        v = mk(P, N_VARIANT, 0, NF_PAYLOAD, name, fields, 0, variant_from);
    } else if (at(P, T_LPAREN)) {
        /* A value variant `V(T);` (3.3): a payload of one field, named
         * `0`, which only the variant's own forms reach. */
        P->pos++;
        Span field_from = here(P);
        NodeId type = parse_type(P);
        expect(P, T_RPAREN);
        NodeId field = mk(P, N_FIELD, 0, 0, intern(&P->c->names, "0", 1), type, 0, field_from);
        uint32_t am = mark(P);
        ListId fattrs = finish(P, am);
        NodeId fitem = mk(P, N_ITEM, 0, 0, fattrs, field, 0, field_from);
        expect(P, T_SEMI);
        uint32_t m = mark(P);
        push(P, fitem);
        ListId fields = finish(P, m);
        v = mk(P, N_VARIANT, 0, NF_PAYLOAD | NF_VALUE, name, fields, 0, variant_from);
    } else {
        NodeId value = accept(P, T_EQ) ? parse_expr(P) : 0;
        expect(P, T_SEMI);
        v = mk(P, N_VARIANT, 0, 0, name, 0, value, variant_from);
    }
    return mk(P, N_ITEM, 0, 0, attrs, v, doc, from);
}

static uint32_t type_record(Parser *P, ListId generics, ListId conformance)
{
    uint32_t rec[2] = { generics, conformance };
    return ast_add_record(P->ast, rec, 2);
}

static NodeId parse_struct(Parser *P, Span from)
{
    expect(P, T_STRUCT);
    Sym name = ident(P);
    ListId generics = parse_generic_params(P);
    ListId conformance = parse_conformance(P);
    ListId fields = parse_fields(P);
    return mk(P, N_STRUCT_DECL, 0, 0, name, fields, type_record(P, generics, conformance), from);
}

static NodeId parse_declaration(Parser *P)
{
    Span from = here(P);
    if (at_word(P, "kernel"))
        return parse_function(P, from);
    switch (peek(P)) {
    case T_UNSAFE: case T_PURE: case T_HERMETIC: case T_FN:
        return parse_function(P, from);
    case T_EXTERN:
        if (peek2(P) == T_VAR || peek2(P) == T_CONST) {
            P->pos++;
            return parse_binding(P, NF_EXTERN, from);
        }
        return parse_extern_function(P, from);
    case T_STRUCT:
        return parse_struct(P, from);
    case T_ENUM: {
        P->pos++;
        Sym name = ident(P);
        ListId generics = parse_generic_params(P);
        ListId conformance = parse_conformance(P);
        expect(P, T_LBRACE);
        uint32_t m = mark(P);
        while (!at(P, T_RBRACE))
            push(P, parse_variant_item(P));
        P->pos++;
        ListId variants = finish(P, m);
        return mk(P, N_ENUM_DECL, 0, 0, name, variants,
                  type_record(P, generics, conformance), from);
    }
    case T_UNION: {
        P->pos++;
        Sym name = ident(P);
        ListId fields = parse_fields(P);
        return mk(P, N_UNION_DECL, 0, 0, name, fields, 0, from);
    }
    case T_INTERFACE: {
        P->pos++;
        Sym name = ident(P);
        ListId generics = parse_generic_params(P);
        ListId conformance = parse_conformance(P);
        expect(P, T_LBRACE);
        uint32_t m = mark(P);
        while (!at(P, T_RBRACE))
            push(P, parse_function(P, here(P)));
        P->pos++;
        ListId fns = finish(P, m);
        return mk(P, N_INTERFACE_DECL, 0, 0, name, fns,
                  type_record(P, generics, conformance), from);
    }
    case T_TYPE: {
        P->pos++;
        Sym name = ident(P);
        ListId generics = parse_generic_params(P);
        expect(P, T_EQ);
        uint32_t flags = accept(P, T_DISTINCT) ? NF_DISTINCT : 0;
        NodeId type = parse_type(P);
        NodeId pred = 0;
        if (at_word(P, "where")) {
            P->pos++;
            expect(P, T_LPAREN);
            pred = parse_expr(P);
            expect(P, T_RPAREN);
        }
        expect(P, T_SEMI);
        return mk(P, N_TYPE_DECL, 0, flags, name, type, type_record(P, generics, pred), from);
    }
    case T_LET: case T_CONST: case T_VAR:
        return parse_binding(P, 0, from);
    case T_IDENT:
        /* Contextual keywords that begin a declaration (2.5). An IDENT
         * cannot begin a declaration otherwise, so here they are keywords. */
        if (at_word(P, "task_local")) {
            P->pos++;
            if (!at(P, T_VAR))
                fail(P, "`var`");
            return parse_binding(P, NF_TASK_LOCAL, from);
        }
        if (at_word(P, "once")) {
            P->pos++;
            if (!at(P, T_LET) && !at(P, T_CONST))
                fail(P, "`let`");
            return parse_binding(P, NF_ONCE, from);
        }
        if (at_word(P, "static_assert") && peek2(P) == T_LPAREN) {
            P->pos++;
            expect(P, T_LPAREN);
            NodeId cond = parse_expr(P);
            NodeId msg = accept(P, T_COMMA) ? parse_expr(P) : 0;
            expect(P, T_RPAREN);
            expect(P, T_SEMI);
            return mk(P, N_STATIC_ASSERT, 0, 0, cond, msg, 0, from);
        }
        fail(P, "a declaration");
    default:
        fail(P, "a declaration");
    }
}

static NodeId parse_item(Parser *P, Span from, uint32_t first, ListId attrs)
{
    uint32_t flags = accept(P, T_PUB) ? NF_PUB : 0;
    Sym doc = take_doc(P, first);
    NodeId decl = parse_declaration(P);
    return mk(P, N_ITEM, 0, flags, attrs, decl, doc, from);
}

static NodeId parse_import(Parser *P)
{
    Span from = here(P);
    expect(P, T_IMPORT);
    if (!at(P, T_STRING))
        fail(P, "a string literal");
    NodeId path = parse_primary(P);
    Sym alias = accept(P, T_AS) ? ident(P) : 0;
    expect(P, T_SEMI);
    return mk(P, N_IMPORT, 0, 0, path, alias, 0, from);
}

static NodeId parse_module(Parser *P)
{
    Span from = here(P);
    uint32_t m = mark(P);
    bool declarations = false;
    while (!at(P, T_EOF)) {
        Span item_from = here(P);
        uint32_t first = P->pos;
        ListId attrs = parse_attributes(P);
        if (at(P, T_IMPORT)) {
            if (declarations) fail(P, "imports before declarations");
            NodeId imp = parse_import(P);
            P->ast->nodes.items[imp].c = attrs;
            push(P, imp);
        } else {
            declarations = true;
            push(P, parse_item(P, item_from, first, attrs));
        }
    }
    ListId all = finish(P, m);
    uint32_t count = ast_list_len(P->ast, all);
    uint32_t *copy = arena_alloc(&P->c->arena, (count + 1) * sizeof *copy);
    memcpy(copy, ast_list(P->ast, all), count * sizeof *copy);
    m = mark(P);
    for (uint32_t i = 0; i < count; i++)
        if (ast_node(P->ast, copy[i])->kind == N_IMPORT) push(P, copy[i]);
    ListId imports = finish(P, m);
    m = mark(P);
    for (uint32_t i = 0; i < count; i++)
        if (ast_node(P->ast, copy[i])->kind != N_IMPORT) push(P, copy[i]);
    ListId items = finish(P, m);
    return mk(P, N_MODULE, 0, 0, imports, items, 0, from);
}

static bool parse_tokens(Compiler *c, const SourceFile *f, const TokenList *toks, Ast *ast, uint32_t quiet_from)
{
    Parser *P = arena_alloc(&c->arena, sizeof *P);
    P->quiet_from = quiet_from;
    P->c = c;
    P->f = f;
    P->ast = ast;
    P->toks = toks->items;
    P->ntoks = toks->len;
    P->docs = toks->docs;
    P->ndocs = toks->ndocs;
    ast_init(ast, c, f->id);
    /* Typical code has fewer nodes than tokens. */
    vec_reserve(&c->arena, &ast->nodes, toks->len * 3 / 4 + 16);
    vec_reserve(&c->arena, &ast->spans, toks->len * 3 / 4 + 16);
    if (setjmp(P->bail))
        return false;
    ast->root = parse_module(P);
    return true;
}

bool parse_file(Compiler *c, const SourceFile *f, const TokenList *toks, Ast *ast)
{
    return parse_tokens(c, f, toks, ast, UINT32_MAX);
}

void parse_before_lex_error(Compiler *c, const SourceFile *f, const TokenList *toks)
{
    /* The tokens that end before the first lexical error, then an end of
     * file at which the parser stops without a word. */
    uint32_t cut = 0;
    while (cut + 1 < toks->len && toks->items[cut].start + toks->items[cut].len <= toks->first_error
           && toks->items[cut].start < toks->first_error)
        cut++;
    TokenList prefix = *toks;
    prefix.items = arena_alloc(&c->arena, (cut + 1) * sizeof *prefix.items);
    memcpy(prefix.items, toks->items, cut * sizeof *prefix.items);
    prefix.items[cut] = toks->items[toks->len - 1];     /* T_EOF */
    prefix.len = cut + 1;
    prefix.ndocs = 0;
    Ast ast;
    parse_tokens(c, f, &prefix, &ast, cut);
}
