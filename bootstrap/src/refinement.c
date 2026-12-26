#include "refinement.h"
#include "compiler.h"
#include "program.h"
#include <string.h>

static uint32_t int_bit_width(TypeId base)
{
    switch (base) {
    case TY_I8: case TY_U8: return 8;
    case TY_I16: case TY_U16: return 16;
    case TY_I32: case TY_U32: return 32;
    case TY_I64: case TY_U64: case TY_ISIZE: case TY_USIZE: return 64;
    default: return 0;
    }
}

static bool is_signed_int(TypeId base)
{
    return base == TY_I8 || base == TY_I16 || base == TY_I32 || base == TY_I64 || base == TY_ISIZE;
}

IntegerInterval ii_domain(Compiler *c, TypeId base)
{
    (void)c;
    uint32_t bits = int_bit_width(base);
    if (!bits)
        return (IntegerInterval){ 0 };
    bool s = is_signed_int(base);
    __int128 end = ((__int128)1) << (s ? bits - 1 : bits);
    return (IntegerInterval){
        .base = base,
        .lo = s ? -end : 0,
        .hi = end - 1,
    };
}

bool ii_contains(IntegerInterval iv, __int128 n)
{
    if (iv.base == TY_NONE)
        return true;
    return iv.lo <= n && n <= iv.hi
        && (!iv.nonzero || n != 0)
        && ((n & (__int128)iv.mask) == 0);
}

bool ii_contains_exact(IntegerInterval iv, Exact v)
{
    if (iv.base == TY_NONE)
        return true;
    if (!exact_is_integer(v))
        return false;
    unsigned __int128 mag = 0;
    if (!big_to_u128(v.num, &mag) || mag > ((unsigned __int128)UINT64_MAX + (v.num.neg ? 1u : 0u)))
        return false;
    __int128 n = v.num.neg ? -((__int128)mag) : (__int128)mag;
    return ii_contains(iv, n);
}

bool ii_includes(IntegerInterval iv, IntegerInterval other)
{
    if (iv.base != other.base || iv.lo > other.lo || iv.hi < other.hi)
        return false;
    if (other.lo == other.hi)
        return ii_contains(iv, other.lo);
    return iv.mask <= other.mask && (!iv.nonzero || !ii_contains(other, 0));
}

IntegerInterval ii_normalized(IntegerInterval iv)
{
    __int128 m = (__int128)iv.mask;
    iv.lo = (iv.lo + m) & ~m;
    iv.hi = iv.hi & ~m;
    if (iv.nonzero && iv.lo == 0)
        iv.lo = m + 1;
    if (iv.nonzero && iv.hi == 0)
        iv.hi = -(m + 1);
    return iv;
}

IntegerInterval ii_intersect(IntegerInterval a, IntegerInterval b)
{
    if (a.base == TY_NONE) return b;
    if (b.base == TY_NONE) return a;
    IntegerInterval res = {
        .base = a.base,
        .lo = a.lo > b.lo ? a.lo : b.lo,
        .hi = a.hi < b.hi ? a.hi : b.hi,
        .nonzero = a.nonzero || b.nonzero,
        .mask = a.mask > b.mask ? a.mask : b.mask,
    };
    return ii_normalized(res);
}

bool ii_constrain(IntegerInterval iv, uint16_t op, __int128 n, IntegerInterval *out)
{
    IntegerInterval r = iv;
    switch (op) {
    case BOP_NE:
        if (n != 0) return false;
        r.nonzero = true;
        break;
    case BOP_LT: r.hi = n - 1; break;
    case BOP_LE: r.hi = n; break;
    case BOP_GT: r.lo = n + 1; break;
    case BOP_GE: r.lo = n; break;
    case BOP_EQ: r.lo = n; r.hi = n; break;
    default: return false;
    }
    *out = ii_intersect(iv, r);
    return true;
}

