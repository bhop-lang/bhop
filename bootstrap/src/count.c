/* Counts computed from constant parameters (spec 8.2, 8.4): array lengths,
 * vector lane counts and matrix sizes such as the `N * 2` of `[(N * 2)]u8`.
 *
 * Two counts are the same when they are equal as polynomials over the
 * constant parameters, so a count is kept in a normal form, interned as a
 * type: a sum of monomials, each a coefficient times a product of atoms. An
 * atom is a constant parameter, an inference variable for one, or a term of
 * another operation (`/`, `%`, a shift, a cast...) of counts, compared as
 * written (CX_OP). The atoms of a monomial and the monomials of a sum are
 * sorted by a key that depends on their structure only (atom_key), so equal
 * polynomials have one normal form, and one type, in any file and any
 * build; zero terms are dropped, a normal form that is one atom is that
 * atom and one with no atom its value. Substitution and inference rebuild a
 * TY_CEXPR with new parts and normalize it again (cexpr_fold); once its
 * atoms are constants it is the count's value, computed exactly, and a
 * value outside its integer type is counted in c->count_errors, for the
 * use outside generic bodies that needs it to report (8.4). */
#include "program.h"

#include <string.h>

#include "compiler.h"

typedef __int128 i128;
typedef unsigned __int128 u128;

/* The most monomials a normal form has; a larger one is bad. */
#define CX_MAX_TERMS 4096

static bool type_fits(TypeId ty, i128 v)
{
    uint32_t bits = type_bits(ty);
    if (bits >= 128)
        return type_is_signed(ty) || v >= 0;
    if (type_is_signed(ty))
        return v >= -((i128)1 << (bits - 1)) && v < ((i128)1 << (bits - 1));
    return v >= 0 && v < ((i128)1 << bits);
}

/* v in ty's width, two's complement. */
static i128 type_wrap(TypeId ty, i128 v)
{
    uint32_t bits = type_bits(ty);
    if (bits >= 128)
        return v;
    u128 u = (u128)v & (((u128)1 << bits) - 1);
    if (type_is_signed(ty) && (u >> (bits - 1)))
        return (i128)u - ((i128)1 << bits);
    return (i128)u;
}

static i128 constarg_value(Compiler *c, TypeId t)
{
    const Type *ty = type_get(c, t);
    return type_is_signed(ty->a) ? (i128)(int64_t)ty->n : (i128)ty->n;
}

static bool is_form(Compiler *c, TypeId t, uint32_t form)
{
    const Type *ty = type_get(c, t);
    return ty->kind == TY_CEXPR && (ty->a & 0xff) == form;
}

/* ---- Sort keys ------------------------------------------------------------- */

static uint64_t mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

/* An atom's key, from its structure and names only, never from ids that
 * depend on the order of a build: parameters by their declaration's name
 * and their position, before variables, before the terms of operations. */
static uint64_t atom_key(Compiler *c, TypeId t, int depth)
{
    Program *p = c->prog;
    uint32_t r;
    if (u32map_get(&p->cexpr_keys, t, &r))
        return p->cexpr_keyv.items[r - 1];
    const Type *ty = type_get(c, t);
    uint64_t k;
    switch (ty->kind) {
    case TY_PARAM: {
        const Decl *d = decl_get(c, ty->a);
        uint64_t h = hash_bytes(sym_text(&c->names, d->name), sym_len(&c->names, d->name)) & 0xffffff;
        k = 1ull << 62 | h << 32 | (ty->n & 0xffffffff);
        break;
    }
    case TY_VAR:
        k = 2ull << 62 | ty->a;
        break;
    case TY_CONSTARG:
        k = mix(mix(4, ty->a), ty->n) >> 2;
        break;
    case TY_CEXPR: {
        uint64_t h = mix(mix(3, ty->a), ty->n);
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            h = mix(h, depth > 100 ? type_list(c, t)[i] : atom_key(c, type_list(c, t)[i], depth + 1));
        k = 3ull << 62 | h >> 2;
        break;
    }
    default:
        k = mix(5, t) >> 2;
        break;
    }
    vec_push(&c->arena, &p->cexpr_keyv, k);
    u32map_put(&c->arena, &p->cexpr_keys, t, p->cexpr_keyv.len);
    return k;
}

