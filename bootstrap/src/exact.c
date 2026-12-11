/* Exact arithmetic (exact.h). */
#include "exact.h"

#include <math.h>
#include <stdio.h>

/* ---- Magnitudes -------------------------------------------------------------
 * Unsigned limb arrays, least significant first. Results are fresh arena
 * arrays trimmed of leading zeros. */

typedef struct Mag {
    uint32_t n;
    uint32_t *d;
} Mag;

static uint32_t *limbs(Compiler *c, uint32_t n)
{
    return arena_alloc(&c->arena, (n ? n : 1) * sizeof(uint32_t));
}

static uint32_t trim(const uint32_t *d, uint32_t n)
{
    while (n && d[n - 1] == 0)
        n--;
    return n;
}

static int mag_cmp(const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn)
{
    if (an != bn)
        return an < bn ? -1 : 1;
    for (uint32_t i = an; i-- > 0;)
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    return 0;
}

static Mag mag_add(Compiler *c, const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn)
{
    if (an < bn) {
        const uint32_t *t = a; a = b; b = t;
        uint32_t tn = an; an = bn; bn = tn;
    }
    uint32_t *d = limbs(c, an + 1);
    uint64_t carry = 0;
    for (uint32_t i = 0; i < an; i++) {
        uint64_t s = (uint64_t)a[i] + (i < bn ? b[i] : 0) + carry;
        d[i] = (uint32_t)s;
        carry = s >> 32;
    }
    d[an] = (uint32_t)carry;
    return (Mag){ trim(d, an + 1), d };
}

/* a - b, requires a >= b. */
static Mag mag_sub(Compiler *c, const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn)
{
    uint32_t *d = limbs(c, an);
    int64_t borrow = 0;
    for (uint32_t i = 0; i < an; i++) {
        int64_t s = (int64_t)a[i] - (i < bn ? b[i] : 0) - borrow;
        borrow = s < 0;
        d[i] = (uint32_t)(s + (borrow ? ((int64_t)1 << 32) : 0));
    }
    return (Mag){ trim(d, an), d };
}

static Mag mag_mul(Compiler *c, const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn)
{
    if (!an || !bn)
        return (Mag){ 0, limbs(c, 0) };
    uint32_t *d = limbs(c, an + bn);
    for (uint32_t i = 0; i < an; i++) {
        uint64_t carry = 0;
        for (uint32_t j = 0; j < bn; j++) {
            uint64_t t = (uint64_t)a[i] * b[j] + d[i + j] + carry;
            d[i + j] = (uint32_t)t;
            carry = t >> 32;
        }
        d[i + bn] = (uint32_t)carry;
    }
    return (Mag){ trim(d, an + bn), d };
}

static uint32_t mag_bitlen(const uint32_t *a, uint32_t an)
{
    if (!an)
        return 0;
    return (an - 1) * 32 + (32 - (uint32_t)__builtin_clz(a[an - 1]));
}

/* q = a / b, r = a % b; b nonzero. */
static void mag_divmod(Compiler *c, const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn,
                       Mag *q, Mag *r)
{
    if (bn == 1) {
        uint32_t *qd = limbs(c, an);
        uint64_t rem = 0;
        for (uint32_t i = an; i-- > 0;) {
            uint64_t cur = rem << 32 | a[i];
            qd[i] = (uint32_t)(cur / b[0]);
            rem = cur % b[0];
        }
        *q = (Mag){ trim(qd, an), qd };
        uint32_t *rd = limbs(c, 1);
        rd[0] = (uint32_t)rem;
        *r = (Mag){ trim(rd, 1), rd };
        return;
    }
    if (mag_cmp(a, an, b, bn) < 0) {
        *q = (Mag){ 0, limbs(c, 0) };
        uint32_t *rd = limbs(c, an);
        memcpy(rd, a, an * sizeof *rd);
        *r = (Mag){ an, rd };
        return;
    }
    /* Shift-subtract, one bit at a time, in place. */
    uint32_t *qd = limbs(c, an);
    uint32_t *rd = limbs(c, bn + 1);
    uint32_t rn = 0;
    for (uint32_t bit = mag_bitlen(a, an); bit-- > 0;) {
        /* r = r << 1 | bit */
        uint32_t carry = (a[bit / 32] >> (bit % 32)) & 1;
        for (uint32_t i = 0; i < rn; i++) {
            uint32_t next = rd[i] >> 31;
            rd[i] = rd[i] << 1 | carry;
            carry = next;
        }
        if (carry)
            rd[rn++] = carry;
        if (mag_cmp(rd, rn, b, bn) >= 0) {
            int64_t borrow = 0;
            for (uint32_t i = 0; i < rn; i++) {
                int64_t s = (int64_t)rd[i] - (i < bn ? b[i] : 0) - borrow;
                borrow = s < 0;
                rd[i] = (uint32_t)(s + (borrow ? ((int64_t)1 << 32) : 0));
            }
            rn = trim(rd, rn);
            qd[bit / 32] |= 1u << (bit % 32);
        }
    }
    *q = (Mag){ trim(qd, an), qd };
    *r = (Mag){ rn, rd };
}

