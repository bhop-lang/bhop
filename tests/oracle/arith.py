#!/usr/bin/env python3
"""Arithmetic oracle: a reference model of BunnyHopper's scalar arithmetic.

Bootstrap plan 4.4, milestone 2. The model is written from the specification
alone, in plain Python with exact integers, and covers:

- integer `+ - * / %` and unary `-`, with their traps (spec 5.3);
- the wrapping operators `+% -% *%` (5.3);
- `~ & | ^` (5.2; two's complement representation, 3.2) and the shifts
  `<< >>` with a right operand of any integer type (5.3);
- the comparisons `== != < <= > >=` (5.4);
- `as` between all integer widths, `bool` to integer, integer to `f32` and
  `f64`, `f32` and `f64` to integer, and `char` to and from every integer
  type (5.6);
- `f16` and `bf16` (3.2): `+ - * / %` and unary `-`, each computed exactly
  and rounded to the type, ties to even, with IEEE 754 infinities, NaN and
  signed zeros (5.3); comparisons (5.4); `as` to and from every integer
  type and between every two float types (5.6);
- the default `{}` form of `f16`, `bf16`, `f32` and `f64` values, NaN of
  either sign included (docs/std.md 5);
- evaluation order of operands, arguments, composite literal elements and
  assignments (5.1).

It generates BunnyHopper programs together with the expected standard error
(`kprint` output, in the default `{}` forms of docs/std.md section 5), exit
status, and panic kind and line (docs/test-contract.md section 2), builds them
with `bhopc build`, runs them and compares. Cases that do not trap are batched
many per program, each printing one tagged line; each trapping case gets a
program of its own, since a panic ends the program.

    python3 tests/oracle/arith.py [--compiler PATH] [--seed N] [--count N]
        [--jobs N] [--keep DIR] [--self-check]

--self-check validates the model without bhopc: integer cases (results and
trap predictions) against C compiled with the system `cc` (`__int128`,
unsigned arithmetic, `__builtin_*_overflow`), float-to-integer and
integer-to-float conversions against C's `long double` and `%a`, `f16` and
`bf16` arithmetic and conversions against C's `_Float16` and `__bf16` (gcc
or clang; each computed so that C rounds once, or twice where that is
provably the same), `f16` rounding against Python's struct 'e', the float
formatter against Python's `repr` (f64), the shortest-round-trip property,
and every expected float output against a shortest-decimal search in C
(glibc printf/strtof/strtod); integer -> char against Python's UTF-8 encoder; that each
argument's BunnyHopper text denotes the value the model used, that each
predicted panic line holds the failing operation (test contract 2) and that
each panic kind's row in docs/diagnostics.md names it; and that every
generated BunnyHopper program parses with `bhopc check --stop-after=parse`.

What it leaves out, and the decided rules it relies on, are listed in
EXCLUDED below; every case has exactly one expected output.
"""

import argparse
import concurrent.futures
import math
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from fractions import Fraction

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                     "..", ".."))
DEFAULT_COMPILER = os.path.join(ROOT, "bootstrap", "build", "bhopc")
RUN_TIMEOUT = 10.0     # docs/test-contract.md 3: a run is killed after 10 s
BUILD_TIMEOUT = 300.0
BATCH = 400            # non-trapping cases per program

EXCLUDED = """\
What the generator leaves out, and the decisions it relies on:

1. Unary `-` on an unsigned operand is a compile-time error
   (`invalid-operand-type`, 5.3), not run-time arithmetic. Not generated;
   the conformance tests cover it.
2. Operands of two different types are a compile-time error (3.10, 5.3).
   Not generated.
3. Programs that do not build in general: the oracle generates only valid
   programs and compares what they compute and print.

Decided rules the model applies (spec 2.7, 5.3, 5.6, std.md 5, test contract
2), listed because each was once an exclusion:

- `MIN % -1` traps with `integer-overflow`, like `MIN / -1` (5.3).
- Float -> integer truncates toward zero first, then checks the range
  (5.6): `-0.5 as u8` is 0 and `255.5 as u8` is 255.
- Integer -> float rounds to nearest, ties to even, never traps; a `u128`
  too large for `f32` becomes `inf` (5.6).
- `isize` and `usize` are 64 bits (test contract 2).
- A float prints the nearest of the shortest decimals that read back, laid
  out as Python's `repr` lays out that decimal (std.md 5); every NaN prints
  `nan`, whatever its sign.
- `char` converts to every integer type, range-checked, and every integer
  type converts to `char`, trapping when the value is not a Unicode scalar
  value (5.6).
- Elements of composite literals are evaluated left to right, struct fields
  in written order (5.1).
- The column of a panic location is not compared (test contract 2).
- Bitwise `& | ^ ~` act on the two's complement representation of operands
  of one integer type (5.3).
- Untyped constant expressions are evaluated exactly (2.7), so a type's
  minimum is written as a negative literal (`-128` as an `i8`).
- `f16` and `bf16` follow IEEE 754 like `f32` and `f64` (3.2, 5.3): every
  operation is rounded once to the operands' type, ties to even, and
  overflows to infinity; `bf16` has subnormals. Float -> float rounds to
  nearest, ties to even (5.6, 5.3).
- Of two shortest decimals equally near the value, the one whose last
  digit is even prints (std.md 5: the `f16` 384.75 prints `384.8`).
"""


# ---------------------------------------------------------------------------
# Types (spec 3.2)

class IntType:
    def __init__(self, name, bits, signed):
        self.name, self.bits, self.signed = name, bits, signed
        if signed:
            self.min, self.max = -(1 << (bits - 1)), (1 << (bits - 1)) - 1
        else:
            self.min, self.max = 0, (1 << bits) - 1

    def fits(self, v):
        return self.min <= v <= self.max

    def wrap(self, v):
        """Two's complement reduction to this type (5.3 `+% -% *%`)."""
        v &= (1 << self.bits) - 1
        if self.signed and v >> (self.bits - 1):
            v -= 1 << self.bits
        return v


# 3.2; isize and usize are 64 bits on every target the tests run on
# (test contract 2).
INT_TYPES = [IntType(n, b, s) for n, b, s in [
    ("i8", 8, True), ("i16", 16, True), ("i32", 32, True), ("i64", 64, True),
    ("i128", 128, True), ("isize", 64, True),
    ("u8", 8, False), ("u16", 16, False), ("u32", 32, False), ("u64", 64, False),
    ("u128", 128, False), ("usize", 64, False)]]
INT = {t.name: t for t in INT_TYPES}


class FloatType:
    def __init__(self, name, mant, emin, emax):
        # mant: significand bits including the hidden bit; normal exponents
        # emin..emax for values 1.m * 2^e (IEEE 754 binary32/binary64, 3.2).
        self.name, self.mant, self.emin, self.emax = name, mant, emin, emax
        self.max = Fraction((1 << mant) - 1) * Fraction(2) ** (emax - mant + 1)


F32 = FloatType("f32", 24, -126, 127)
F64 = FloatType("f64", 53, -1022, 1023)
# 3.2: `f16` is IEEE 754 binary16; `bf16` is bfloat16, the binary32 exponent
# range with an 8-bit significand. Both have subnormals, infinities and NaN
# like the other IEEE 754 formats (5.3: IEEE 754 arithmetic).
F16 = FloatType("f16", 11, -14, 15)
BF16 = FloatType("bf16", 8, -126, 127)
FLOAT = {"f32": F32, "f64": F64, "f16": F16, "bf16": BF16}
HALF = {"f16": F16, "bf16": BF16}


def round_to_float(q, ft):
    """Round the exact rational q to the nearest value of ft, ties to even
    (5.3: IEEE 754, round-to-nearest-even; 5.6: integer -> float rounds to
    nearest). Returns a Python float (exact for f32 values), or +-inf."""
    q = Fraction(q)
    if q == 0:
        return 0.0
    sign = -1 if q < 0 else 1
    a = abs(q)
    e = a.numerator.bit_length() - a.denominator.bit_length()
    if Fraction(2) ** e > a:
        e -= 1
    # now 2^e <= a < 2^(e+1)
    e = max(e, ft.emin)                      # subnormals share emin's quantum
    quantum = Fraction(2) ** (e - ft.mant + 1)
    n = a / quantum
    m = n.numerator // n.denominator
    rem = n - m
    if rem > Fraction(1, 2) or (rem == Fraction(1, 2) and m % 2 == 1):
        m += 1
    r = m * quantum
    if r > ft.max:
        return sign * math.inf
    return float(sign * r)


def is_float_value(x, ft):
    return math.isnan(x) or math.isinf(x) or round_to_float(Fraction(x), ft) == x


# ---------------------------------------------------------------------------
# Default {} forms (docs/std.md 5)