/* Atoms by key, then by id when two keys collide. */
static int atom_cmp(uint64_t ka, TypeId a, uint64_t kb, TypeId b)
{
    if (ka != kb)
        return ka < kb ? -1 : 1;
    return a < b ? -1 : a > b;
}

/* ---- Polynomials ------------------------------------------------------------ */

void cx_const(CxPoly *p, i128 v)
{
    memset(p, 0, sizeof *p);
    p->konst = v;
}

static void push_term(Compiler *c, CxPoly *p, i128 coef, const TypeId *atoms, uint32_t n)
{
    if (p->terms.len >= CX_MAX_TERMS) {
        p->bad = true;
        return;
    }
    CxTerm t = { coef, p->atoms.len, n };
    for (uint32_t i = 0; i < n; i++)
        vec_push(&c->arena, &p->atoms, atoms[i]);
    vec_push(&c->arena, &p->terms, t);
}

static bool i128_mul_ovf(i128 a, i128 b, i128 *out)
{
    if (a == 0 || b == 0) {
        *out = 0;
        return false;
    }
    bool neg = (a < 0) != (b < 0);
    unsigned __int128 ua = a < 0 ? -(unsigned __int128)a : (unsigned __int128)a;
    unsigned __int128 ub = b < 0 ? -(unsigned __int128)b : (unsigned __int128)b;
    unsigned __int128 max = ((unsigned __int128)1 << 127) - (neg ? 0u : 1u);
    if (ua > max / ub)
        return true;
    unsigned __int128 p = ua * ub;
    *out = neg ? (i128)(0 - p) : (i128)p;
    return false;
}

void cx_add(Compiler *c, CxPoly *a, const CxPoly *b, int sign)
{
    i128 k;
    if (b->bad || i128_mul_ovf(b->konst, (i128)sign, &k) || __builtin_add_overflow(a->konst, k, &a->konst))
        a->bad = true;
    for (uint32_t i = 0; i < b->terms.len && !a->bad; i++) {
        i128 coef;
        if (i128_mul_ovf(b->terms.items[i].coef, (i128)sign, &coef))
            a->bad = true;
        else
            push_term(c, a, coef, b->atoms.items + b->terms.items[i].first, b->terms.items[i].len);
    }
}

void cx_mul(Compiler *c, CxPoly *out, const CxPoly *a, const CxPoly *b)
{
    cx_const(out, 0);
    if (a->bad || b->bad || (uint64_t)(a->terms.len + 1) * (b->terms.len + 1) > CX_MAX_TERMS) {
        out->bad = true;
        return;
    }
    if (i128_mul_ovf(a->konst, b->konst, &out->konst))
        out->bad = true;
    TypeId *buf = NULL;
    uint32_t cap = 0;
    /* Term i of a (or its constant, i == len) times term j of b. */
    for (uint32_t i = 0; i <= a->terms.len && !out->bad; i++) {
        i128 ca = i < a->terms.len ? a->terms.items[i].coef : a->konst;
        uint32_t na = i < a->terms.len ? a->terms.items[i].len : 0;
        const TypeId *xa = i < a->terms.len ? a->atoms.items + a->terms.items[i].first : NULL;
        for (uint32_t j = 0; j <= b->terms.len && !out->bad; j++) {
            if (i == a->terms.len && j == b->terms.len)
                break;
            i128 cb = j < b->terms.len ? b->terms.items[j].coef : b->konst;
            uint32_t nb = j < b->terms.len ? b->terms.items[j].len : 0;
            const TypeId *xb = j < b->terms.len ? b->atoms.items + b->terms.items[j].first : NULL;
            i128 coef;
            if (i128_mul_ovf(ca, cb, &coef)) {
                out->bad = true;
                break;
            }
            if (!coef)
                continue;
            if (na + nb > cap) {
                cap = (na + nb) * 2;
                buf = arena_alloc(&c->arena, cap * sizeof *buf);
            }
            if (na)
                memcpy(buf, xa, na * sizeof *buf);
            if (nb)
                memcpy(buf + na, xb, nb * sizeof *buf);
            push_term(c, out, coef, buf, na + nb);
        }
    }
}