/* ---- Big integers ------------------------------------------------------------ */

static Big mk(bool neg, Mag m)
{
    return (Big){ neg && m.n != 0, m.n, m.d };
}

static bool too_big(uint32_t n) { return n > EXACT_MAX_LIMBS; }

Big big_from_u128(Compiler *c, bool neg, unsigned __int128 mag)
{
    uint32_t *d = limbs(c, 4);
    for (int i = 0; i < 4; i++)
        d[i] = (uint32_t)(mag >> (32 * i));
    return mk(neg, (Mag){ trim(d, 4), d });
}

bool big_to_u128(Big a, unsigned __int128 *mag)
{
    if (a.n > 4)
        return false;
    unsigned __int128 v = 0;
    for (uint32_t i = a.n; i-- > 0;)
        v = v << 32 | a.d[i];
    *mag = v;
    return true;
}

bool big_is_zero(Big a) { return a.n == 0; }

int big_cmp(Big a, Big b)
{
    if (a.neg != b.neg)
        return a.neg ? -1 : 1;
    int m = mag_cmp(a.d, a.n, b.d, b.n);
    return a.neg ? -m : m;
}

uint32_t big_bitlen(Big a) { return mag_bitlen(a.d, a.n); }

bool exact_within_bounds(Exact a)
{
    if (!a.is_float)
        return big_bitlen(a.num) <= EXACT_INT_BITS;
    return big_bitlen(a.num) <= EXACT_FLOAT_BITS && big_bitlen(a.den) <= EXACT_FLOAT_BITS;
}

bool big_add(Compiler *c, Big a, Big b, Big *out)
{
    if (too_big(a.n + 1) || too_big(b.n + 1))
        return false;
    if (a.neg == b.neg) {
        *out = mk(a.neg, mag_add(c, a.d, a.n, b.d, b.n));
        return true;
    }
    int m = mag_cmp(a.d, a.n, b.d, b.n);
    if (m >= 0)
        *out = mk(a.neg, mag_sub(c, a.d, a.n, b.d, b.n));
    else
        *out = mk(b.neg, mag_sub(c, b.d, b.n, a.d, a.n));
    return true;
}

bool big_sub(Compiler *c, Big a, Big b, Big *out)
{
    b.neg = !b.neg && b.n != 0;
    return big_add(c, a, b, out);
}

bool big_mul(Compiler *c, Big a, Big b, Big *out)
{
    if (too_big(a.n + b.n))
        return false;
    *out = mk(a.neg != b.neg, mag_mul(c, a.d, a.n, b.d, b.n));
    return true;
}

bool big_divmod(Compiler *c, Big a, Big b, Big *q, Big *r)
{
    if (b.n == 0)
        return false;
    Mag qm, rm;
    mag_divmod(c, a.d, a.n, b.d, b.n, &qm, &rm);
    if (q)
        *q = mk(a.neg != b.neg, qm);
    if (r)
        *r = mk(a.neg, rm);
    return true;
}

bool big_shl(Compiler *c, Big a, uint64_t s, Big *out)
{
    if (a.n == 0) {
        *out = a;
        return true;
    }
    if (s / 32 + a.n + 1 > EXACT_MAX_LIMBS)
        return false;
    uint32_t w = (uint32_t)(s / 32), b = (uint32_t)(s % 32);
    uint32_t n = a.n + w + 1;
    uint32_t *d = limbs(c, n);
    for (uint32_t i = 0; i < a.n; i++) {
        uint64_t v = (uint64_t)a.d[i] << b;
        d[i + w] |= (uint32_t)v;
        d[i + w + 1] |= (uint32_t)(v >> 32);
    }
    *out = mk(a.neg, (Mag){ trim(d, n), d });
    return true;
}