def shortest_candidates(x, ft):
    """The decimals (digits, decpt), with value 0.digits * 10^decpt, of the
    least number of digits that round back to x in ft (std.md 5: "the
    shortest decimal that reads back as the same value of its type"),
    nearest first. Often more than one has that length (5e-324 could be 3e-324
    up to 7e-324); std.md 5 prints the nearest."""
    q = Fraction(abs(x))
    # a decimal exponent k with 10^(k-1) <= q < 10^k
    k = len(str(q.numerator // q.denominator)) if q >= 1 else 0
    while Fraction(10) ** k <= q:
        k += 1
    while k > -400 and Fraction(10) ** (k - 1) > q:
        k -= 1
    for p in range(1, 40):
        scale = Fraction(10) ** (p - k)          # q * scale has p integer digits
        s = q * scale
        lo = s.numerator // s.denominator
        # the decimals of p digits that read back form an interval around s
        good = []
        for c in range(max(1, lo - 10), lo + 12):
            if round_to_float(Fraction(c) / scale, ft) == abs(x):
                good.append(c)
        if good:
            good.sort(key=lambda c: (abs(Fraction(c) - s), c % 2))
            out = []
            for c in good:
                digits = str(c)
                decpt = k + (len(digits) - p)        # c may have p+1 digits
                out.append((digits.rstrip("0") or "0", decpt))
            return out
    raise AssertionError("no shortest form for %r" % x)


def shortest_digits(x, ft):
    """The nearest of the shortest decimals (what Python's repr prints)."""
    return shortest_candidates(x, ft)[0]


def layout(neg, digits, decpt, fixed):
    sign = "-" if neg else ""
    if fixed:
        if decpt <= 0:
            body = "0." + "0" * (-decpt) + digits
        elif decpt >= len(digits):
            body = digits + "0" * (decpt - len(digits)) + ".0"
        else:
            body = digits[:decpt] + "." + digits[decpt:]
    else:
        exp = decpt - 1
        body = digits[0] + ("." + digits[1:] if len(digits) > 1 else "")
        body += "e" + ("-" if exp < 0 else "+") + "%02d" % abs(exp)
    return sign + body


def format_float(x, ft):
    """std.md 5: the forms x may print as. The nearest of the
    shortest decimals that read back, laid out as Python's repr lays out
    that decimal: fixed notation when its exponent puts it in
    [1e-4, 1e16), else scientific. Every NaN prints `nan`."""
    if math.isnan(x):
        return ["nan"]
    if math.isinf(x):
        return ["inf" if x > 0 else "-inf"]
    if x == 0:
        return ["-0.0" if math.copysign(1.0, x) < 0 else "0.0"]
    # shortest_candidates puts the nearest first, and of two equally near
    # (f16 384.75: 384.7 and 384.8) the one with the even last digit
    # (std.md 5).
    digits, decpt = shortest_candidates(x, ft)[0]
    return [layout(x < 0, digits, decpt, -4 < decpt <= 16)]


def format_value(v, ty):
    """The printed form of v, in a list of one."""
    if ty == "bool":
        return ["true" if v else "false"]
    if ty in FLOAT:
        return format_float(v, FLOAT[ty])
    return [str(v)]


# ---------------------------------------------------------------------------
# The model. Each function returns ("ok", value) or ("trap", kind, reason),
# or None for a case the generator leaves out (EXCLUDED).

def ok(v):
    return ("ok", v)


def trap(kind, reason):
    return ("trap", kind, reason)


def trunc_div(a, b):
    """5.3: integer `/` truncates toward zero."""
    q = abs(a) // abs(b)
    return q if (a < 0) == (b < 0) else -q


def m_add(t, a, b):          # 5.3: `+` traps on overflow
    r = a + b
    return ok(r) if t.fits(r) else trap("integer-overflow", "pos" if r > 0 else "neg")


def m_sub(t, a, b):          # 5.3: `-` traps on overflow
    r = a - b
    return ok(r) if t.fits(r) else trap("integer-overflow", "pos" if r > 0 else "neg")


def m_mul(t, a, b):          # 5.3: `*` traps on overflow
    r = a * b
    return ok(r) if t.fits(r) else trap("integer-overflow", "pos" if r > 0 else "neg")


def m_div(t, a, b):
    if b == 0:               # 5.3: `/` by zero traps
        return trap("division-by-zero", "zero")
    q = trunc_div(a, b)
    if not t.fits(q):        # 5.3: MIN / -1 traps (diagnostics.md: integer-overflow)
        return trap("integer-overflow", "min-neg1")
    return ok(q)


def m_rem(t, a, b):
    if b == 0:               # 5.3: `%` by zero traps
        return trap("division-by-zero", "zero")
    if not t.fits(trunc_div(a, b)):      # 5.3: MIN % -1 traps (integer-overflow)
        return trap("integer-overflow", "min-neg1")
    return ok(a - b * trunc_div(a, b))   # 5.3: sign of the left operand


def m_wadd(t, a, b):         # 5.3: `+%` wraps (two's complement)
    return ok(t.wrap(a + b))


def m_wsub(t, a, b):
    return ok(t.wrap(a - b))


def m_wmul(t, a, b):
    return ok(t.wrap(a * b))


def m_neg(t, a):
    if not t.signed:
        return None          # EXCLUDED 1: a compile-time error
    r = -a                   # 5.3: unary `-` of MIN traps
    return ok(r) if t.fits(r) else trap("integer-overflow", "min")


def m_not(t, a):             # 5.2 `~`, on the two's complement form (3.2)
    return ok(t.wrap(~a))


def m_and(t, a, b):
    return ok(t.wrap(a & b))


def m_or(t, a, b):
    return ok(t.wrap(a | b))


def m_xor(t, a, b):
    return ok(t.wrap(a ^ b))


def shift_amount_check(t, n):
    # 5.3: the right operand may have any integer type; a negative amount, or
    # one at least the bit width of the left operand, traps.
    if n < 0:
        return trap("shift-out-of-range", "neg")
    if n >= t.bits:
        return trap("shift-out-of-range", "width")
    return None


def m_shl(t, a, n):
    bad = shift_amount_check(t, n)
    if bad:
        return bad
    # 5.3: within range, `<<` shifts bits out without trapping, including into
    # and out of the sign bit.
    return ok(t.wrap(a << n))


def m_shr(t, a, n):
    bad = shift_amount_check(t, n)
    if bad:
        return bad
    # 5.3: `>>` on a signed type is an arithmetic shift (Python's >> on a
    # negative int is exactly that); on an unsigned value it shifts in zeros.
    return ok(a >> n)


CMP = {"eq": ("==", lambda a, b: a == b), "ne": ("!=", lambda a, b: a != b),
       "lt": ("<", lambda a, b: a < b), "le": ("<=", lambda a, b: a <= b),
       "gt": (">", lambda a, b: a > b), "ge": (">=", lambda a, b: a >= b)}


def m_conv_int(src, dst, a):
    # 5.6: integer -> integer is exact when dst holds the value, else traps.
    if dst.fits(a):
        return ok(a)
    return trap("conversion-out-of-range", "above" if a > dst.max else "below")


def m_conv_bool(dst, b):     # 5.6: false is 0, true is 1
    return ok(1 if b else 0)


def m_int_to_float(src, ft, a):
    # 5.6: rounds to nearest, ties to even, never traps; a value too large
    # for the type becomes inf
    return ok(round_to_float(Fraction(a), ft))


def m_float_to_int(ft, dst, x):
    # 5.6: float -> integer truncates toward zero, then traps if the result
    # is out of range; traps on NaN.
    if math.isnan(x):
        return trap("conversion-out-of-range", "nan")
    if math.isinf(x):
        return trap("conversion-out-of-range", "inf" if x > 0 else "-inf")
    t = math.trunc(Fraction(x))
    if dst.fits(t):
        return ok(t)
    return trap("conversion-out-of-range", "above" if t > 0 else "below")


def m_int_to_char(a):
    # 5.6: integer -> char traps if the value is not a Unicode scalar value;
    # char -> u32 is then the value.
    if a < 0 or a > 0x10FFFF or 0xD800 <= a <= 0xDFFF:
        return trap("conversion-out-of-range",
                    "below" if a < 0 else "above" if a > 0x10FFFF else "surrogate")
    return ok(a)


def m_char_to_int(dst, a):
    # 5.6: char -> integer is the scalar value, range-checked like
    # integer -> integer.
    if dst.fits(a):
        return ok(a)
    return trap("conversion-out-of-range", "above")


def m_identity(x):
    # docs/std.md 5: a float passed through and printed with {}
    return ok(x)


# Floating-point arithmetic of `f16` and `bf16` (5.3 Floating point): IEEE 754
# with round-to-nearest-even, each operation computed exactly and rounded to
# the operands' type, never through a wider type; never traps. Values are
# Python floats, which hold every f16 and bf16 value exactly.

def round_signed(q, ft, neg):
    """q rounded to ft; a result that rounds to zero keeps the sign of the
    exact value (IEEE 754 6.3)."""
    r = round_to_float(q, ft)
    return -0.0 if r == 0 and neg else r


def is_neg(x):
    return math.copysign(1.0, x) < 0


def f_add(ft, a, b):
    if math.isnan(a) or math.isnan(b):
        return ok(math.nan)
    if math.isinf(a) or math.isinf(b):
        if math.isinf(a) and math.isinf(b) and a != b:
            return ok(math.nan)                  # inf + -inf
        return ok(a if math.isinf(a) else b)
    q = Fraction(a) + Fraction(b)
    if q == 0:
        # an exact zero sum is +0 under round to nearest, except -0 + -0
        return ok(-0.0 if a == 0 and b == 0 and is_neg(a) and is_neg(b) else 0.0)
    return ok(round_signed(q, ft, q < 0))


def f_sub(ft, a, b):
    return f_add(ft, a, -b)                      # IEEE 754: x - y is x + (-y)


def f_mul(ft, a, b):
    neg = is_neg(a) != is_neg(b)
    if math.isnan(a) or math.isnan(b):
        return ok(math.nan)
    if math.isinf(a) or math.isinf(b):
        if a == 0 or b == 0:
            return ok(math.nan)                  # inf * 0
        return ok(-math.inf if neg else math.inf)
    return ok(round_signed(Fraction(a) * Fraction(b), ft, neg))


def f_div(ft, a, b):
    neg = is_neg(a) != is_neg(b)
    if math.isnan(a) or math.isnan(b) or (math.isinf(a) and math.isinf(b)) or (a == 0 and b == 0):
        return ok(math.nan)
    if math.isinf(a) or b == 0:                  # 5.3: division by zero does not trap
        return ok(-math.inf if neg else math.inf)
    if math.isinf(b):
        return ok(-0.0 if neg else 0.0)
    return ok(round_signed(Fraction(a) / Fraction(b), ft, neg))


def f_rem(ft, a, b):
    # 5.3: the remainder of division truncated toward zero, with the sign of
    # the left operand (C's fmod); exact, so no rounding
    if math.isnan(a) or math.isnan(b) or math.isinf(a) or b == 0:
        return ok(math.nan)
    if math.isinf(b):
        return ok(a)
    qa, qb = Fraction(a), Fraction(b)
    r = qa - qb * math.trunc(qa / qb)
    if r == 0:
        return ok(-0.0 if is_neg(a) else 0.0)
    assert round_to_float(r, ft) == float(r)
    return ok(float(r))


def f_neg(ft, a):
    return ok(-a)


def m_float_to_float(ft, x):
    # 5.6: float -> float rounds to nearest (ties to even, 5.3); NaN stays
    # NaN, infinities and signed zeros are kept, and a finite value too large
    # for the type rounds to infinity
    if math.isnan(x) or math.isinf(x) or x == 0:
        return ok(x)
    return ok(round_signed(Fraction(x), ft, x < 0))


def float_from_bits(ft, bits):
    """The value of the bit pattern `bits` of ft (f16 through struct 'e',
    bf16 as the upper half of an f32)."""
    if ft is F16:
        return struct.unpack("<e", struct.pack("<H", bits & 0xFFFF))[0]
    if ft is BF16:
        return struct.unpack("<f", struct.pack("<I", (bits & 0xFFFF) << 16))[0]
    if ft is F32:
        return struct.unpack("<f", struct.pack("<I", bits & 0xFFFFFFFF))[0]
    return struct.unpack("<d", struct.pack("<Q", bits & (2 ** 64 - 1)))[0]


def random_bits_float(rng, ft):
    return float_from_bits(ft, rng.getrandbits({F16: 16, BF16: 16, F32: 32, F64: 64}[ft]))


# ---------------------------------------------------------------------------
# Cases

FBINOPS = {
    "add": ("+", f_add), "sub": ("-", f_sub), "mul": ("*", f_mul),
    "div": ("/", f_div), "rem": ("%", f_rem),
}
FUNOPS = {"neg": ("-", f_neg)}
BINOPS = {
    "add": ("+", m_add), "sub": ("-", m_sub), "mul": ("*", m_mul),
    "div": ("/", m_div), "rem": ("%", m_rem),
    "wadd": ("+%", m_wadd), "wsub": ("-%", m_wsub), "wmul": ("*%", m_wmul),
    "and": ("&", m_and), "or": ("|", m_or), "xor": ("^", m_xor),
}
UNOPS = {"neg": ("-", m_neg), "not": ("~", m_not)}
SHIFTS = {"shl": ("<<", m_shl), "shr": (">>", m_shr)}
SPEC = {
    "add": "5.3 Arithmetic (Integer overflow)", "sub": "5.3 Arithmetic (Integer overflow)",
    "mul": "5.3 Arithmetic (Integer overflow)", "div": "5.3 Arithmetic (Integer overflow)",
    "rem": "5.3 Arithmetic (Integer overflow)", "wadd": "5.3 Arithmetic (Integer overflow)",
    "wsub": "5.3 Arithmetic (Integer overflow)", "wmul": "5.3 Arithmetic (Integer overflow)",
    "neg": "5.3 Arithmetic (Integer overflow)", "not": "5.2 Operator precedence; 3.2",
    "and": "5.2 Operator precedence; 3.2", "or": "5.2 Operator precedence; 3.2",
    "xor": "5.2 Operator precedence; 3.2",
    "shl": "5.3 Arithmetic (Integer overflow)", "shr": "5.3 Arithmetic (Integer overflow)",
    "cmp": "5.4 Comparison and logic", "conv": "5.6 Conversions",
    "fmt": "12.7 Kernel output: kprint; docs/std.md 5 Formatting",
}


def spec_of(c):
    if c.kind in ("fbin", "fun"):
        return "5.3 Arithmetic (Floating point)"
    return SPEC[c.kind if c.kind in ("conv", "cmp", "fmt") else c.op]


class Case:
    """One operation applied to literal operands.

    kind: "bin", "un", "shift", "cmp", "conv", "fmt", and "fbin" and "fun"
    for floating-point binary and unary operators; op: the model's name;
    tys: operand type names, rty: result type name; args: Python values.
    """

    def __init__(self, kind, op, tys, rty, args, outcome):
        self.kind, self.op, self.tys, self.rty = kind, op, tys, rty
        self.args, self.outcome = args, outcome
        self.id = None

    @property
    def traps(self):
        return self.outcome[0] == "trap"

    def helper_name(self):
        return "%s_%s" % (self.op, "_".join(self.tys + [self.rty]))

    def is_integer(self):
        return all(t in INT for t in self.tys + [self.rty]) or (
            self.kind == "cmp" and self.tys[0] in INT)

    def describe(self):
        a = ", ".join("%s: %s = %s" % (n, t, fmt_py(v, t))
                      for n, t, v in zip("ab", self.tys, self.args))
        return "%s   [%s]" % (expr_text(self), a)

    def trap_key(self):
        # Trapping cases with the same key test the same rule; one program
        # each is enough for the boundary set.
        if self.kind == "shift":
            # the amount's type matters, and so does whether the amount
            # would pass the check after truncation to 8, 32 or 64 bits
            n = self.args[1]
            return (self.op, self.tys[0], self.tys[1], self.outcome[2],
                    n % 256 < INT[self.tys[0]].bits, n % (1 << 32) < INT[self.tys[0]].bits,
                    n % (1 << 64) < INT[self.tys[0]].bits)
        return (self.op, tuple(self.tys), self.rty, self.outcome[2])


def fmt_py(v, ty):
    if ty in FLOAT:
        return repr(v) if not (v == 0 and math.copysign(1, v) < 0) else "-0.0"
    if ty == "bool":
        return "true" if v else "false"
    return str(v)


def expr_text(c):
    if c.kind == "bin":
        return "a %s b" % BINOPS[c.op][0]
    if c.kind == "fbin":
        return "a %s b" % FBINOPS[c.op][0]
    if c.kind == "fun":
        return "%sa" % FUNOPS[c.op][0]
    if c.kind == "un":
        return "%sa" % UNOPS[c.op][0]
    if c.kind == "shift":
        return "a %s b" % SHIFTS[c.op][0]
    if c.kind == "cmp":
        return "a %s b" % CMP[c.op][0]
    if c.op == "char":
        return "(a as char) as u32"
    if c.kind == "fmt":
        return "a"
    return "a as %s" % c.rty


def evaluate(kind, op, tys, rty, args):
    if kind == "bin":
        return BINOPS[op][1](INT[tys[0]], *args)
    if kind == "fbin":
        return FBINOPS[op][1](FLOAT[tys[0]], *args)
    if kind == "fun":
        return FUNOPS[op][1](FLOAT[tys[0]], *args)
    if kind == "un":
        return UNOPS[op][1](INT[tys[0]], *args)
    if kind == "shift":
        return SHIFTS[op][1](INT[tys[0]], *args)
    if kind == "cmp":
        return ok(CMP[op][1](*args))
    if op == "char":
        return m_int_to_char(args[0])
    if kind == "fmt":
        return m_identity(args[0])
    src = tys[0]
    if src == "char":
        return m_char_to_int(INT[rty], args[0])
    if src == "bool":
        return m_conv_bool(INT[rty], args[0])
    if src in FLOAT and rty in FLOAT:
        return m_float_to_float(FLOAT[rty], args[0])
    if src in FLOAT:
        return m_float_to_int(FLOAT[src], INT[rty], args[0])
    if rty in FLOAT:
        return m_int_to_float(INT[src], FLOAT[rty], args[0])
    return m_conv_int(INT[src], INT[rty], args[0])


def make_case(kind, op, tys, rty, args):
    outcome = evaluate(kind, op, tys, rty, args)
    if outcome is None:
        return None
    return Case(kind, op, list(tys), rty, list(args), outcome)


def int_boundaries(t, small=False):
    """Values that tell wrong implementations apart: 0, +-1, MIN, MAX and
    their neighbours, the half-width boundary, and a mixed bit pattern."""
    half = 1 << (t.bits // 2)
    vs = [0, 1, -1, 2, -2, 7, -7, t.min, t.max, t.min + 1, t.max - 1,
          half, -half, half - 1]
    if not small:
        vs += [3, -3, t.max // 2, t.max // 2 + 1, t.min // 2, t.min // 2 - 1,
               (0x5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A >> (128 - t.bits)) if t.bits <= 128 else 0,
               -(0x5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A >> (128 - t.bits + 1)) if t.signed else 100]
    out = []
    for v in vs:
        if t.fits(v) and v not in out:
            out.append(v)
    return out


def random_int(rng, t):
    r = rng.random()
    if r < 0.3:
        return rng.choice(int_boundaries(t))
    if r < 0.5:
        return rng.randint(-20, 20) if t.signed else rng.randint(0, 40)
    bits = rng.randint(1, t.bits)
    v = rng.getrandbits(bits)
    if t.signed:
        v = t.wrap(v if bits == t.bits else (v if rng.random() < 0.5 else -v))
    return t.wrap(v) if not t.fits(v) else v


SHIFT_RTYPES = ["u8", "i8", "u32", "i64", "u128", "usize"]


def float_boundaries(ft, dst):
    """Float values around dst's range, for float -> integer (5.6)."""
    vs = [0.0, -0.0, 1.0, -1.0, 2.7, -2.7, 0.5, 0.999999, float_from_bits(ft, 1),
          math.nan, math.inf, -math.inf, 1e300 if ft is F64 else float(ft.max),
          -float(ft.max) if ft in (F16, BF16) else -3.4028234663852886e38]
    for edge in (dst.max + 1, dst.min, dst.min - 1, dst.max):
        f = round_to_float(Fraction(edge), ft)
        if math.isinf(f):
            continue
        vs += [f, math.nextafter(f, math.inf), math.nextafter(f, -math.inf),
               f + 0.5, f - 0.5, f - 1.0, f + 1.0]
    out = []
    for v in vs:
        if not is_float_value(v, ft):
            v = round_to_float(Fraction(v), ft) if not (math.isnan(v) or math.isinf(v)) else v
            if math.isinf(v):
                continue
        key = (v, math.copysign(1, v)) if not math.isnan(v) else "nan"
        if key not in [(x, math.copysign(1, x)) if not math.isnan(x) else "nan" for x in out]:
            out.append(v)
    return out


def random_float(rng, ft, dst):
    r = rng.random()
    if r < 0.4:
        return rng.choice(float_boundaries(ft, dst))
    if r < 0.6:
        return round_to_float(Fraction(rng.uniform(-1000, 1000)), ft)
    bits = rng.randint(1, dst.bits + 2)
    v = rng.getrandbits(bits) * (1 if rng.random() < 0.6 else -1)
    v = Fraction(v) + Fraction(rng.randint(0, 999), 1000)
    return round_to_float(v, ft)


def boundary_cases():
    cases = []
    add = cases.append
    for t in INT_TYPES:
        vals = int_boundaries(t, small=True)
        for op in BINOPS:
            for a in vals:
                for b in vals:
                    add(make_case("bin", op, [t.name, t.name], t.name, [a, b]))
        for op in UNOPS:
            for a in int_boundaries(t):
                add(make_case("un", op, [t.name], t.name, [a]))
        for op in CMP:
            for a in vals[:9]:
                for b in vals[:9]:
                    add(make_case("cmp", op, [t.name, t.name], "bool", [a, b]))
        lefts = [v for v in [1, -1, 0x5A, -7, t.min, t.max] if t.fits(v)]
        for op in SHIFTS:
            for rn in SHIFT_RTYPES + [t.name]:
                r = INT[rn]
                # 257, 2^32 + 1 and 2^64 + 1 trap, but pass a check made
                # after truncating the amount to 8, 32 or 64 bits
                amounts = [v for v in [0, 1, t.bits // 2, t.bits - 1, t.bits, t.bits + 1,
                                       -1, r.max, r.min, 257, (1 << 32) + 1, (1 << 64) + 1,
                                       -(1 << 32) + 1] if r.fits(v)]
                for a in lefts:
                    for n in dict.fromkeys(amounts):
                        add(make_case("shift", op, [t.name, rn], t.name, [a, n]))
        for u in INT_TYPES:
            if u is t:
                continue
            for a in int_boundaries(t, small=True):
                add(make_case("conv", "as", [t.name], u.name, [a]))
            for edge in (u.min, u.max):
                for v in (edge - 1, edge, edge + 1):
                    if t.fits(v):
                        add(make_case("conv", "as", [t.name], u.name, [v]))
        for b in (False, True):
            add(make_case("conv", "as", ["bool"], t.name, [b]))
        for fname, ft in FLOAT.items():
            for a in int_boundaries(t):
                add(make_case("conv", "as", [t.name], fname, [a]))
            # around the precision limit: 2^mant + 1 is a tie, + 3 rounds up
            for k in (ft.mant, ft.mant + 1, ft.mant + 2):
                for d in (-1, 0, 1, 2, 3):
                    v = (1 << k) + d
                    for s in (v, -v):
                        if t.fits(s):
                            add(make_case("conv", "as", [t.name], fname, [s]))
            for x in float_boundaries(ft, t):
                add(make_case("conv", "as", [fname], t.name, [x]))
    # 5.6: char <-> every integer type
    for t in INT_TYPES:
        for a in [0, 0x41, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xD7FF, 0xD800, 0xDFFF,
                  0xE000, 0xFFFF, 0x10000, 0x10FFFF, 0x110000, 0xFFFFFFFF, 1 << 32,
                  -1, t.min, t.max]:
            if t.fits(a):
                add(make_case("conv", "char", [t.name], "u32", [a]))
        for a in CHAR_VALUES:
            add(make_case("conv", "as", ["char"], t.name, [a]))
    # docs/std.md 5: printing floats with {}
    for fname, ft in FLOAT.items():
        for x in float_print_values(ft):
            add(make_case("fmt", "id", [fname], fname, [x]))
    # 5.3: f16 and bf16 arithmetic and comparisons, rounded to the type
    for fname, ft in HALF.items():
        vals = half_values(ft)
        for op in FBINOPS:
            for a in vals:
                for b in vals:
                    add(make_case("fbin", op, [fname, fname], fname, [a, b]))
        for a in vals:
            add(make_case("fun", "neg", [fname], fname, [a]))
        for op in CMP:
            for a in vals[:12] + [math.nan]:
                for b in vals[:12] + [math.nan]:
                    add(make_case("cmp", op, [fname, fname], "bool", [a, b]))
    # 5.6: float -> float, between every two float types one of which is
    # f16 or bf16
    for sname, st in FLOAT.items():
        for dname, dt in FLOAT.items():
            if st is dt or (sname not in HALF and dname not in HALF):
                continue
            for x in float_conv_values(st, dt):
                add(make_case("conv", "as", [sname], dname, [x]))
    return [c for c in cases if c is not None]


def half_values(ft):
    """Operands for f16 and bf16 arithmetic: signed zeros and ones, values
    whose results round (0.1, 1/3, 2^p and the precision limit), the largest
    finite value, the smallest normal and subnormal values, infinities and
    NaN. The first twelve are finite, for the comparisons."""
    one_ulp = 1.0 + 2.0 ** (1 - ft.mant)
    vs = [0.0, -0.0, 1.0, -1.0, 0.5, 3.0, -2.5, round_to_float(Fraction(1, 10), ft),
          round_to_float(Fraction(1, 3), ft), float(2 ** ft.mant), one_ulp, float(ft.max),
          -float(ft.max), 2.0 ** ft.emin, float_from_bits(ft, 1), -float_from_bits(ft, 0x3FF if ft is F16 else 0x7F),
          float(2 ** ft.mant + 2), 7.0, math.inf, -math.inf, math.nan]
    return vs


def float_conv_values(st, dt):
    """Values of st around dt's rounding boundaries: ties next to 1, 2^p of
    dt and the largest dt value, halfway into dt's subnormals, and their
    neighbours in st; plus the values printed in the fmt cases."""
    qs = []
    for base in (Fraction(1), Fraction(2) ** dt.mant, dt.max, Fraction(2) ** (dt.emin - dt.mant + 1)):
        ulp = (Fraction(2) ** (dt.emin - dt.mant + 1) if base < Fraction(2) ** dt.emin
               else Fraction(2) ** (math.floor(math.log2(base)) - dt.mant + 1))
        for k in (Fraction(1, 2), Fraction(3, 2), Fraction(1, 4), Fraction(3, 4), Fraction(1)):
            qs.append(base + k * ulp)
            qs.append(base - k * ulp)
    vs = []
    for q in qs:
        if q <= 0:
            continue
        x = round_to_float(q, st)
        if math.isinf(x):
            continue
        for y in (x, math.nextafter(x, math.inf), math.nextafter(x, 0.0)):
            y = round_to_float(Fraction(y), st)       # nextafter steps in f64
            if not math.isinf(y):
                vs += [y, -y]
    vs += float_print_values(st)
    out, seen = [], set()
    for v in vs:
        key = "nan" if math.isnan(v) else (v, is_neg(v))
        if key not in seen:
            seen.add(key)
            out.append(v)
    return out


CHAR_VALUES = [0, 0x41, 0x7F, 0x80, 0xE9, 0xFF, 0x100, 0x7FFF, 0x8000, 0xD7FF, 0xE000,
               0xFFFF, 0x10000, 0x1F600, 0x10FFFF]


def float_print_values(ft):
    """Values whose default form tells formatters apart: several shortest
    decimals of one length (the nearest is printed), shortest digits on the
    other side of 1e-4 or 1e16 from the value, NaN of either sign, and the
    layout boundaries."""
    if ft is F64:
        vs = [5e-324, 1e-323, 2.2250738585072014e-308, 1.7976931348623157e308,
              9999999999999998.0, 1e16, 1.0000000000000002e16, 0.0001, 9.999999999999999e-05,
              123456.0, 0.1, 0.30000000000000004, 1e22, 1e23, 2.0 ** 63, 2.0 ** 64]
    elif ft is F16:
        # 6e-08 and 1e-04 sit on the layout boundary; 65504 is the largest
        vs = [2.0 ** -24, 2.0 ** -14, 65504.0, 0.0001, 0.00009995698928833008,
              0.1, 1.0 / 3, 2048.0, 2049.0, 1000.0, 0.3, 1e-05, 3.14159, 61.0, 0.5, 65000.0]
    elif ft is BF16:
        vs = [2.0 ** -133, 2.0 ** -126, float(BF16.max), 0.0001, 1e16, 1e-4 * 0.999,
              0.1, 1.0 / 3, 256.0, 257.0, 1e30, 3.0e38, 1e-40, 100.0, 0.3, 9.9e15]
    else:
        vs = [1e-45, 3e-45, 1.1754943508222875e-38, 3.4028234663852886e38, 0.0001, 1e-4,
              1e16, 9.99999e15, 16777216.0, 16777217.0, 2147483647.0, 0.1, 0.3, 1e-7,
              3.4e38, 7e-45]
    out = []
    for v in vs:
        r = round_to_float(Fraction(v), ft)
        if r not in out:
            out.append(r)
    out += [-x for x in out[:4]]
    out += [math.nan, -math.nan, math.inf, -math.inf, 0.0, -0.0]
    return out


def random_half(rng, ft):
    """An f16 or bf16 operand: any bit pattern, a value of moderate size, or
    a boundary value."""
    r = rng.random()
    if r < 0.4:
        return random_bits_float(rng, ft)
    if r < 0.8:
        return round_to_float(Fraction(rng.uniform(-300, 300)), ft)
    return rng.choice(half_values(ft))


def random_cases(rng, count):
    cases = []
    kinds = ["bin"] * 6 + ["un", "shift", "shift", "cmp", "conv", "conv", "fconv",
                           "char", "fmt", "farith", "farith", "f2f"]
    while len(cases) < count:
        kind = rng.choice(kinds)
        t = rng.choice(INT_TYPES)
        if kind == "bin":
            op = rng.choice(list(BINOPS))
            c = make_case("bin", op, [t.name] * 2, t.name, [random_int(rng, t), random_int(rng, t)])
        elif kind == "un":
            op = rng.choice(list(UNOPS))
            c = make_case("un", op, [t.name], t.name, [random_int(rng, t)])
        elif kind == "shift":
            r = rng.choice(INT_TYPES)
            n = rng.randint(-2, t.bits + 2) if rng.random() < 0.8 else random_int(rng, r)
            if not r.fits(n):
                continue
            c = make_case("shift", rng.choice(list(SHIFTS)), [t.name, r.name], t.name,
                          [random_int(rng, t), n])
        elif kind == "cmp":
            a = random_int(rng, t)
            b = a if rng.random() < 0.3 else random_int(rng, t)
            c = make_case("cmp", rng.choice(list(CMP)), [t.name] * 2, "bool", [a, b])
        elif kind == "conv":
            u = rng.choice(INT_TYPES)
            if u is t:
                continue
            c = make_case("conv", "as", [t.name], u.name, [random_int(rng, t)])
        elif kind == "char":
            if rng.random() < 0.5:
                a = rng.choice([rng.randint(0, 0x10FFFF), rng.randint(0, 0x2FF),
                                rng.randint(0xD000, 0xE100)])
                if 0xD800 <= a <= 0xDFFF:
                    continue
                c = make_case("conv", "as", ["char"], t.name, [a])
            else:
                c = make_case("conv", "char", [t.name], "u32", [random_int(rng, t)])
        elif kind == "fmt":
            fname = rng.choice(list(FLOAT))
            c = make_case("fmt", "id", [fname], fname, [random_bits_float(rng, FLOAT[fname])])
        elif kind == "farith":
            fname = rng.choice(list(HALF))
            ft = HALF[fname]
            a, b = random_half(rng, ft), random_half(rng, ft)
            r = rng.random()
            if r < 0.7:
                c = make_case("fbin", rng.choice(list(FBINOPS)), [fname] * 2, fname, [a, b])
            elif r < 0.8:
                c = make_case("fun", "neg", [fname], fname, [a])
            else:
                c = make_case("cmp", rng.choice(list(CMP)), [fname] * 2, "bool",
                              [a, a if rng.random() < 0.2 else b])
        elif kind == "f2f":
            sname, dname = rng.sample(list(FLOAT), 2)
            if sname not in HALF and dname not in HALF:
                continue
            c = make_case("conv", "as", [sname], dname,
                          [random_bits_float(rng, FLOAT[sname]) if rng.random() < 0.5
                           else round_to_float(Fraction(rng.uniform(-70000, 70000)), FLOAT[sname])])
        else:
            fname = rng.choice(list(FLOAT))
            if rng.random() < 0.5:
                c = make_case("conv", "as", [t.name], fname, [random_int(rng, t)])
            else:
                c = make_case("conv", "as", [fname], t.name,
                              [random_float(rng, FLOAT[fname], t)])
        if c is not None:
            cases.append(c)
    return cases


# ---------------------------------------------------------------------------
# BunnyHopper programs

def int_lit(v, t):
    """A literal of type t (2.7). An untyped constant expression is evaluated
    exactly, so MIN is the plain negative literal (`-128` as an `i8`)."""
    return str(v)


def char_lit(v):
    """A character literal for the scalar value v (2.7)."""
    return "'\\u{%X}'" % v


def float_arg(x, fname):
    """A float argument: an exact hex literal (2.7), or a run-time
    computation for the values literals cannot express (5.3: float division
    by zero follows IEEE 754 and does not trap)."""
    if math.isnan(x):
        if math.copysign(1.0, x) < 0:
            return "fneg_%s(fdiv_%s(0.0, 0.0))" % (fname, fname)
        return "fdiv_%s(0.0, 0.0)" % fname
    if math.isinf(x):
        return "fdiv_%s(%s1.0, 0.0)" % (fname, "" if x > 0 else "-")
    if x == 0:
        return "fneg_%s(0.0)" % fname if math.copysign(1, x) < 0 else "0.0"
    h = x.hex()                            # '-0x1.8000000000000p+3'
    m = re.fullmatch(r"(-?)0x([01])\.([0-9a-f]*)p([+-]\d+)", h)
    sign, lead, frac, exp = m.groups()
    frac = frac.rstrip("0") or "0"
    return "%s0x%s.%sp%s" % (sign, lead, frac, exp.lstrip("+"))


def arg_text(v, ty):
    if ty == "bool":
        return "true" if v else "false"
    if ty in FLOAT:
        return float_arg(v, ty)
    if ty == "char":
        return char_lit(v)
    return int_lit(v, INT[ty])


def helper_source(c):
    """Lines of the helper function; returns (lines, index of the operation
    line within them)."""
    name = c.helper_name()
    spec = spec_of(c)
    if c.op == "char":
        return ["// Spec: 5.6 Conversions",
                "fn %s(a: %s) u32 {" % (name, c.tys[0]),
                "    let c = a as char;",
                "    return c as u32;",
                "}"], 2
    params = ", ".join("%s: %s" % (n, t) for n, t in zip("ab", c.tys))
    return ["// Spec: %s" % spec,
            "fn %s(%s) %s {" % (name, params, c.rty),
            "    return %s;" % expr_text(c),
            "}"], 2


def float_helpers(types):
    """The fdiv and fneg helpers of float_arg, for the float types used."""
    lines = ["// Spec: 5.3 Arithmetic (Floating point): division by zero follows IEEE 754"]
    for t in [t for t in FLOAT if t in types]:
        lines += ["fn fdiv_%s(a: %s, b: %s) %s { return a / b; }" % (t, t, t, t),
                  "fn fneg_%s(a: %s) %s { return -a; }" % (t, t, t)]
    return lines + [""]


def call_text(c):
    return "%s(%s)" % (c.helper_name(), ", ".join(arg_text(v, t) for v, t in zip(c.args, c.tys)))


def expected_line(c):
    return "c%d %s" % (c.id, format_value(c.outcome[1], c.rty)[0])


class Program:
    def __init__(self, name, source, stderr, panic=None, cases=(), note=""):
        self.name, self.source = name, source
        self.stderr = stderr          # expected stderr before any panic lines
        self.panic = panic            # (kind or None, line) or None
        self.cases = list(cases)
        self.note = note


def header(title):
    return ["// Spec: %s" % title,
            "// Generated by tests/oracle/arith.py from the reference model.",
            ""]


def batch_program(name, cases):
    lines = header("5.3 Arithmetic, 5.4 Comparison and logic, 5.6 Conversions, "
                   "docs/std.md 5 Formatting")
    seen = set()
    used = set(t for c in cases for t in c.tys if t in FLOAT)
    if used:
        lines += float_helpers(used)
    for c in cases:
        if c.helper_name() not in seen:
            seen.add(c.helper_name())
            lines += helper_source(c)[0]
    lines += ["", "pub fn main() {"]
    for c in cases:
        lines.append('    kprint("c%d {}\\n", %s);' % (c.id, call_text(c)))
    lines += ["}", ""]
    stderr = "".join(expected_line(c) + "\n" for c in cases)
    return Program(name, "\n".join(lines), stderr, None, cases)


def trap_program(name, c):
    lines = header("9.10 Panics; " + spec_of(c))
    used = set(t for t in c.tys if t in FLOAT)
    if used:
        lines += float_helpers(used)
    body, at = helper_source(c)
    trap_line = len(lines) + at + 1
    lines += body
    lines += ["", "pub fn main() {",
              '    kprint("before\\n");',
              '    kprint("c%d {}\\n", %s);' % (c.id, call_text(c)),
              '    kprint("after\\n");',
              "}", ""]
    return Program(name, "\n".join(lines), "before\n", (c.outcome[1], trap_line), [c])


# Evaluation order (5.1): hand-written programs, expectations derived from the
# text of 5.1, 5.4 (`&&` and `||` short-circuit), 5.12 (`if` evaluates exactly
# one branch) and 9.10 (kprint is an observable effect, so a trap is never
# reported before an earlier kprint).

ORDER_PRELUDE = """\
fn p(x: i64) i64 {
    kprint("p{}\\n", x);
    return x;
}

fn idx(i: usize) usize {
    kprint("i{}\\n", i);
    return i;
}

fn t(v: bool, tag: i64) bool {
    kprint("t{}\\n", tag);
    return v;
}

fn three(a: i64, b: i64, c: i64) i64 {
    return a * 100 + b * 10 + c;
}

fn ovf(x: i64) i64 {
    kprint("ovf\\n");
    return x + 1;
}

struct S3 { x: i64; y: i64; z: i64; }
"""

ORDER_MAIN_OK = [
    # (statement, expected stderr lines)
    ('kprint("r {}\\n", p(1) + p(2) * p(3));', ["p1", "p2", "p3", "r 7"]),
    ('kprint("r {}\\n", p(1) * p(2) + p(3));', ["p1", "p2", "p3", "r 5"]),
    ('kprint("r {}\\n", (p(10) - p(4)) - (p(3) - p(1)));', ["p10", "p4", "p3", "p1", "r 4"]),
    ('kprint("r {}\\n", p(2) - p(3) * (p(4) - p(5)));', ["p2", "p3", "p4", "p5", "r 5"]),
    ('kprint("r {}\\n", three(p(1), p(2), p(3)));', ["p1", "p2", "p3", "r 123"]),
    ('kprint("r {}\\n", three(p(3), three(p(4), p(5), p(6)), p(7)));',
     ["p3", "p4", "p5", "p6", "p7", "r 4867"]),
    ('kprint("{} {}\\n", p(8), p(9));', ["p8", "p9", "8 9"]),
    ('kprint("r {}\\n", p(2) < p(1));', ["p2", "p1", "r false"]),
    ('kprint("r {}\\n", (p(6) as u8) << (p(1) as u32));', ["p6", "p1", "r 12"]),
    ('kprint("r {}\\n", t(false, 1) && t(true, 2));', ["t1", "r false"]),
    ('kprint("r {}\\n", t(true, 1) || t(false, 2));', ["t1", "r true"]),
    ('kprint("r {}\\n", t(true, 1) && t(false, 2));', ["t1", "t2", "r false"]),
    ('kprint("r {}\\n", t(false, 1) || t(true, 2) && t(false, 3));',
     ["t1", "t2", "t3", "r false"]),
    ('kprint("r {}\\n", if (t(false, 4)) p(1) else p(2));', ["t4", "p2", "r 2"]),
    ("var a = [3]i64{ 0, 0, 0 };", []),
    # 5.1, 6.2: the right side is evaluated before the left place is fixed
    ("a[idx(2)] = p(5);", ["p5", "i2"]),
    ("a[idx(1)] += p(6);", ["p6", "i1"]),
    ("a[idx(1)] *= p(7);", ["p7", "i1"]),
    ('kprint("r {} {} {}\\n", a[0], a[1], a[2]);', ["r 0 42 5"]),
    # 5.1: composite literal elements, struct fields in written order
    ("let s = S3{ z = p(1), x = p(2), y = p(3) };", ["p1", "p2", "p3"]),
    ('kprint("r {} {} {}\\n", s.x, s.y, s.z);', ["r 2 3 1"]),
    ("let b = [3]i64{ p(4), p(5), p(6) };", ["p4", "p5", "p6"]),
    ("let u = (p(7), (p(8), p(9)));", ["p7", "p8", "p9"]),
    ('kprint("r {} {} {}\\n", b[0] + u.0, u.1.0, u.1.1);', ["r 11 8 9"]),
]


def order_programs():
    progs = []
    lines = header("5.1 Evaluation order") + ORDER_PRELUDE.splitlines() + ["", "pub fn main() {"]
    expect = []
    for stmt, out in ORDER_MAIN_OK:
        lines.append("    " + stmt)
        expect += out
    lines += ["}", ""]
    progs.append(Program("order_ok", "\n".join(lines), "".join(e + "\n" for e in expect),
                         note="5.1 left-to-right operands and arguments; value before place"))

    traps = [
        # both operands are evaluated before the operator traps
        ('kprint("r {}\\n", p(9223372036854775807) + p(1));', ["p9223372036854775807", "p1"],
         "integer-overflow", 0, "operands before the trapping `+`"),
        ('kprint("r {}\\n", p(7) / p(0));', ["p7", "p0"], "division-by-zero", 0,
         "operands before the trapping `/`"),
        # a trap in the left operand stops before the right one starts
        ('kprint("r {}\\n", ovf(9223372036854775807) + p(2));', ["ovf"], "integer-overflow",
         "ovf", "left operand traps before the right is evaluated"),
        # arguments: a trap in the second argument stops before the third
        ('kprint("r {}\\n", three(p(1), ovf(9223372036854775807), p(3)));', ["p1", "ovf"],
         "integer-overflow", "ovf", "argument traps before later arguments"),
        # assignment: the right side, then the place and its bounds check
        ("a[idx(3)] = p(1);", ["p1", "i3"], "index-out-of-bounds", 0,
         "right side before the place and its bounds check"),
        # a struct field initializer traps before the fields written after it
        ("let s = S3{ y = p(1), x = ovf(9223372036854775807), z = p(3) };", ["p1", "ovf"],
         "integer-overflow", "ovf", "struct fields in written order"),
        # an array element traps before the elements after it
        ("let b = [3]i64{ p(1), ovf(9223372036854775807), p(3) };", ["p1", "ovf"],
         "integer-overflow", "ovf", "array elements left to right"),
    ]
    for i, (stmt, out, kind, where, note) in enumerate(traps):
        lines = header("5.1 Evaluation order; 9.10 Panics") + ORDER_PRELUDE.splitlines()
        ovf_line = next(n for n, l in enumerate(lines, 1) if "return x + 1;" in l)
        lines += ["", "pub fn main() {", "    var a = [3]i64{ 0, 0, 0 };",
                  '    kprint("before\\n");', "    " + stmt]
        stmt_line = len(lines)
        lines += ['    kprint("after {}\\n", a[0]);', "}", ""]
        line = ovf_line if where == "ovf" else stmt_line
        progs.append(Program("order_trap%d" % i, "\n".join(lines),
                             "".join(e + "\n" for e in ["before"] + out),
                             (kind, line), note=note))
    return progs


# ---------------------------------------------------------------------------
# Building, running, comparing

PANIC_RE = re.compile(r"^panic\[([a-z0-9-]+)\]: .*\n  at (.+):(\d+):(\d+)\s*$", re.M)


def build_and_run(compiler, prog, workdir):
    src = os.path.join(workdir, prog.name + ".bhop")
    exe = os.path.join(workdir, prog.name)
    with open(src, "w") as f:
        f.write(prog.source)
    try:
        b = subprocess.run([compiler, "build", src, "-o", exe], capture_output=True,
                           text=True, timeout=BUILD_TIMEOUT)
    except subprocess.TimeoutExpired:
        return ("build", "bhopc build timed out")
    if b.returncode != 0:
        return ("build", "bhopc build exited %d: %s" % (b.returncode, b.stderr.strip()[:2000]),
                b.returncode)
    try:
        r = subprocess.run([exe], capture_output=True, timeout=RUN_TIMEOUT,
                           stdin=subprocess.DEVNULL)
    except subprocess.TimeoutExpired:
        return ("run", "the program ran for more than %d s" % RUN_TIMEOUT)
    return ("ran", r.returncode, r.stdout.decode("utf-8", "replace"),
            r.stderr.decode("utf-8", "replace"))


def compare(prog, result, src_name):
    """Returns a list of disagreement strings."""
    if result[0] != "ran":
        return None if result[0] == "build" else ["%s: %s" % (prog.name, result[1])]
    _, code, out, err = result
    problems = []
    if out:
        problems.append("%s: unexpected standard output %r" % (prog.name, out[:200]))
    m = PANIC_RE.search(err)
    body = err[:m.start()] if m else err
    if prog.panic is None:
        if code != 0 or m:
            pk = m.group(1) if m else "-"
            # the case whose line is missing first is the one that failed
            got = body.splitlines()
            exp = prog.stderr.splitlines()
            at = len(got) if got == exp[:len(got)] else None
            bad = prog.cases[at] if at is not None and at < len(prog.cases) else None
            problems.append("%s: exit %d, panic %s%s" % (
                prog.name, code, pk,
                (" at %s:%s" % (m.group(2), m.group(3))) if m else ""))
            if bad:
                problems.append("  %s: expected %s, got a panic[%s]" % (
                    bad.describe(), " or ".join(format_value(bad.outcome[1], bad.rty)), pk))
        got = {}
        for l in body.splitlines():
            k, _, v = l.partition(" ")
            got[k] = v
        exp_lines = prog.stderr.splitlines()
        if prog.cases:
            for c in prog.cases:
                want = format_value(c.outcome[1], c.rty)
                have = got.get("c%d" % c.id)
                if have is not None and have not in want:
                    problems.append("  %s: expected %s, got %s" % (
                        c.describe(), " or ".join(want), have))
            if not problems and not batch_stderr_ok(prog, body):
                problems.append("%s: standard error differs from the expected tagged lines"
                                % prog.name)
        elif body != prog.stderr:
            problems.append(first_diff(prog, body))
        return problems
    kind, line = prog.panic
    what = prog.cases[0].describe() if prog.cases else prog.note
    if code != 101:
        problems.append("%s: %s: expected a panic (exit 101), got exit %d; stderr %r"
                        % (prog.name, what, code, err[-300:]))
        return problems
    if not m:
        problems.append("%s: %s: exit 101 without a panic message; stderr %r"
                        % (prog.name, what, err[-300:]))
        return problems
    if kind is not None and m.group(1) != kind:
        problems.append("%s: %s: expected panic[%s], got panic[%s]"
                        % (prog.name, what, kind, m.group(1)))
    if not m.group(2).endswith(src_name) or int(m.group(3)) != line:
        problems.append("%s: %s: expected the panic at %s:%d, got %s:%s"
                        % (prog.name, what, src_name, line, m.group(2), m.group(3)))
    if body != prog.stderr:
        problems.append(first_diff(prog, body))
    return problems


def batch_stderr_ok(prog, body):
    """Every case printed exactly its tagged line, in order, with one of the
    accepted forms of its value."""
    got = body.split("\n")
    if got[-1] != "" or len(got) != len(prog.cases) + 1:
        return False
    for c, line in zip(prog.cases, got):
        tag, sp, v = line.partition(" ")
        if tag != "c%d" % c.id or not sp or v not in format_value(c.outcome[1], c.rty):
            return False
    return True


def first_diff(prog, body):
    exp, got = prog.stderr.splitlines(), body.splitlines()
    for i in range(max(len(exp), len(got))):
        e = exp[i] if i < len(exp) else "<end>"
        g = got[i] if i < len(got) else "<end>"
        if e != g:
            return "%s: %s: stderr line %d: expected %r, got %r" % (
                prog.name, prog.note or "", i + 1, e, g)
    return "%s: stderr differs" % prog.name


def check_program(compiler, prog, workdir):
    """Builds and runs prog; a batch that fails to build is split until the
    failing case is alone (the reduction to one expression)."""
    result = build_and_run(compiler, prog, workdir)
    if result[0] == "build":
        # exit 1 means the program has errors (test contract 1): find the case
        if len(prog.cases) > 1 and prog.panic is None and result[-1] == 1:
            h = len(prog.cases) // 2
            out = []
            for i, part in enumerate((prog.cases[:h], prog.cases[h:])):
                out += check_program(compiler, batch_program("%s_%d" % (prog.name, i), part),
                                     workdir)
            return out
        what = prog.cases[0].describe() if prog.cases else prog.note
        return ["%s: %s: %s" % (prog.name, what, result[1])]
    return compare(prog, result, prog.name + ".bhop")


def make_programs(cases):
    for i, c in enumerate(cases):
        c.id = i
    progs = []
    ok_cases = [c for c in cases if not c.traps]
    for i in range(0, len(ok_cases), BATCH):
        progs.append(batch_program("batch%03d" % (i // BATCH), ok_cases[i:i + BATCH]))
    for c in cases:
        if c.traps:
            progs.append(trap_program("trap%05d" % c.id, c))
    return progs + order_programs()


def select_cases(rng, count):
    cases = boundary_cases()
    seen, chosen = set(), []
    for c in cases:
        if c.traps:
            if c.trap_key() in seen:
                continue
            seen.add(c.trap_key())
        chosen.append(c)
    extra = random_cases(rng, count)
    budget = max(1, count // 20)
    for c in extra:
        if c.traps:
            if budget == 0:
                continue
            budget -= 1
        chosen.append(c)
    return chosen


# ---------------------------------------------------------------------------
# Self-check: the model against C, and the generated programs against the parser

C_TYPES = {"i8": "int8_t", "i16": "int16_t", "i32": "int32_t", "i64": "int64_t",
           "i128": "__int128", "isize": "int64_t", "u8": "uint8_t", "u16": "uint16_t",
           "u32": "uint32_t", "u64": "uint64_t", "u128": "unsigned __int128",
           "usize": "uint64_t"}

C_PRELUDE = r"""
#include <stdint.h>
#include <stdio.h>
#include <math.h>
typedef unsigned __int128 U128;
static void pu(U128 v) { char b[64]; int n = 0; do { b[n++] = '0' + (int)(v % 10); v /= 10; } while (v); while (n) putchar(b[--n]); }
static void pi(__int128 v) { if (v < 0) { putchar('-'); pu((U128)0 - (U128)v); } else pu((U128)v); }
#define LIT(T, hi, lo) ((T)(((U128)(hi) << 64) | (U128)(lo)))
#define TRAP(id) printf("c%d TRAP\n", id)
/* f16 and bf16 (gcc or clang on x86-64 and AArch64) */
typedef _Float16 F16;
typedef __bf16 BF16;
/* An integer as a long double rounded to odd: exact up to 64 bits, and with
   a sticky last bit beyond, so that one more rounding to 24 bits or fewer is
   correctly rounded. */
static long double ld_odd(U128 v) {
    int n = 0;
    for (U128 t = v; t; t >>= 1) n++;
    if (n <= 64) return (long double)(uint64_t)v;
    int sh = n - 64;
    uint64_t hi = (uint64_t)(v >> sh);
    if (v & (((U128)1 << sh) - 1)) hi |= 1;
    return ldexpl((long double)hi, sh);
}
static long double i_ld(__int128 a) { return a < 0 ? -ld_odd((U128)0 - (U128)a) : ld_odd((U128)a); }
static long double u_ld(U128 a) { return ld_odd(a); }
static void pf(double x) { if (x != x) puts("nan"); else printf("%a\n", x); }
"""

C_FLOAT = {"f16": "F16", "bf16": "BF16", "f32": "float", "f64": "double"}


def c_float_lit(x, ty):
    if math.isnan(x):
        return "(%s)NAN" % C_FLOAT[ty]
    if math.isinf(x):
        return "(%s)%sINFINITY" % (C_FLOAT[ty], "" if x > 0 else "-")
    return "(%s)%s" % (C_FLOAT[ty], x.hex())


def c_half_case(c):
    """C for a case with f16 or bf16, or float arithmetic. Each operation is
    computed exactly or with a rounding that cannot change the final result:
    f16 and bf16 operands are exact in double, and a double result of + - * /
    rounded again to 11 or 8 bits is correctly rounded (53 >= 2p + 2);
    fmod is exact; conversions from double or long double round once."""
    i = c.id
    if c.kind in ("fbin", "fun") or (c.kind == "cmp" and c.tys[0] in FLOAT):
        T = C_FLOAT[c.tys[0]]
        pre = '{ volatile %s a = %s; ' % (T, c_float_lit(c.args[0], c.tys[0]))
        if len(c.args) > 1:
            pre += 'volatile %s b = %s; ' % (T, c_float_lit(c.args[1], c.tys[1]))
        pre += 'printf("c%d "); ' % i
        if c.kind == "cmp":
            return pre + 'puts((a %s b) ? "true" : "false"); }' % CMP[c.op][0]
        if c.kind == "fun":
            return pre + "volatile %s r = -a; pf((double)r); }" % T
        if c.op == "rem":
            e = "fmod((double)a, (double)b)"
        else:
            e = "(double)a %s (double)b" % FBINOPS[c.op][0]
        return pre + "volatile double d = %s; volatile %s r = (%s)d; pf((double)r); }" % (e, T, T)
    if c.kind != "conv":
        return None
    src, dst = c.tys[0], c.rty
    if src in FLOAT and dst in FLOAT:
        return '{ volatile %s a = %s; printf("c%d "); volatile %s r = (%s)a; pf((double)r); }' % (
            C_FLOAT[src], c_float_lit(c.args[0], src), i, C_FLOAT[dst], C_FLOAT[dst])
    if src in INT and dst in HALF:
        return ('{ volatile long double a = %s_ld(%s); printf("c%d "); volatile %s r = (%s)a; '
                'pf((double)r); }') % ("i" if INT[src].signed else "u", c_lit(c.args[0], src), i,
                                       C_FLOAT[dst], C_FLOAT[dst])
    return None


def c_lit(v, ty):
    u = v % (1 << 128)
    return "LIT(%s, 0x%xull, 0x%xull)" % (C_TYPES[ty], u >> 64, u & ((1 << 64) - 1))


def c_print(var, ty):
    return ("pi((__int128)%s)" if INT[ty].signed else "pu((U128)%s)") % var


def c_case(c):
    s = c_case_body(c)
    if s is None:
        return None
    # the `else { ... }` forms leave the case's own block open; close it
    return s + " }" * (s.count("{") - s.count("}"))


def c_case_body(c):
    """C for one integer case; prints `c<id> TRAP` or `c<id> <value>`. Traps
    are detected with the overflow builtins (GCC computes them in infinite
    precision), not with the model's conditions."""
    i = c.id
    if (c.kind in ("fbin", "fun") or (c.kind == "cmp" and c.tys[0] in FLOAT)
            or (c.kind == "conv" and c.tys[0] in FLOAT and c.rty in FLOAT)
            or (c.kind == "conv" and c.tys[0] in INT and c.rty in HALF)):
        return c_half_case(c)
    src = "u32" if c.tys[0] == "char" else c.tys[0]      # a char is its scalar value
    T = C_TYPES.get(src, "")
    a = c_lit(c.args[0], src) if src in INT else None
    pre = "{ %s a = %s; " % (T, a)
    if c.kind == "bin" or c.kind == "cmp":
        pre += "%s b = %s; " % (T, c_lit(c.args[1], c.tys[1]))
    pre += 'printf("c%d "); ' % i
    R = C_TYPES.get(c.rty)
    done = 'putchar(\'\\n\'); }'
    if c.kind == "cmp":
        return pre + 'puts((a %s b) ? "true" : "false"); }' % CMP[c.op][0]
    if c.kind == "bin":
        if c.op in ("add", "sub", "mul"):
            return pre + "%s r; if (__builtin_%s_overflow(a, b, &r)) puts(\"TRAP\"); else { %s; %s" % (
                T, c.op, c_print("r", c.rty), done)
        if c.op in ("wadd", "wsub", "wmul"):
            o = {"wadd": "+", "wsub": "-", "wmul": "*"}[c.op]
            return pre + "%s r = (%s)((U128)a %s (U128)b); %s; %s" % (T, T, o, c_print("r", c.rty), done)
        if c.op in ("and", "or", "xor"):
            o = {"and": "&", "or": "|", "xor": "^"}[c.op]
            return pre + "%s r = (%s)(a %s b); %s; %s" % (T, T, o, c_print("r", c.rty), done)
        # div, rem: the quotient computed in a wider type, or as a negation
        # for b == -1, and checked for fitting with the builtins
        o = "/" if c.op == "div" else "%"
        if not INT[c.tys[0]].signed:
            return pre + "%s r; if (b == 0) puts(\"TRAP\"); else { r = (%s)(a %s b); %s; %s" % (
                T, T, o, c_print("r", c.rty), done)
        return pre + ("%s r; if (b == 0) puts(\"TRAP\"); "
                      "else if (b == (%s)-1 && __builtin_sub_overflow((%s)0, a, &r)) puts(\"TRAP\"); "
                      "else { r = (b == (%s)-1) ? (%s)(%s) : (%s)(a %s b); %s; %s") % (
            T, T, T, T, T, "0 - (U128)a" if c.op == "div" else "0", T, o,
            c_print("r", c.rty), done)
    if c.kind == "un":
        if c.op == "neg":
            return pre + "%s r; if (__builtin_sub_overflow((%s)0, a, &r)) puts(\"TRAP\"); else { %s; %s" % (
                T, T, c_print("r", c.rty), done)
        return pre + "%s r = (%s)~a; %s; %s" % (T, T, c_print("r", c.rty), done)
    if c.kind == "shift":
        B = C_TYPES[c.tys[1]]
        w = INT[c.tys[0]].bits
        shift = ("(%s)((U128)a << n)" % T) if c.op == "shl" else "(%s)(a >> n)" % T
        return ("{ %s a = %s; %s n = %s; printf(\"c%d \"); "
                "if (n < (%s)0 || (U128)n >= %d) puts(\"TRAP\"); else { %s r = %s; %s; %s") % (
            T, a, B, c_lit(c.args[1], c.tys[1]), i, B, w, T, shift, c_print("r", c.rty), done)
    if c.kind == "conv" and src in INT and c.rty in INT:
        return pre + "%s r; if (__builtin_add_overflow(a, (%s)0, &r)) puts(\"TRAP\"); else { %s; %s" % (
            R, T, c_print("r", c.rty), done)
    if c.kind == "conv" and c.tys[0] == "bool":
        return '{ printf("c%d "); %s r = (%s)%d; %s; %s' % (
            i, R, R, 1 if c.args[0] else 0, c_print("r", c.rty), done)
    if c.kind == "fmt":
        return None
    if c.kind == "conv" and c.rty in FLOAT:
        ct = "float" if c.rty == "f32" else "double"
        return pre + 'printf("%%a\\n", (double)(%s)a); }' % ct
    if c.kind == "conv" and c.tys[0] in FLOAT:
        w, signed = INT[c.rty].bits, INT[c.rty].signed
        x = c.args[0]
        if math.isnan(x):
            lit = "NAN"
        elif math.isinf(x):
            lit = "INFINITY" if x > 0 else "-INFINITY"
        else:
            lit = x.hex()
        ft = C_FLOAT[c.tys[0]]
        lo = "-ldexpl(1.0L, %d)" % (w - 1) if signed else "0.0L"
        hi = "ldexpl(1.0L, %d)" % (w - 1 if signed else w)
        return ("{ %s x = (%s)(%s); long double t = truncl((long double)x); printf(\"c%d \"); "
                "if (!(t >= %s && t < %s)) puts(\"TRAP\"); else { %s r = (%s)x; %s; %s") % (
            ft, ft, lit, i, lo, hi, R, R, c_print("r", c.rty), done)
    return None


def model_c_line(c):
    if c.traps:
        return "c%d TRAP" % c.id
    v = c.outcome[1]
    if c.rty == "bool":
        return "c%d %s" % (c.id, "true" if v else "false")
    if c.rty in FLOAT:
        return ("c%d float" % c.id, v)
    return "c%d %d" % (c.id, v)


def self_check_c(cases, workdir):
    lines, checked = [C_PRELUDE, "int main(void) {"], []
    for c in cases:
        if c.op == "char":
            continue
        s = c_case(c)
        if s is not None:
            lines.append(s)
            checked.append(c)
    lines += ["return 0;", "}"]
    src = os.path.join(workdir, "model_check.c")
    exe = os.path.join(workdir, "model_check")
    with open(src, "w") as f:
        f.write("\n".join(lines))
    cc = os.environ.get("CC", "cc")
    r = subprocess.run([cc, "-std=gnu11", "-O1", "-w", "-o", exe, src, "-lm"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return ["cc failed: " + r.stderr[:2000]], 0
    r = subprocess.run([exe], capture_output=True, text=True)
    got = {}
    for l in r.stdout.splitlines():
        k, _, v = l.partition(" ")
        got[k] = v
    problems = []
    for c in checked:
        want = model_c_line(c)
        have = got.get("c%d" % c.id)
        if isinstance(want, tuple):
            w = want[1]
            ok_ = have is not None and have != "TRAP" and (
                (have == "nan" and math.isnan(w)) or
                (have != "nan" and float.fromhex(have) == w and
                 is_neg(float.fromhex(have)) == is_neg(w)))
            want_s = "nan" if math.isnan(w) else w.hex()
        else:
            want_s = want.partition(" ")[2]
            ok_ = have == want_s
        if not ok_:
            problems.append("model vs C: %s: model %s, C %s" % (c.describe(), want_s, have))
    return problems, len(checked)


def self_check_format(rng):
    """The formatter against Python's repr (f64), the shortest-decimal
    property of every accepted form (f32, f64, f16 and bf16), and f16
    rounding against Python's struct 'e'."""
    problems, n = [], 0
    specials = [0.1, 1.0, 1e16, 9999999999999998.0, 1e-4, 0.0001, 9.999999999999999e-05,
                1.5e-05, 2e100, 123456.0, 5e-324, 1.7976931348623157e308, 2.5, 1e22, 1e-7]
    vals = specials + [struct.unpack("<d", struct.pack("<Q", rng.getrandbits(64)))[0]
                       for _ in range(3000)]
    vals += [float(rng.getrandbits(rng.randint(1, 128))) for _ in range(1000)]
    for x in vals:
        if math.isnan(x) or math.isinf(x):
            continue
        n += 1
        f = format_float(x, F64)
        if f[0] != repr(x):
            problems.append("format f64 %s: model %r, repr %r" % (x.hex(), f[0], repr(x)))
        problems += check_shortest(x, F64, f)
    for _ in range(3000):
        x = struct.unpack("<f", struct.pack("<I", rng.getrandbits(32)))[0]
        if math.isnan(x) or math.isinf(x) or x == 0:
            continue
        n += 1
        problems += check_shortest(x, F32, format_float(x, F32))
    for name, ft in HALF.items():
        for bits in range(0, 1 << 15, 13):
            x = float_from_bits(ft, bits)
            if math.isnan(x) or math.isinf(x) or x == 0:
                continue
            n += 1
            problems += check_shortest(x, ft, format_float(x, ft))
    # f16 rounding against Python's own binary16 packing (struct 'e', which
    # rounds to nearest, ties to even, and raises OverflowError past the
    # range); doubles near f16 values and midpoints, and of every magnitude
    for _ in range(20000):
        r = rng.random()
        if r < 0.5:
            h = float_from_bits(F16, rng.getrandbits(15))
            if not math.isfinite(h):
                continue
            x = h + rng.choice([-1, 0, 1]) * h * 2.0 ** -12 + rng.uniform(-1, 1) * 2.0 ** -40
        else:
            x = rng.uniform(-1, 1) * 2.0 ** rng.randint(-30, 17)
        n += 1
        mine = round_signed(Fraction(x), F16, x < 0)
        try:
            ref = struct.unpack("<e", struct.pack("<e", x))[0]
        except OverflowError:
            ref = math.copysign(math.inf, x)
        if mine != ref or is_neg(mine) != is_neg(ref):
            problems.append("f16 rounding of %s: model %r, struct 'e' %r" % (x.hex(), mine, ref))
    for x, ft, want in [(Fraction(1, 10), F32, "0.1"), (Fraction(-5, 2), F64, "-2.5"),
                        (Fraction(123456), F32, "123456.0"), (Fraction(10) ** 16, F64, "1e+16"),
                        (Fraction(3, 200000), F64, "1.5e-05"), (Fraction(1, 1000), F32, "0.001")]:
        got = format_float(round_to_float(x, ft), ft)
        if got[0] != want:   # the examples of std.md 5
            problems.append("format %s %s: std.md 5 example %r, model %r" % (ft.name, x, want, got))
    return problems, n


def check_shortest(x, ft, forms):
    """Each accepted form reads back as x, and no shorter decimal does."""
    out = []
    lens = set()
    for f in forms:
        if round_to_float(Fraction(f), ft) != x:
            out.append("format %s %s: %r does not read back" % (ft.name, x.hex(), f))
        m = re.fullmatch(r"-?(\d+)(?:\.(\d+))?(?:e[-+]\d\d+)?", f)
        if not m:
            out.append("format %s %s: %r is not in repr layout" % (ft.name, x.hex(), f))
            continue
        lens.add(len((m.group(1) + (m.group(2) or "")).strip("0")))
    if len(lens) != 1:
        out.append("format %s %s: forms of different lengths %r" % (ft.name, x.hex(), forms))
        return out
    p = lens.pop()
    if p > 1:
        q = abs(Fraction(x))
        e = 0
        while Fraction(10) ** e <= q:
            e += 1
        while Fraction(10) ** (e - 1) > q:
            e -= 1
        scale = Fraction(10) ** (p - 1 - e)      # p - 1 significant digits
        s = q * scale
        lo = s.numerator // s.denominator
        for c in (lo, lo + 1):
            if c and round_to_float(Fraction(c) / scale, ft) == abs(x):
                out.append("format %s %s: %d digits suffice" % (ft.name, x.hex(), p - 1))
    return out


C_FORMAT = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
static void f32(int id, float x) {
    char b[64];
    for (int p = 1; p <= 9; p++) {
        snprintf(b, sizeof b, "%.*e", p - 1, (double)x);
        if (strtof(b, 0) == x) break;
    }
    printf("c%d %s\n", id, b);
}
/* f16 and bf16: for each length, the correctly rounded decimal and its
   neighbours in the last digit (at a power of two the values that read
   back lie mostly above x, so the nearest decimal may miss while the next
   one up reads back), nearest first. A decimal goes through strtod, then
   rounds to the type; one of at most 5 digits that is not a midpoint of
   the type is too far from one for the double rounding to land on it. */
static double to_half(double d, int bf) {
    if (bf) { volatile __bf16 h = (__bf16)d; return (double)h; }
    volatile _Float16 h = (_Float16)d; return (double)h;
}
static void half(int id, double x, int bf) {
    char b[64], t[64], best[64];
    if (x == 0) { printf("c%d %s0\n", id, signbit(x) ? "-" : ""); return; }
    for (int p = 1; p <= 9; p++) {
        snprintf(b, sizeof b, "%.*e", p - 1, fabs(x));
        char *e = strchr(b, 'e');
        int ex = atoi(e + 1);
        long long n = 0;
        for (char *c = b; c < e; c++) if (*c != '.') n = n * 10 + (*c - '0');
        double bestd = INFINITY;
        long long cs[3] = { n, n - 1, n + 1 };   /* printf's half-even pick wins a tie */
        for (int k = 0; k < 3; k++) {
            long long c = cs[k];
            if (c <= 0) continue;
            snprintf(t, sizeof t, "%s%llde%d", x < 0 ? "-" : "", c, ex - (p - 1));
            double d = strtod(t, 0);
            if (to_half(d, bf) == x && fabs(d - x) < bestd) { bestd = fabs(d - x); strcpy(best, t); }
        }
        if (bestd < INFINITY) break;
    }
    printf("c%d %s\n", id, best);
}
static void f16(int id, double x) { half(id, x, 0); }
static void bf16(int id, double x) { half(id, x, 1); }
static void f64(int id, double x) {
    char b[64];
    for (int p = 1; p <= 17; p++) {
        snprintf(b, sizeof b, "%.*e", p - 1, x);
        if (strtod(b, 0) == x) break;
    }
    printf("c%d %s\n", id, b);
}
"""


def self_check_float_c(cases, rng, workdir):
    """Every expected float output against an independent shortest-decimal
    search in C (glibc's correctly rounded printf and strtof/strtod), laid
    out by Python's repr. This checks the f32 digits, which repr cannot."""
    vals = [(c.id, c.outcome[1], c.rty) for c in cases
            if not c.traps and c.rty in FLOAT and math.isfinite(c.outcome[1])]
    base = 1 + max([c.id for c in cases] + [0])
    for i in range(3000):
        x = struct.unpack("<f", struct.pack("<I", rng.getrandbits(32)))[0]
        if math.isfinite(x):
            vals.append((base + i, x, "f32"))
    # every fifth f16 and bf16 bit pattern, and every power of two, where
    # the values that read back lie mostly on one side
    base += 3000
    for name, ft in HALF.items():
        frac = (1 << (ft.mant - 1)) - 1
        for bits in range(1 << 16):
            if bits % 5 and bits & frac:
                continue
            x = float_from_bits(ft, bits)
            if math.isfinite(x):
                vals.append((base + bits, x, name))
        base += 1 << 16
    lines = [C_FORMAT, "int main(void) {"]
    for i, x, ty in vals:
        lines.append("%s(%d, %s%s);" % (ty, i, x.hex(), "f" if ty == "f32" else ""))
    lines += ["return 0;", "}"]
    src = os.path.join(workdir, "format_check.c")
    exe = os.path.join(workdir, "format_check")
    with open(src, "w") as f:
        f.write("\n".join(lines))
    r = subprocess.run([os.environ.get("CC", "cc"), "-O0", "-w", "-o", exe, src, "-lm"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return ["cc failed: " + r.stderr[:2000]], 0
    r = subprocess.run([exe], capture_output=True, text=True)
    got = dict(l.split(" ", 1) for l in r.stdout.splitlines())
    problems = []
    for i, x, ty in vals:
        # a decimal of at most 9 digits converts to f64 exactly enough that
        # repr gives back the same digits, in repr's layout
        want = repr(float(got["c%d" % i]))
        if x == 0 and math.copysign(1.0, x) < 0:
            want = "-0.0"
        forms = format_value(x, ty)       # what the batch programs expect
        if want not in forms:
            problems.append("format %s %s: C gives %s, model accepts %r" % (ty, x.hex(), want, forms))
    return problems, len(vals)


def self_check_char(cases):
    """integer -> char against Python's own idea of a Unicode scalar value: a
    code point that strict UTF-8 can encode."""
    problems, n = [], 0
    for c in cases:
        if c.op != "char":
            continue
        n += 1
        try:
            chr(c.args[0]).encode("utf-8")
            scalar = True
        except (ValueError, UnicodeEncodeError):
            scalar = False
        if scalar == c.traps or (scalar and c.outcome[1] != c.args[0]):
            problems.append("char: %s: model %r, Python says scalar=%s" % (
                c.describe(), c.outcome, scalar))
    return problems, n


def panic_table():
    """{kind: cause} from the panic table of docs/diagnostics.md."""
    with open(os.path.join(ROOT, "docs", "diagnostics.md")) as f:
        text = f.read()
    table = text[text.index("## Panics"):]
    return {m.group(1): m.group(2) for m in
            re.finditer(r"^\| `([a-z0-9-]+)` \| [^|]* \| (.*) \|$", table, re.M)}


def eval_arg(text, ty):
    """An independent reading of an argument's BunnyHopper text: integer
    literals and `-`, hex float literals, and the fdiv/fneg helpers."""
    text = text.strip()
    F = "(f16|bf16|f32|f64)"
    m = re.fullmatch(r"fneg_%s\(fdiv_%s\(0\.0, 0\.0\)\)" % (F, F), text)
    if m and m.group(1) == m.group(2) == ty:
        return -math.nan
    m = re.fullmatch(r"fdiv_%s\((-?)1\.0, 0\.0\)" % F, text)
    if m and m.group(1) == ty:
        return -math.inf if m.group(2) else math.inf
    m = re.fullmatch(r"fdiv_%s\(0\.0, 0\.0\)" % F, text)
    if m and m.group(1) == ty:
        return math.nan
    m = re.fullmatch(r"fneg_%s\(0\.0\)" % F, text)
    if m and m.group(1) == ty:
        return -0.0
    if ty in FLOAT:
        if text == "0.0":
            return 0.0
        m = re.fullmatch(r"(-?)(0x[01]\.[0-9a-f]+p-?\d+)", text)
        if not m:
            return None
        x = float.fromhex(m.group(0))
        # the literal's exact value is a value of its type (2.7: else it rounds)
        return x if round_to_float(Fraction(x), FLOAT[ty]) == x else None
    if ty == "bool":
        return {"true": True, "false": False}.get(text)
    if ty == "char":
        m = re.fullmatch(r"'\\u\{([0-9A-F]{1,6})\}'", text)
        return int(m.group(1), 16) if m else None
    if not re.fullmatch(r"[-()0-9 ]+", text):
        return None
    v = eval(text)       # untyped constants are evaluated exactly (2.7)
    return v if INT[ty].fits(v) else None


def cause_names(cause, word):
    """Whether a diagnostics.md cause names word: as a token inside a code
    span (`+ - *`), or as plain text (shift, unary `-`)."""
    if word in cause:
        return True
    return any(word in span.split() for span in re.findall(r"`([^`]*)`", cause))


def self_check_programs(progs):
    """Static checks of the generated programs: arguments say what the
    model evaluated, each predicted panic line holds the failing operation
    (test contract 2), and each panic kind's row in diagnostics.md names
    that operation."""
    problems = []
    kinds = panic_table()
    for prog in progs:
        src = prog.source.splitlines()
        for c in prog.cases:
            call = "%s(" % c.helper_name()
            line = next((l for l in src if "kprint(\"c%d " % c.id in l), None)
            if line is None:
                problems.append("%s: no call of case %d" % (prog.name, c.id))
                continue
            inner = line[line.index(call) + len(call):line.rindex(")")]
            inner = inner[:inner.rindex(")")]
            parts, depth, cur = [], 0, ""
            for ch in inner:
                if ch == "," and depth == 0:
                    parts.append(cur)
                    cur = ""
                    continue
                depth += (ch == "(") - (ch == ")")
                cur += ch
            parts.append(cur)
            for text, v, ty in zip(parts, c.args, c.tys):
                got = eval_arg(text, ty)
                same = (got is not None and
                        ((isinstance(v, float) and math.isnan(v) and math.isnan(got)
                          and math.copysign(1, v) == math.copysign(1, got)) or
                         (got == v and (ty not in FLOAT or
                                        math.copysign(1, got) == math.copysign(1, v)))))
                if not same:
                    problems.append("%s: case %d argument %r is not %r" % (prog.name, c.id, text, v))
        if prog.panic is None:
            continue
        kind, at = prog.panic
        line = src[at - 1] if 0 < at <= len(src) else ""
        if prog.cases:
            c = prog.cases[0]
            if c.kind == "conv":
                sym, word = " as ", "`as`"
            elif c.kind == "un":
                sym, word = "%sa" % UNOPS[c.op][0], "unary `-`"
            else:
                sym = " %s " % (BINOPS.get(c.op) or SHIFTS[c.op])[0]
                word = "shift" if c.kind == "shift" else sym.strip()
            reason = c.outcome[2]
        else:
            sym = {"integer-overflow": " + ", "division-by-zero": " / ",
                   "index-out-of-bounds": "a[idx(3)]"}[kind]
            word = {"integer-overflow": "+", "division-by-zero": "/",
                    "index-out-of-bounds": "index"}[kind]
            reason = None
        if sym not in line or "kprint" in line and prog.cases:
            problems.append("%s: panic line %d is %r, not the failing operation %r"
                            % (prog.name, at, line, sym.strip()))
        if kind is None:
            continue
        cause = kinds.get(kind)
        if cause is None:
            problems.append("%s: panic kind %s is not in diagnostics.md" % (prog.name, kind))
        elif (not cause_names(cause, word) or (reason == "zero" and "by zero" not in cause)
              or (reason == "min-neg1" and
                  ("MIN %s -1" % ("%" if c.op == "rem" else "/")) not in cause)
              or (reason == "nan" and "NaN" not in cause)):
            problems.append("%s: diagnostics.md row %s (%s) does not cover %s, %s"
                            % (prog.name, kind, cause, word, reason))
    return problems


def self_check_parse(compiler, progs, workdir):
    if not os.path.exists(compiler):
        return ["no compiler at %s (make -C bootstrap) for the parse check" % compiler]
    problems = []

    def one(p):
        src = os.path.join(workdir, "parse_" + p.name + ".bhop")
        with open(src, "w") as f:
            f.write(p.source)
        r = subprocess.run([compiler, "check", "--stop-after=parse", src],
                           capture_output=True, text=True, timeout=60)
        if r.returncode != 0:
            return "%s does not parse: %s" % (p.name, r.stderr.strip()[:500])
        return None

    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 4) as ex:
        for res in ex.map(one, progs):
            if res:
                problems.append(res)
    return problems


# ---------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--compiler", default=DEFAULT_COMPILER)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--count", type=int, default=2000,
                    help="random cases added to the boundary set")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--keep", metavar="DIR", help="keep generated programs here")
    ap.add_argument("--self-check", action="store_true")
    ap.add_argument("--list-exclusions", action="store_true")
    args = ap.parse_args()
    if args.list_exclusions:
        print(EXCLUDED)
        return 0

    rng = random.Random(args.seed)
    cases = select_cases(rng, args.count)
    progs = make_programs(cases)
    if args.keep:
        os.makedirs(args.keep, exist_ok=True)
        workdir = args.keep
    else:
        workdir = tempfile.mkdtemp(prefix="kee-arith-")
    ntrap = sum(1 for c in cases if c.traps)
    print("%d cases (%d trapping), %d programs" % (len(cases), ntrap, len(progs)))

    try:
        if args.self_check:
            problems = []
            p, n = self_check_c(cases, workdir)
            print("model vs C: %d cases, %d disagreements" % (n, len(p)))
            problems += p
            p, n = self_check_format(rng)
            print("float formatting: %d values, %d disagreements" % (n, len(p)))
            problems += p
            p, n = self_check_float_c(cases, rng, workdir)
            print("float formatting vs C: %d values, %d disagreements" % (n, len(p)))
            problems += p
            p, n = self_check_char(cases)
            print("char vs Python: %d cases, %d disagreements" % (n, len(p)))
            problems += p
            p = self_check_programs(progs)
            print("program check (arguments, panic lines and kinds): %d programs, %d problems"
                  % (len(progs), len(p)))
            problems += p
            p = self_check_parse(args.compiler, progs, workdir)
            print("parse check: %d programs, %d failures" % (len(progs), len(p)))
            problems += p
            for l in problems[:200]:
                print(l)
            return 0 if not problems else 1

        if not os.path.exists(args.compiler):
            print("no compiler at %s" % args.compiler)
            return 2
        hello = Program("hello", 'pub fn main() {\n    kprint("hello {}\\n", 1 + 1);\n}\n',
                        "hello 2\n", note="hello, world")
        res = build_and_run(args.compiler, hello, workdir)
        if res[0] != "ran":
            print("cannot build a minimal program: %s" % res[1])
            return 2
        problems = []
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
            futs = {ex.submit(check_program, args.compiler, p, workdir): p for p in progs}
            for f in concurrent.futures.as_completed(futs):
                problems += f.result()
        builds = [l for l in problems if "bhopc build" in l]
        for l in problems[:300]:
            print(l)
        if len(problems) > 300:
            print("... %d more" % (len(problems) - 300))
        print("%d programs, %d disagreements%s" % (
            len(progs), len(problems),
            " (%d build failures)" % len(builds) if builds else ""))
        return 0 if not problems else 1
    finally:
        if not args.keep:
            shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