uint16_t swap_comparison(uint16_t op)
{
    switch (op) {
    case BOP_LT: return BOP_GT;
    case BOP_GT: return BOP_LT;
    case BOP_LE: return BOP_GE;
    case BOP_GE: return BOP_LE;
    default: return op;
    }
}

uint16_t negate_comparison(uint16_t op)
{
    switch (op) {
    case BOP_LT: return BOP_GE;
    case BOP_GT: return BOP_LE;
    case BOP_LE: return BOP_GT;
    case BOP_GE: return BOP_LT;
    case BOP_EQ: return BOP_NE;
    case BOP_NE: return BOP_EQ;
    default: return op;
    }
}

NodeId ast_unparen(const Ast *ast, NodeId id)
{
    while (id && ast_node(ast, id)->kind == N_PAREN)
        id = ast_node(ast, id)->a;
    return id;
}

static bool parse_u64_lit(Compiler *c, const Node *n, uint64_t *out)
{
    if (n->kind != N_INT_LIT)
        return false;
    const char *s = sym_text(&c->names, n->a);
    size_t len = sym_len(&c->names, n->a);
    if (n->flags & NF_BYTE) {
        if (len >= 4 && s[0] == 'b' && s[1] == '\'') {
            if (s[2] != '\\') { *out = (uint8_t)s[2]; return true; }
            switch (s[3]) {
            case 'n': *out = '\n'; return true;
            case 'r': *out = '\r'; return true;
            case 't': *out = '\t'; return true;
            case '0': *out = '\0'; return true;
            case '\\': *out = '\\'; return true;
            case '\'': *out = '\''; return true;
            default: return false;
            }
        }
        return false;
    }
    unsigned base = 10;
    if (len >= 2 && s[0] == '0') {
        if (s[1] == 'x' || s[1] == 'X') { base = 16; s += 2; len -= 2; }
        else if (s[1] == 'b' || s[1] == 'B') { base = 2; s += 2; len -= 2; }
        else if (s[1] == 'o' || s[1] == 'O') { base = 8; s += 2; len -= 2; }
    }
    Big b;
    if (!big_parse(c, s, len, base, &b))
        return false;
    unsigned __int128 mag = 0;
    if (!big_to_u128(b, &mag) || mag > UINT64_MAX)
        return false;
    *out = (uint64_t)mag;
    return true;
}

bool flow_literal(Compiler *c, const Ast *ast, NodeId id, __int128 *out)
{
    id = ast_unparen(ast, id);
    if (!id) return false;
    const Node *n = ast_node(ast, id);
    bool neg = false;
    if (n->kind == N_UNARY && n->op == UOP_NEG) {
        neg = true;
        id = ast_unparen(ast, n->a);
        if (!id) return false;
        n = ast_node(ast, id);
    }
    uint64_t mag = 0;
    if (!parse_u64_lit(c, n, &mag))
        return false;
    *out = neg ? -((__int128)mag) : (__int128)mag;
    return true;
}

bool alignment_mask(Compiler *c, const Ast *ast, NodeId id, int64_t *out)
{
    id = ast_unparen(ast, id);
    if (!id) return false;
    uint64_t n = 0;
    if (!parse_u64_lit(c, ast_node(ast, id), &n))
        return false;
    if (n == 0 || (n & (n - 1)) != 0 || n > (uint64_t)INT64_MAX)
        return false;
    *out = (int64_t)(n - 1);
    return true;
}

Sym contract_method_len(Compiler *c, const Ast *ast, NodeId id, const char *method_name)
{
    id = ast_unparen(ast, id);
    if (!id) return 0;
    const Node *call = ast_node(ast, id);
    if (call->kind != N_CALL || ast_list_len(ast, call->b) != 0 || call->c != 0)
        return 0;
    const Node *mem = ast_node(ast, ast_unparen(ast, call->a));
    if (mem->kind != N_MEMBER || strcmp(sym_text(&c->names, mem->b), method_name) != 0)
        return 0;
    const Node *recv = ast_node(ast, ast_unparen(ast, mem->a));
    if (recv->kind == N_SELF_VALUE)
        return intern(&c->names, "self", 4);
    if (recv->kind == N_NAME) {
        const char *s = sym_text(&c->names, recv->a);
        if (!strcmp(s, "_")) return 0;
        return recv->a;
    }
    return 0;
}

