/* The type checker: literal format strings (std.md 5.2). See
 * check_internal.h and bootstrap/DESIGN.md section 4.11.
 *
 * A literal format string of `kprint`, or of a std function whose `str`
 * parameter comes before a `..dyn Format` pack, such as `io.print` and
 * `Formatter.print`, has each `{:spec}` checked: an invalid specification,
 * or a part of one that does not apply to its argument's type, is
 * `invalid-format-spec`. An optional is no argument of a pack, since it
 * does not conform to `Format` (std.md 5.2).
 * Specifications are parsed by the runtime's own parser (bhop_spec_parse in
 * runtime/bhop_spec.h), which also formats non-literal strings. */
#include "check_internal.h"
#include "../../runtime/bhop_spec.h"

typedef struct FmtSpec {
    bool sign, alt, zero, prec;
    char type;                  /* 0, or one of x X o b e ? */
} FmtSpec;

/* Parses the text after `:` with the runtime's parser, the one definition
 * of the grammar (std.md 5.2), keeping the parts that decide whether the
 * specification applies to a type. */
static bool parse_spec(const char *s, uint32_t n, FmtSpec *out)
{
    bhop_spec rs;
    if (!bhop_spec_parse(s, n, &rs))
        return false;
    *out = (FmtSpec){ .sign = rs.plus, .alt = rs.alt, .zero = rs.zero, .prec = rs.prec >= 0,
                      .type = rs.type };
    return true;
}

/* Whether every part of sp applies to a value of type t (std.md 5.2):
 * composite values apply it to each element, field or part, and a type
 * parameter, a `dyn` value, an `Error` or a type with its own `format`
 * takes any. */
static bool spec_applies(Checker *k, TypeId t, const FmtSpec *sp, int depth);

static bool applies_body(Checker *k, TypeId t, const FmtSpec *sp, int depth)
{
    Compiler *c = k->c;
    bool hex = sp->type == 'x' || sp->type == 'X' || sp->type == 'o' || sp->type == 'b';
    if (type_is_integer(t))
        return !sp->prec && sp->type != 'e';
    if (type_is_float(t))
        return !hex && !sp->alt;
    if (t == TY_ANYERROR)
        return true;            /* formats the error it holds (9.5) */
    if (t == TY_BOOL || t == TY_CHAR || t == TY_STR)
        return !sp->sign && !sp->alt && !sp->zero && !sp->prec && (!sp->type || sp->type == '?');
    TypeKind tk = type_kind(c, t);
    switch (tk) {
    case TY_ARRAY: case TY_VECTOR: case TY_MATRIX: case TY_COMPLEX: case TY_OPTIONAL:
        return spec_applies(k, type_elem(c, t), sp, depth + 1);
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (!spec_applies(k, type_list(c, t)[i], sp, depth + 1))
                return false;
        return true;
    case TY_DISTINCT: case TY_STRUCT: case TY_ENUM: {
        /* std's containers (std.md 5.1): a List applies it to each
         * element, a Map to each key and value, a StringBuilder as a str;
         * a Set and a Deque to each element and a Box to its value. */
        bool sb;
        TypeId se = std_seq_elem(c, t, &sb);
        if (se)
            return spec_applies(k, sb ? TY_STR : se, sp, depth + 1);
        if (std_container(c, t) && decl_get(c, type_decl(c, t))->generic) {
            const Decl *cd = decl_get(c, type_decl(c, t));
            for (uint32_t i = 0; i < decl_get(c, cd->generic)->ntparams; i++)
                if (!spec_applies(k, cd->targs[i], sp, depth + 1))
                    return false;
            return true;
        }
        /* A struct's or enum's own `format` formats it (8.3). */
        DeclId d = type_decl(c, t);
        const Decl *dp = decl_get(c, d);
        if (tk == TY_DISTINCT && !lookup_method(c, dp->generic ? dp->generic : d, intern(&c->names, "format", 6)))
            return spec_applies(k, type_underlying(c, t), sp, depth + 1);
        return true;
    }
    default:
        return true;
    }
}

/* spec_applies, memoized per type and the features of the specification
 * that decide it (DESIGN.md 4.11). A type that contains itself, such as a
 * struct holding a `List` of itself, is assumed to take the specification
 * while that is decided (as for conformance, 8.3), and the types that
 * depend on each other are decided together, as by Tarjan's algorithm
 * (generics.c sat). Bound: each (type, features) question is decided
 * once, at the cost of its fields or elements. */
enum { FA_UNKNOWN, FA_NO, FA_YES, FA_DECIDING };     /* DECIDING | position << 2 */

