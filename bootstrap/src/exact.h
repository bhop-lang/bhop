/* Exact arithmetic for constant expressions (spec 2.7, 5.9; DESIGN.md 4.3):
 * arbitrary-precision integers and exact rationals.
 *
 * Untyped constants are evaluated exactly: integer constants as big
 * integers, floating-point constants as rationals (`0.1` is 1/10). Only the
 * final value is rounded or range-checked, when it meets its type. Numbers
 * live in the compiler's arena and are never modified after creation.
 *
 * The language bounds every value of an untyped constant expression (2.7):
 * integers below 2^512 in magnitude, float numerators and denominators
 * below 2^2048 (EXACT_INT_BITS, EXACT_FLOAT_BITS, exact_within_bounds).
 * The checker tests each literal and each operation's result against them
 * (`constant-too-large`), so the operands of every operation are bounded
 * and no result exceeds about 4100 bits. EXACT_MAX_LIMBS is only an
 * internal guard, for the digits of a literal before it is reduced. */
#ifndef BHOPC_EXACT_H
#define BHOPC_EXACT_H

#include "compiler.h"

#define EXACT_MAX_LIMBS 8192    /* 262144 bits */
#define EXACT_INT_BITS 512
#define EXACT_FLOAT_BITS 2048

/* A big integer: sign and magnitude, 32-bit limbs, least significant
 * first, no leading zero limbs. Zero has n == 0 and neg == false. */
typedef struct Big {
    bool neg;
    uint32_t n;
    const uint32_t *d;
} Big;

/* An exact number: an integer constant (den == 1, is_float false) or a
 * floating-point constant (a rational num/den in lowest terms, den > 0). */
typedef struct Exact {
    bool is_float;
    Big num, den;
    /* A float zero with a negative sign (2.7): `-0.0`, or an operation
     * whose exact result is zero and whose IEEE 754 result would be -0.0.
     * Only set when num is zero and is_float. */
    bool negz;
} Exact;

Big big_from_u128(Compiler *c, bool neg, unsigned __int128 mag);
/* The magnitude if it fits in 128 bits. */
bool big_to_u128(Big a, unsigned __int128 *mag);
bool big_is_zero(Big a);
int big_cmp(Big a, Big b);
uint32_t big_bitlen(Big a);
/* Each returns false when the result would exceed EXACT_MAX_LIMBS, or on
 * division by zero. */
bool big_add(Compiler *c, Big a, Big b, Big *out);
bool big_sub(Compiler *c, Big a, Big b, Big *out);
bool big_mul(Compiler *c, Big a, Big b, Big *out);
/* Truncating division: q = trunc(a / b), r = a - q * b. */
bool big_divmod(Compiler *c, Big a, Big b, Big *q, Big *r);
bool big_shl(Compiler *c, Big a, uint64_t s, Big *out);
/* Floor of a / 2^s (an arithmetic shift). */
bool big_shr(Compiler *c, Big a, uint64_t s, Big *out);
/* & | ^ on the infinite two's complement representation. op: '&' '|' '^'. */
bool big_bitop(Compiler *c, char op, Big a, Big b, Big *out);
/* The integer value of a digit string in `base`, ignoring `_`. */
bool big_parse(Compiler *c, const char *s, size_t len, unsigned base, Big *out);

/* ---- Exact numbers -------------------------------------------------------- */

Exact exact_int(Big v);
Exact exact_from_u128(Compiler *c, bool neg, unsigned __int128 mag);
/* Parses a floating-point literal's spelling (2.7): decimal with `.`
 * and/or an exponent, or hexadecimal `0x1.8p3`. */
bool exact_parse_float(Compiler *c, const char *s, size_t len, Exact *out);
/* The exact value of a finite double. */
Exact exact_from_double(Compiler *c, double v);
bool exact_is_integer(Exact a);
/* Whether a lies within the bounds of 2.7: an integer constant of
 * magnitude below 2^512, a float whose numerator and denominator are below
 * 2^2048. */
bool exact_within_bounds(Exact a);         /* den == 1 (integer valued) */
bool exact_is_neg(Exact a);
int exact_cmp(Compiler *c, Exact a, Exact b);
/* Arithmetic. If either operand is a float the result is a float; integer
 * `/` and `%` truncate (5.3). Float `%` is fmod's: a - trunc(a/b) * b.
 * They return false on overflow of the size limit or division by zero. */
bool exact_add(Compiler *c, Exact a, Exact b, Exact *out);
bool exact_sub(Compiler *c, Exact a, Exact b, Exact *out);
bool exact_mul(Compiler *c, Exact a, Exact b, Exact *out);
bool exact_div(Compiler *c, Exact a, Exact b, Exact *out);
bool exact_rem(Compiler *c, Exact a, Exact b, Exact *out);
Exact exact_neg(Exact a);
/* Truncation toward zero of a rational to an integer. */
bool exact_trunc(Compiler *c, Exact a, Big *out);

/* Rounds to the nearest value of a binary floating-point format with
 * `mant` significand bits (including the implicit one) and normal
 * exponents emin..emax, ties to even, with subnormals. Sets *out to the
 * value as a double (exact for f64 and every narrower format). Returns
 * false if the rounded value is infinite. */
bool exact_round(Compiler *c, Exact a, int mant, int emin, int emax, double *out);
/* Whether the rounded value equals `a` exactly. */
bool exact_round_is_exact(Compiler *c, Exact a, int mant, int emin, int emax);

/* A short decimal rendering for messages, or a description such as "a
 * 130-bit integer" when the value has too many digits. */
const char *exact_text(Compiler *c, Exact a);

#endif