bool big_shr(Compiler *c, Big a, uint64_t s, Big *out)
{
    if (a.neg) {
        /* floor(a / 2^s) = -ceil(|a| / 2^s) = -((|a| + 2^s - 1) >> s) */
        Big m = a;
        m.neg = false;
        Big one = big_from_u128(c, false, 1), p, t;
        if (s >= (uint64_t)a.n * 32 + 1) {
            *out = big_from_u128(c, true, 1);
            return true;
        }
        if (!big_shl(c, one, s, &p) || !big_sub(c, p, one, &p) || !big_add(c, m, p, &t))
            return false;
        Big r;
        if (!big_shr(c, t, s, &r))
            return false;
        r.neg = r.n != 0;
        *out = r;
        return true;
    }
    if (s >= (uint64_t)a.n * 32) {
        *out = (Big){ false, 0, limbs(c, 0) };
        return true;
    }
    uint32_t w = (uint32_t)(s / 32), b = (uint32_t)(s % 32);
    uint32_t n = a.n - w;
    uint32_t *d = limbs(c, n);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t v = a.d[i + w];
        if (i + w + 1 < a.n)
            v |= (uint64_t)a.d[i + w + 1] << 32;
        d[i] = (uint32_t)(v >> b);
    }
    *out = mk(false, (Mag){ trim(d, n), d });
    return true;
}

/* Two's complement in `n` limbs (n large enough for the value and a sign). */
static void to_twos(Big a, uint32_t *d, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        d[i] = i < a.n ? a.d[i] : 0;
    if (a.neg) {
        uint64_t carry = 1;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t v = (uint64_t)(uint32_t)~d[i] + carry;
            d[i] = (uint32_t)v;
            carry = v >> 32;
        }
    }
}

bool big_bitop(Compiler *c, char op, Big a, Big b, Big *out)
{
    uint32_t n = (a.n > b.n ? a.n : b.n) + 1;
    if (too_big(n))
        return false;
    uint32_t *x = limbs(c, n), *y = limbs(c, n);
    to_twos(a, x, n);
    to_twos(b, y, n);
    for (uint32_t i = 0; i < n; i++)
        x[i] = op == '&' ? x[i] & y[i] : op == '|' ? x[i] | y[i] : x[i] ^ y[i];
    bool neg = x[n - 1] >> 31;
    if (neg) {
        /* magnitude = ~x + 1 */
        uint64_t carry = 1;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t v = (uint64_t)(uint32_t)~x[i] + carry;
            x[i] = (uint32_t)v;
            carry = v >> 32;
        }
    }
    *out = mk(neg, (Mag){ trim(x, n), x });
    return true;
}

static int digit_value(char ch)
{
    return ch >= '0' && ch <= '9' ? ch - '0'
         : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
         : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
}

bool big_parse(Compiler *c, const char *s, size_t len, unsigned base, Big *out)
{
    if (len > (size_t)EXACT_MAX_LIMBS * 8)
        return false;
    uint32_t cap = (uint32_t)(len / 2 + 2);
    uint32_t *d = limbs(c, cap);
    uint32_t n = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '_')
            continue;
        int v = digit_value(s[i]);
        if (v < 0 || (unsigned)v >= base)
            return false;
        uint64_t carry = (uint64_t)v;
        for (uint32_t k = 0; k < n; k++) {
            uint64_t t = (uint64_t)d[k] * base + carry;
            d[k] = (uint32_t)t;
            carry = t >> 32;
        }
        if (carry)
            d[n++] = (uint32_t)carry;
    }
    *out = mk(false, (Mag){ trim(d, n), d });
    return true;
}

/* ---- Exact numbers ------------------------------------------------------------ */

static Big big_one(Compiler *c) { return big_from_u128(c, false, 1); }

Exact exact_int(Big v)
{
    static const uint32_t one[1] = { 1 };
    return (Exact){ false, v, { false, 1, one }, false };
}

Exact exact_from_u128(Compiler *c, bool neg, unsigned __int128 mag)
{
    return exact_int(big_from_u128(c, neg, mag));
}

static bool big_gcd(Compiler *c, Big a, Big b, Big *out)
{
    a.neg = b.neg = false;
    while (b.n) {
        Big r;
        if (!big_divmod(c, a, b, NULL, &r))
            return false;
        a = b;
        b = r;
    }
    *out = a;
    return true;
}