static bool spec_applies(Checker *k, TypeId t, const FmtSpec *sp, int depth)
{
    Compiler *c = k->c;
    struct CheckState *cs = k->cs;
    t = zonk(k, find_type(k, t), 0);
    if (t == TY_ERROR)
        return true;
    if (type_mentions_var(c, t))
        return applies_body(k, t, sp, depth);    /* variables are per body: not memoized */
    bool hex = sp->type == 'x' || sp->type == 'X' || sp->type == 'o' || sp->type == 'b';
    uint32_t feat = (uint32_t)hex | (uint32_t)sp->prec << 1 | (uint32_t)(sp->type == 'e') << 2
                    | (uint32_t)sp->alt << 3 | (uint32_t)sp->sign << 4 | (uint32_t)sp->zero << 5
                    | (uint32_t)(sp->type && sp->type != '?') << 6;
    TypeId kv[2] = { type_constarg(c, TY_U32, feat), t };
    TypeId key = type_targs(c, kv, 2);
    uint32_t st = FA_UNKNOWN;
    u32map_get(&cs->fmt_memo, key, &st);
    if (st == FA_NO || st == FA_YES)
        return st == FA_YES;
    if ((st & 3) == FA_DECIDING) {
        if ((st >> 2) < cs->fmt_low)
            cs->fmt_low = st >> 2;
        return true;
    }
    uint32_t me = cs->fmt_stack.len, saved = me ? cs->fmt_low : UINT32_MAX;
    vec_push(&c->arena, &cs->fmt_stack, key);
    u32map_put(&c->arena, &cs->fmt_memo, key, FA_DECIDING | me << 2);
    cs->fmt_low = UINT32_MAX;
    bool r = applies_body(k, t, sp, depth);
    uint32_t mylow = cs->fmt_low;
    if (r && mylow < me) {
        cs->fmt_low = saved < mylow ? saved : mylow;
        return true;
    }
    for (uint32_t i = me + 1; i < cs->fmt_stack.len; i++)
        u32map_put(&c->arena, &cs->fmt_memo, cs->fmt_stack.items[i], r ? FA_YES : FA_UNKNOWN);
    u32map_put(&c->arena, &cs->fmt_memo, key, r ? FA_YES : FA_NO);
    cs->fmt_stack.len = me;
    cs->fmt_low = saved;
    return r;
}

uint32_t check_format_args(Checker *k, NodeId call, NodeId fmt, const uint32_t *args, uint32_t nargs)
{
    Compiler *c = k->c;
    const Node *fn = ast_node(k->ast, fmt);
    if (fn->kind != N_STRING_LIT || fn->op != SK_PLAIN || !(k->t->flags[fmt] & NFL_CONST)
        || (k->t->flags[fmt] & NFL_BAD))
        return UINT32_MAX;
    Sym text = k->t->konst[fmt].str;
    const char *s = sym_text(&c->names, text);
    uint32_t n = sym_len(&c->names, text), count = 0;
    bool bad_brace = false;
    for (uint32_t i = 0; i < n && !bad_brace; i++) {
        if ((s[i] == '{' || s[i] == '}') && i + 1 < n && s[i + 1] == s[i]) {
            i++;
            continue;
        }
        if (s[i] == '}') {
            bad_brace = true;
            continue;
        }
        if (s[i] != '{')
            continue;
        uint32_t close = i + 1;
        while (close < n && s[close] != '}' && s[close] != '{')
            close++;
        if (close >= n || s[close] != '}') {
            bad_brace = true;
            continue;
        }
        FmtSpec sp = { 0 };
        bool valid = close == i + 1 || (s[i + 1] == ':' && parse_spec(s + i + 2, close - i - 2, &sp));
        if (!valid)
            kerr(k, fmt, "invalid-format-spec", "`%.*s` is not a valid placeholder: a specification is "
                 "`[[fill]align][sign][#][0][width][.precision][type]`", (int)(close - i + 1), s + i);
        else if (count < nargs && !k->subst) {
            /* Checked once the argument's type is final (8.2: a later
             * use may fix it): the specification. A type parameter's
             * instances are not checked (k->subst). */
            uint32_t ent[5] = { fmt, args[count], i + 2, close > i + 2 ? close - i - 2 : 0, call };
            for (int j = 0; j < 5; j++)
                vec_push(&c->arena, &k->fmt_checks, ent[j]);
        }
        count++;
        i = close;
    }
    if (bad_brace) {
        /* A `{` that begins no closed placeholder, or a lone `}` (std.md 5). */
        kerr(k, fmt, "invalid-format-spec", "the format has an unmatched brace: write `{{` or `}}` for a "
             "literal brace");
        return UINT32_MAX;
    }
    return count;
}

void check_format_specs(Checker *k)
{
    Compiler *c = k->c;
    for (uint32_t i = 0; i + 4 < k->fmt_checks.len; i += 5) {
        NodeId fmt = k->fmt_checks.items[i], arg = k->fmt_checks.items[i + 1];
        uint32_t start = k->fmt_checks.items[i + 2], len = k->fmt_checks.items[i + 3];
        const char *s = sym_text(&c->names, k->t->konst[fmt].str);
        FmtSpec sp = { 0 };
        TypeId t = k->t->type[arg];
        if (t && type_kind(c, find_type(k, t)) == TY_BORROW)
            t = type_elem(c, find_type(k, t));     /* a reference formats as its target (7.3) */
        if (!t || (len && !parse_spec(s + start, len, &sp)))
            continue;
        if (len && !spec_applies(k, t, &sp, 0)) {
            kerr(k, fmt, "invalid-format-spec", "`{:%.*s}` does not apply to `%s`", (int)len, s + start,
                 tname(k, t));
            continue;
        }
    }
}