static bool is_self_node(Compiler *c, const Node *n)
{
    return n->kind == N_SELF_VALUE || (n->kind == N_NAME && !strcmp(sym_text(&c->names, n->a), "self"));
}

bool predicate_bounds(Compiler *c, const Ast *ast, NodeId id, IntegerInterval domain,
                      uint32_t depth, uint8_t mode, IntegerInterval *out)
{
    if (depth > 64 || !id) return false;
    const Node *e = ast_node(ast, ast_unparen(ast, id));
    if (e->kind != N_BINARY) return false;
    if (e->op == BOP_AND) {
        IntegerInterval a, b;
        if (!predicate_bounds(c, ast, e->a, domain, depth + 1, mode, &a)) return false;
        if (!predicate_bounds(c, ast, e->b, domain, depth + 1, mode, &b)) return false;
        *out = ii_intersect(a, b);
        return true;
    }
    NodeId lhs_id = e->a, rhs_id = e->b;
    uint16_t op = e->op;
    __int128 tmp_lit;
    if (flow_literal(c, ast, lhs_id, &tmp_lit) && !flow_literal(c, ast, rhs_id, &tmp_lit)) {
        lhs_id = e->b;
        rhs_id = e->a;
        op = swap_comparison(op);
    }
    NodeId lhs_unp = ast_unparen(ast, lhs_id);
    const Node *lhs = ast_node(ast, lhs_unp);
    bool modulo = (lhs->kind == N_BINARY && lhs->op == BOP_REM);
    IntegerInterval result = domain;
    NodeId subj_id = lhs_unp;
    if (modulo) {
        if (!alignment_mask(c, ast, lhs->b, &result.mask)) return false;
        if ((__int128)result.mask >= domain.hi) return false;
        subj_id = ast_unparen(ast, lhs->a);
        lhs = ast_node(ast, subj_id);
    }
    __int128 n = 0;
    if (!flow_literal(c, ast, rhs_id, &n))
        return false;
    if (mode != 0) {
        const char *mname = mode == 2 ? "byte_len" : "len";
        Sym recv = contract_method_len(c, ast, subj_id, mname);
        if (!recv || strcmp(sym_text(&c->names, recv), "self") != 0 || n < 0)
            return false;
    } else {
        if (!is_self_node(c, lhs))
            return false;
    }
    if (modulo) {
        if (op != BOP_EQ || n != 0) return false;
        *out = ii_normalized(result);
        return true;
    }
    return ii_constrain(domain, op, n, out);
}

bool rule_accepts_zero(uint16_t op, __int128 n)
{
    switch (op) {
    case BOP_LT: return 0 < n;
    case BOP_LE: return 0 <= n;
    case BOP_GT: return 0 > n;
    case BOP_GE: return 0 >= n;
    case BOP_EQ: return n == 0;
    case BOP_NE: return n != 0;
    default: return false;
    }
}

static Sym rule_field(Compiler *c, const Ast *ast, NodeId id)
{
    id = ast_unparen(ast, id);
    if (!id) return 0;
    const Node *n = ast_node(ast, id);
    if (n->kind != N_MEMBER) return 0;
    const Node *recv = ast_node(ast, ast_unparen(ast, n->a));
    if (!is_self_node(c, recv)) return 0;
    return n->b;
}

static Sym rule_field_len(Compiler *c, const Ast *ast, NodeId id, uint8_t *kind_out)
{
    id = ast_unparen(ast, id);
    if (!id) return 0;
    const Node *e = ast_node(ast, id);
    if (e->kind != N_CALL || ast_list_len(ast, e->b) != 0 || e->c != 0)
        return 0;
    const Node *m = ast_node(ast, ast_unparen(ast, e->a));
    if (m->kind != N_MEMBER) return 0;
    const char *mn = sym_text(&c->names, m->b);
    uint8_t k = !strcmp(mn, "len") ? 1 : !strcmp(mn, "byte_len") ? 2 : 0;
    if (!k) return 0;
    Sym f = rule_field(c, ast, m->a);
    if (!f) return 0;
    *kind_out = k;
    return f;
}