/* num/den in lowest terms with den > 0. */
static bool make_ratio(Compiler *c, bool is_float, Big num, Big den, Exact *out)
{
    if (den.n == 0)
        return false;
    if (den.neg) {
        den.neg = false;
        num.neg = !num.neg && num.n != 0;
    }
    if (num.n == 0) {
        *out = (Exact){ is_float, num, big_one(c), false };
        return true;
    }
    Big g;
    if (!big_gcd(c, num, den, &g))
        return false;
    if (!(g.n == 1 && g.d[0] == 1)) {
        if (!big_divmod(c, num, g, &num, NULL) || !big_divmod(c, den, g, &den, NULL))
            return false;
    }
    if (too_big(num.n) || too_big(den.n))
        return false;
    *out = (Exact){ is_float, num, den, false };
    return true;
}

bool exact_parse_float(Compiler *c, const char *s, size_t len, Exact *out)
{
    bool hex = len > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
    size_t i = hex ? 2 : 0;
    unsigned base = hex ? 16 : 10;
    /* Collect the significand digits, counting those after the point. */
    char *digits = arena_alloc(&c->arena, len + 1);
    size_t nd = 0;
    long frac = 0;
    bool point = false;
    for (; i < len; i++) {
        char ch = s[i];
        if (ch == '_')
            continue;
        if (ch == '.') {
            point = true;
            continue;
        }
        if (hex ? (ch == 'p' || ch == 'P') : (ch == 'e' || ch == 'E'))
            break;
        if (digit_value(ch) < 0 || (unsigned)digit_value(ch) >= base)
            return false;
        digits[nd++] = ch;
        if (point)
            frac++;
    }
    long exp = 0;
    if (i < len) {
        i++;
        bool neg = false;
        if (i < len && (s[i] == '+' || s[i] == '-'))
            neg = s[i++] == '-';
        for (; i < len; i++) {
            if (s[i] == '_')
                continue;
            if (s[i] < '0' || s[i] > '9')
                return false;
            if (exp < 100000000)
                exp = exp * 10 + (s[i] - '0');
        }
        if (neg)
            exp = -exp;
    }
    Big m;
    if (!big_parse(c, digits, nd, base, &m))
        return false;
    /* value = m * base^-frac * (10 or 2)^exp */
    long e10 = 0, e2 = 0;
    if (hex) {
        e2 = exp - 4 * frac;
    } else {
        e10 = exp - frac;
    }
    if (m.n == 0) {
        *out = (Exact){ true, m, big_one(c), false };
        return true;
    }
    if (e10 > 80000 || e10 < -80000 || e2 > 250000 || e2 < -250000)
        return false;
    Big num = m, den = big_one(c);
    if (e2 > 0 && !big_shl(c, num, (uint64_t)e2, &num))
        return false;
    if (e2 < 0 && !big_shl(c, den, (uint64_t)-e2, &den))
        return false;
    if (e10) {
        Big p = big_one(c), ten = big_from_u128(c, false, 10);
        long k = e10 < 0 ? -e10 : e10;
        Big b = ten;
        while (k) {
            if (k & 1 && !big_mul(c, p, b, &p))
                return false;
            k >>= 1;
            if (k && !big_mul(c, b, b, &b))
                return false;
        }
        if (e10 > 0 ? !big_mul(c, num, p, &num) : !big_mul(c, den, p, &den))
            return false;
    }
    return make_ratio(c, true, num, den, out);
}

Exact exact_from_double(Compiler *c, double v)
{
    if (v == 0)
        return (Exact){ true, big_from_u128(c, false, 0), big_one(c), signbit(v) != 0 };
    int e;
    double f = frexp(v < 0 ? -v : v, &e);       /* v = f * 2^e, 0.5 <= f < 1 */
    uint64_t m = (uint64_t)ldexp(f, 64 - 11);    /* 53 significant bits */
    e -= 64 - 11;
    Big num = big_from_u128(c, v < 0, m), den = big_one(c);
    if (e > 0)
        big_shl(c, num, (uint64_t)e, &num);
    else if (e < 0)
        big_shl(c, den, (uint64_t)-e, &den);
    Exact r;
    if (!make_ratio(c, true, num, den, &r))
        r = (Exact){ true, big_from_u128(c, false, 0), big_one(c), false };
    return r;
}