void cx_of(Compiler *c, CxPoly *p, TypeId t)
{
    const Type *ty = type_get(c, t);
    if (ty->kind == TY_CONSTARG) {
        cx_const(p, constarg_value(c, t));
        return;
    }
    if (t == TY_ERROR) {
        cx_const(p, 0);
        p->bad = true;
        return;
    }
    uint32_t n = type_list_len(c, t);
    if (is_form(c, t, CX_SUM)) {
        cx_const(p, (int64_t)ty->n);
        for (uint32_t i = 0; i < n; i++) {
            CxPoly q;
            cx_of(c, &q, type_list(c, t)[i]);
            cx_add(c, p, &q, 1);
        }
        return;
    }
    if (is_form(c, t, CX_MONO)) {
        int64_t coef = (int64_t)ty->n;
        bool plain = true;
        for (uint32_t i = 0; i < n && plain; i++) {
            TypeId x = type_list(c, t)[i];
            plain = type_kind(c, x) != TY_CONSTARG && !is_form(c, x, CX_SUM) && !is_form(c, x, CX_MONO)
                    && x != TY_ERROR;
        }
        cx_const(p, 0);
        if (plain) {
            push_term(c, p, coef, type_list(c, t), n);
            return;
        }
        /* Parts that substitution made constants or sums: multiplied out. */
        cx_const(p, coef);
        for (uint32_t i = 0; i < n; i++) {
            CxPoly q, r;
            cx_of(c, &q, type_list(c, t)[i]);
            cx_mul(c, &r, p, &q);
            *p = r;
        }
        return;
    }
    cx_const(p, 0);
    push_term(c, p, 1, &t, 1);
}

/* ---- Normal forms ----------------------------------------------------------- */

typedef struct SortCtx {
    const CxPoly *p;
    const uint64_t *keys;           /* per atom of p */
} SortCtx;

static int term_cmp(const SortCtx *s, uint32_t x, uint32_t y)
{
    const CxTerm *a = &s->p->terms.items[x], *b = &s->p->terms.items[y];
    if (a->len != b->len)
        return a->len > b->len ? -1 : 1;        /* higher degrees first */
    for (uint32_t i = 0; i < a->len; i++) {
        uint32_t ia = a->first + i, ib = b->first + i;
        int r = atom_cmp(s->keys[ia], s->p->atoms.items[ia], s->keys[ib], s->p->atoms.items[ib]);
        if (r)
            return r;
    }
    return 0;
}

/* Sorts idx[0 .. n) by term_cmp, stably: a merge sort through tmp. */
static void sort_terms(const SortCtx *s, uint32_t *idx, uint32_t *tmp, uint32_t n)
{
    if (n < 2)
        return;
    uint32_t h = n / 2;
    sort_terms(s, idx, tmp, h);
    sort_terms(s, idx + h, tmp, n - h);
    uint32_t i = 0, j = h, k = 0;
    while (i < h && j < n)
        tmp[k++] = term_cmp(s, idx[j], idx[i]) < 0 ? idx[j++] : idx[i++];
    while (i < h)
        tmp[k++] = idx[i++];
    while (j < n)
        tmp[k++] = idx[j++];
    memcpy(idx, tmp, n * sizeof *idx);
}

/* Sorts the atoms of one term in place, with their keys: by insertion for
 * the few a monomial has, by merging otherwise. */