bool parse_record_rule(Compiler *c, const Ast *ast, NodeId id, uint32_t depth, RecordRules *out)
{
    if (depth >= 16 || !id) return false;
    const Node *e = ast_node(ast, ast_unparen(ast, id));
    if (e->kind != N_BINARY) return false;
    if (e->op == BOP_AND) {
        RecordRules a, b;
        if (!parse_record_rule(c, ast, e->a, depth + 1, &a)) return false;
        if (!parse_record_rule(c, ast, e->b, depth + 1, &b)) return false;
        if (a.len + b.len > 16) return false;
        *out = (RecordRules){ .start = a.start, .len = a.len + b.len, .zero = a.zero && b.zero };
        return true;
    }
    NodeId lhs_id = e->a, rhs_id = e->b;
    uint16_t op = e->op;
    if (!rule_field(c, ast, lhs_id) && rule_field(c, ast, rhs_id)) {
        lhs_id = e->b;
        rhs_id = e->a;
        op = swap_comparison(op);
    }
    Sym left = rule_field(c, ast, lhs_id);
    if (!left) return false;
    uint8_t len_kind = 0;
    Sym right = rule_field(c, ast, rhs_id);
    if (!right) {
        right = rule_field_len(c, ast, rhs_id, &len_kind);
        if (right && op != BOP_LE && op != BOP_LT)
            return false;
    }
    if (left == right) return false;
    __int128 n = 0;
    if (!right) {
        if (!flow_literal(c, ast, rhs_id, &n))
            return false;
    }
    if (op != BOP_LT && op != BOP_LE && op != BOP_GT && op != BOP_GE && op != BOP_EQ && op != BOP_NE)
        return false;
    bool zero = rule_accepts_zero(op, n);
    uint32_t start = c->prog->record_rules.len;
    RecordRule rr = {
        .op = op, .left = left, .right = right, .len_kind = len_kind,
        .lhs = UINT32_MAX, .rhs = UINT32_MAX, .constant = n, .field_ty = TY_NONE,
    };
    vec_push(&c->arena, &c->prog->record_rules, rr);
    *out = (RecordRules){ .start = start, .len = 1, .zero = zero };
    return true;
}

IntegerInterval type_refinement(Compiler *c, TypeId ty)
{
    if (!ty || type_kind(c, ty) != TY_DISTINCT)
        return (IntegerInterval){ 0 };
    return decl_get(c, type_get(c, ty)->a)->refinement;
}

bool type_is_transparent_refinement(Compiler *c, TypeId ty)
{
    if (!ty || type_kind(c, ty) != TY_DISTINCT)
        return false;
    return decl_get(c, type_get(c, ty)->a)->transparent_refinement;
}

TypeId type_refinement_base(Compiler *c, TypeId ty)
{
    while (ty && type_kind(c, ty) == TY_DISTINCT) {
        Decl *dp = decl_get(c, type_get(c, ty)->a);
        if (!dp->transparent_refinement)
            break;
        ty = dp->base;
    }
    return ty;
}

RecordRules type_record_rules(Compiler *c, TypeId ty)
{
    if (!ty || type_kind(c, ty) != TY_DISTINCT)
        return (RecordRules){ 0 };
    return decl_get(c, type_get(c, ty)->a)->record_rules;
}

bool type_record_rule_uses_field(Compiler *c, TypeId ty, Sym field_name)
{
    RecordRules rules = type_record_rules(c, ty);
    for (uint32_t i = 0; i < rules.len; i++) {
        RecordRule r = c->prog->record_rules.items[rules.start + i];
        if (r.left == field_name || r.right == field_name)
            return true;
    }
    return false;
}