bool exact_is_integer(Exact a) { return a.den.n == 1 && a.den.d[0] == 1; }
bool exact_is_neg(Exact a) { return a.num.neg || (a.num.n == 0 && a.negz); }

/* The sign bit an IEEE 754 value would have: zeros carry theirs in negz. */
static bool sign_of(Exact a)
{
    return a.num.n ? a.num.neg : a.is_float && a.negz;
}

/* Gives a float zero result its IEEE 754 sign. */
static void zero_sign(Exact *r, bool neg)
{
    r->negz = r->is_float && r->num.n == 0 && neg;
}

static bool cross(Compiler *c, Exact a, Exact b, Big *x, Big *y)
{
    return big_mul(c, a.num, b.den, x) && big_mul(c, b.num, a.den, y);
}

int exact_cmp(Compiler *c, Exact a, Exact b)
{
    Big x, y;
    if (!cross(c, a, b, &x, &y))
        return 0;
    return big_cmp(x, y);
}

bool exact_add(Compiler *c, Exact a, Exact b, Exact *out)
{
    bool fl = a.is_float || b.is_float;
    if (!fl) {
        Big s;
        if (!big_add(c, a.num, b.num, &s))
            return false;
        *out = exact_int(s);
        return true;
    }
    Big x, y, s, d;
    if (!cross(c, a, b, &x, &y) || !big_add(c, x, y, &s) || !big_mul(c, a.den, b.den, &d))
        return false;
    if (!make_ratio(c, true, s, d, out))
        return false;
    /* An exact zero sum is -0.0 only when both operands are -0.0. */
    zero_sign(out, a.num.n == 0 && b.num.n == 0 && sign_of(a) && sign_of(b));
    return true;
}

Exact exact_neg(Exact a)
{
    a.num.neg = !a.num.neg && a.num.n != 0;
    if (a.num.n == 0 && a.is_float)
        a.negz = !a.negz;
    return a;
}

bool exact_sub(Compiler *c, Exact a, Exact b, Exact *out)
{
    return exact_add(c, a, exact_neg(b), out);
}

bool exact_mul(Compiler *c, Exact a, Exact b, Exact *out)
{
    bool fl = a.is_float || b.is_float;
    Big n, d;
    if (!big_mul(c, a.num, b.num, &n))
        return false;
    if (!fl) {
        *out = exact_int(n);
        return true;
    }
    if (!big_mul(c, a.den, b.den, &d))
        return false;
    if (!make_ratio(c, true, n, d, out))
        return false;
    zero_sign(out, sign_of(a) != sign_of(b));
    return true;
}

bool exact_div(Compiler *c, Exact a, Exact b, Exact *out)
{
    if (b.num.n == 0)
        return false;
    if (!a.is_float && !b.is_float) {
        Big q;
        if (!big_divmod(c, a.num, b.num, &q, NULL))
            return false;
        *out = exact_int(q);
        return true;
    }
    Big n, d;
    if (!big_mul(c, a.num, b.den, &n) || !big_mul(c, a.den, b.num, &d))
        return false;
    if (!make_ratio(c, true, n, d, out))
        return false;
    zero_sign(out, sign_of(a) != sign_of(b));
    return true;
}

bool exact_trunc(Compiler *c, Exact a, Big *out)
{
    return big_divmod(c, a.num, a.den, out, NULL);
}

bool exact_rem(Compiler *c, Exact a, Exact b, Exact *out)
{
    if (b.num.n == 0)
        return false;
    if (!a.is_float && !b.is_float) {
        Big r;
        if (!big_divmod(c, a.num, b.num, NULL, &r))
            return false;
        *out = exact_int(r);
        return true;
    }
    Exact q, t;
    Big qi;
    if (!exact_div(c, a, b, &q) || !exact_trunc(c, q, &qi))
        return false;
    if (!exact_mul(c, exact_int(qi), b, &t) || !exact_sub(c, a, t, out))
        return false;
    out->is_float = true;
    zero_sign(out, sign_of(a));     /* fmod's zero has the sign of a */
    return true;
}