static void sort_atoms(TypeId *atoms, uint64_t *keys, uint32_t n, TypeId *ta, uint64_t *tk)
{
    if (n < 2)
        return;
    if (n <= 8) {
        for (uint32_t i = 1; i < n; i++)
            for (uint32_t j = i; j > 0 && atom_cmp(keys[j], atoms[j], keys[j - 1], atoms[j - 1]) < 0; j--) {
                TypeId a = atoms[j];
                atoms[j] = atoms[j - 1];
                atoms[j - 1] = a;
                uint64_t k = keys[j];
                keys[j] = keys[j - 1];
                keys[j - 1] = k;
            }
        return;
    }
    uint32_t h = n / 2;
    sort_atoms(atoms, keys, h, ta, tk);
    sort_atoms(atoms + h, keys + h, n - h, ta, tk);
    uint32_t i = 0, j = h, k = 0;
    while (i < h && j < n) {
        bool right = atom_cmp(keys[j], atoms[j], keys[i], atoms[i]) < 0;
        uint32_t from = right ? j++ : i++;
        ta[k] = atoms[from];
        tk[k++] = keys[from];
    }
    for (; i < h; i++, k++) {
        ta[k] = atoms[i];
        tk[k] = keys[i];
    }
    for (; j < n; j++, k++) {
        ta[k] = atoms[j];
        tk[k] = keys[j];
    }
    memcpy(atoms, ta, n * sizeof *atoms);
    memcpy(keys, tk, n * sizeof *keys);
}

static TypeId count_error(Compiler *c)
{
    c->count_errors++;
    return TY_ERROR;
}

TypeId cx_type(Compiler *c, CxPoly *p, TypeId ty)
{
    if (p->bad)
        return count_error(c);
    uint32_t na = p->atoms.len, nt = p->terms.len;
    for (uint32_t i = 0; i < na; i++)
        if (p->atoms.items[i] == TY_ERROR)
            return TY_ERROR;
    uint64_t *keys = arena_alloc(&c->arena, (na + 1) * sizeof *keys);
    for (uint32_t i = 0; i < na; i++)
        keys[i] = atom_key(c, p->atoms.items[i], 0);
    TypeId *ta = arena_alloc(&c->arena, (na + 1) * sizeof *ta);
    uint64_t *tk = arena_alloc(&c->arena, (na + 1) * sizeof *tk);
    for (uint32_t i = 0; i < nt; i++) {
        const CxTerm *t = &p->terms.items[i];
        sort_atoms(p->atoms.items + t->first, keys + t->first, t->len, ta, tk);
    }
    uint32_t *idx = arena_alloc(&c->arena, (nt + 1) * sizeof *idx);
    uint32_t *tmp = arena_alloc(&c->arena, (nt + 1) * sizeof *tmp);
    for (uint32_t i = 0; i < nt; i++)
        idx[i] = i;
    SortCtx s = { p, keys };
    sort_terms(&s, idx, tmp, nt);
    /* Like terms summed, zero ones dropped: the monomials kept in idx. */
    uint32_t kept = 0;
    for (uint32_t i = 0; i < nt;) {
        i128 coef = 0;
        uint32_t j = i;
        for (; j < nt && term_cmp(&s, idx[i], idx[j]) == 0; j++)
            if (__builtin_add_overflow(coef, p->terms.items[idx[j]].coef, &coef))
                return count_error(c);
        if (coef) {
            p->terms.items[idx[i]].coef = coef;
            idx[kept++] = idx[i];
        }
        i = j;
    }
    if (!kept)
        return type_fits(ty, p->konst) ? type_constarg(c, ty, (uint64_t)p->konst) : count_error(c);
    const CxTerm *t0 = &p->terms.items[idx[0]];
    if (kept == 1 && !p->konst && t0->coef == 1 && t0->len == 1)
        return p->atoms.items[t0->first];
    /* Coefficients and the constant term are int64 in the type. */
    if (p->konst < INT64_MIN || p->konst > INT64_MAX)
        return count_error(c);
    TypeId *monos = arena_alloc(&c->arena, kept * sizeof *monos);
    for (uint32_t i = 0; i < kept; i++) {
        const CxTerm *t = &p->terms.items[idx[i]];
        if (t->coef < INT64_MIN || t->coef > INT64_MAX)
            return count_error(c);
        monos[i] = t->coef == 1 && t->len == 1
                       ? p->atoms.items[t->first]
                       : type_cexpr(c, CX_MONO, ty, (uint64_t)(int64_t)t->coef, p->atoms.items + t->first, t->len);
    }
    if (kept == 1 && !p->konst)
        return monos[0];
    return type_cexpr(c, CX_SUM, ty, (uint64_t)(int64_t)p->konst, monos, kept);
}