/* Rounds |a| to `mant` bits: returns q and e with |a| ~ q * 2^e. */
static bool round_parts(Compiler *c, Exact a, int mant, int emin, Big *q, long *e)
{
    Big n = a.num, d = a.den;
    n.neg = false;
    /* Choose e so that 2^(mant-1) <= n / (d * 2^e) < 2^mant. */
    long en = (long)big_bitlen(n), ed = (long)big_bitlen(d);
    long ex = en - ed - mant;
    /* n/d is in [2^(en-ed-1), 2^(en-ed+1)), so the quotient below has
     * mant or mant+1 bits; adjust after dividing. */
    long lowest = (long)emin - (mant - 1);      /* exponent of the smallest subnormal */
    if (ex < lowest)
        ex = lowest;
    for (int attempt = 0; attempt < 2; attempt++) {
        Big nn = n, dd = d;
        if (ex < 0) {
            if (!big_shl(c, nn, (uint64_t)-ex, &nn))
                return false;
        } else if (ex > 0) {
            if (!big_shl(c, dd, (uint64_t)ex, &dd))
                return false;
        }
        Big qq, rr;
        if (!big_divmod(c, nn, dd, &qq, &rr))
            return false;
        if (big_bitlen(qq) > (uint32_t)mant) {
            ex++;
            continue;
        }
        /* Round half to even: compare 2r with dd. */
        Big r2;
        if (!big_shl(c, rr, 1, &r2))
            return false;
        int cmp = big_cmp(r2, dd);
        bool odd = qq.n && (qq.d[0] & 1);
        if (cmp > 0 || (cmp == 0 && odd)) {
            if (!big_add(c, qq, big_one(c), &qq))
                return false;
            if (big_bitlen(qq) > (uint32_t)mant) {
                if (!big_shr(c, qq, 1, &qq))
                    return false;
                ex++;
            }
        }
        *q = qq;
        *e = ex;
        return true;
    }
    return false;
}

bool exact_round(Compiler *c, Exact a, int mant, int emin, int emax, double *out)
{
    if (a.num.n == 0) {
        *out = a.is_float && a.negz ? -0.0 : 0.0;
        return true;
    }
    Big q;
    long e;
    if (!round_parts(c, a, mant, emin, &q, &e))
        return false;
    if (q.n == 0) {
        *out = a.num.neg ? -0.0 : 0.0;
        return true;
    }
    /* The value q * 2^e is finite when below 2^(emax+1). */
    if ((long)big_bitlen(q) + e > (long)emax + 1)
        return false;
    unsigned __int128 m = 0;
    big_to_u128(q, &m);
    double v = ldexp((double)(uint64_t)m, (int)e);
    *out = a.num.neg ? -v : v;
    return true;
}

bool exact_round_is_exact(Compiler *c, Exact a, int mant, int emin, int emax)
{
    if (a.num.n == 0)
        return true;
    Big q;
    long e;
    if (!round_parts(c, a, mant, emin, &q, &e))
        return false;
    if ((long)big_bitlen(q) + e > (long)emax + 1)
        return false;
    Exact back;
    Big num = q, den = big_one(c);
    if (e > 0 && !big_shl(c, num, (uint64_t)e, &num))
        return false;
    if (e < 0 && !big_shl(c, den, (uint64_t)-e, &den))
        return false;
    num.neg = a.num.neg && num.n;
    if (!make_ratio(c, true, num, den, &back))
        return false;
    return big_cmp(back.num, a.num) == 0 && big_cmp(back.den, a.den) == 0;
}

const char *exact_text(Compiler *c, Exact a)
{
    char buf[64];
    unsigned __int128 m;
    if (exact_is_integer(a) && big_to_u128(a.num, &m) && m <= UINT64_MAX) {
        snprintf(buf, sizeof buf, "%s%llu", a.num.neg ? "-" : "", (unsigned long long)m);
    } else if (exact_is_integer(a)) {
        /* Too long to print: its magnitude, such as `about 1e+300` for the
         * constant 1e300. */
        double d;
        if (exact_round(c, a, 53, -1022, 1023, &d))
            snprintf(buf, sizeof buf, "about %.6g", d);
        else
            snprintf(buf, sizeof buf, "a %s%u-bit integer", a.num.neg ? "negative " : "", big_bitlen(a.num));
    } else {
        double d;
        if (exact_round(c, a, 53, -1022, 1023, &d))
            snprintf(buf, sizeof buf, "%.17g", d);
        else
            snprintf(buf, sizeof buf, "%s", a.num.neg ? "a very large negative number" : "a very large number");
    }
    return arena_strndup(&c->arena, buf, strlen(buf));
}