/* ---- Other operations ------------------------------------------------------- */

TypeId cx_op(Compiler *c, TypeId ty, uint64_t op, TypeId a, TypeId b)
{
    if (a == TY_ERROR || b == TY_ERROR)
        return TY_ERROR;
    bool unary = (op & (CX_UNARY | CX_CAST)) != 0;
    if (type_kind(c, a) != TY_CONSTARG || (!unary && type_kind(c, b) != TY_CONSTARG)) {
        TypeId parts[2] = { a, b };
        return type_cexpr(c, CX_OP, ty, op, parts, unary ? 1 : 2);
    }
    i128 x = constarg_value(c, a), y = unary ? 0 : constarg_value(c, b), r;
    uint32_t bits = type_bits(ty);
    if (op & CX_CAST) {
        r = x;
    } else if (op & CX_UNARY) {
        r = type_wrap(ty, ~x);
    } else {
        switch ((BinaryOp)op) {
        case BOP_DIV: case BOP_REM:
            if (!y || (type_is_signed(ty) && y == -1 && x == -((i128)1 << (bits - 1))))
                return count_error(c);
            r = op == BOP_DIV ? x / y : x % y;
            break;
        case BOP_SHL: case BOP_SHR:
            /* Shifts are bit operations: `<<` shifts bits out (5.3). */
            if (y < 0 || y >= bits)
                return count_error(c);
            r = op == BOP_SHL ? type_wrap(ty, (i128)((u128)x << y)) : x >> y;
            break;
        case BOP_BIT_AND: r = x & y; break;
        case BOP_BIT_OR: r = x | y; break;
        case BOP_BIT_XOR: r = x ^ y; break;
        case BOP_ADD_WRAP: r = type_wrap(ty, (i128)((u128)x + (u128)y)); break;
        case BOP_SUB_WRAP: r = type_wrap(ty, (i128)((u128)x - (u128)y)); break;
        case BOP_MUL_WRAP: r = type_wrap(ty, (i128)((u128)x * (u128)y)); break;
        default:
            return count_error(c);
        }
    }
    return type_fits(ty, r) ? type_constarg(c, ty, (uint64_t)r) : count_error(c);
}

TypeId cexpr_fold(Compiler *c, TypeId t)
{
    if (type_kind(c, t) != TY_CEXPR)
        return t;
    Program *p = c->prog;
    uint32_t r;
    if (u32map_get(&p->cexpr_folds, t, &r)) {
        if (r == TY_ERROR)
            c->count_errors++;      /* each use that needs it reports it */
        return r;
    }
    const Type *ty = type_get(c, t);
    TypeId it = ty->a >> 8, out;
    uint32_t n = type_list_len(c, t);
    for (uint32_t i = 0; i < n; i++)
        if (type_list(c, t)[i] == TY_ERROR)
            return TY_ERROR;
    uint32_t errs = c->count_errors;
    if ((ty->a & 0xff) == CX_OP) {
        uint64_t op = ty->n;
        TypeId a = cexpr_fold(c, type_list(c, t)[0]);
        TypeId b = n > 1 ? cexpr_fold(c, type_list(c, t)[1]) : 0;
        out = cx_op(c, it, op, a, b);
    } else {
        CxPoly q;
        cx_of(c, &q, t);
        out = cx_type(c, &q, it);
    }
    if (out != TY_ERROR || c->count_errors != errs)
        u32map_put(&c->arena, &p->cexpr_folds, t, out);
    return out;
}
