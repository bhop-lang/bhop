# 2. Lexical structure

## 2.1 Source files

Source files are UTF-8 encoded, with the file extension `.bhop`. A byte order
mark is not permitted. Line endings are LF or CRLF.

Whitespace is space, tab, LF and CR, and nothing else. Any other control
character outside a comment or a literal is an error. Inside a comment, or
a string or character literal, any control character may appear, and in a
literal it stands for itself. Inside a raw string, a
CRLF line ending is read as LF.

## 2.2 Design constraint: context-free grammar

The grammar can be parsed without a symbol table, and has no ambiguities; the
complete grammar is in [Appendix A](A-grammar.md). Whether a name refers to a
type, a value or a module never affects how a construct is parsed. This rules
out C's `a * b;` ambiguity and C++/Rust's `<` ambiguity, and lets every file be
parsed independently and in parallel.

## 2.3 Comments

```c
// line comment
/* block comment; does not nest */
/// documentation comment, attached to the following declaration
```

A documentation comment is one or more consecutive `///` lines before a
declaration, field or enum variant. Its text is the lines with `///` and one
following space removed, joined by newlines. Documentation comments are
ignored by the language; tools, such as the generator of methods (8.3), may
read them.

## 2.4 Identifiers

```
identifier = ( letter | "_" ) ( letter | digit | "_" )*
letter     = "a".."z" | "A".."Z"
digit      = "0".."9"
```

An identifier that is exactly `_` is the *blank identifier*, used to discard
values in bindings and patterns.

Identifiers are ASCII only. This avoids Unicode normalization and visually
confusable identifiers.

## 2.5 Keywords

The following are reserved and cannot be used as identifiers:

```
as        asm       assert    break     catch     const     continue  defer
distinct  do        dyn       else      enum      errdefer  extern    fail
false     fn        for       hermetic  if        import    in        interface
is        let       match     move      mut       not       null      parallel
pub       pure      return    select    self      Self      shared    spawn
struct    task_scope          true      try       type      uninit    union
unsafe    var       while
```

The following are *contextual* keywords. They have special meaning only in the
positions shown, and are ordinary identifiers elsewhere:

| Word | Position |
|---|---|
| `task_local` | before `var` at module level |
| `once` | before `let` at module level, or before `fn` in a function type |
| `static_assert` | at module level as a compile-time assertion |
| `rank` | after `[` before an integer literal in a view type (3.6) |
| `scoped` | before a generic type parameter name (`[scoped W: I]`, 8.2) |
| `kernel` | as a function modifier (`kernel fn`, `kernel? fn`, `extern kernel fn`) |
| `where` | introducing a refinement predicate on a `type` or `distinct` declaration |
| `cancelled` | as an arm of `select` |
| `pinned`, `stack` | in the options of `spawn` |
| `out` | as an output operand clause in `asm(...)` |
| `deadline`, `timeout`, `fail_fast` | in the options of `task_scope` |

`builtin` is not a keyword. It is a predeclared name through which every
other predeclared name can be reached, and nothing may be declared with it
(see [4.1](04-declarations.md#scopes-and-shadowing)).

## 2.6 Operators and punctuation

```
+    -    *    /    %    +%   -%   *%
&    |    ^    ~    <<   >>
&&   ||   !
==   !=   <    <=   >    >=
.==  .!=  .<   .<=  .>   .>=
=    +=   -=   *=   /=   %=   &=   |=   ^=   <<=  >>=  +%=  -%=  *%=
.    ..   ..=  ,    ;    :    ?    ??   ?.   =>   @
(    )    [    ]    {    }
```

There are no `++` and `--` operators. `x += 1` is a statement and has no value,
which removes a class of sequencing questions.

Tokens are formed greedily, so `a??b` is `a ?? b`, and `a??.Red` is
`a ?? .Red`, while `a?.b` is an optional chain (5.5). `a!=b` is `a != b`, so
an asserting unwrap followed by a comparison is written with a space,
`a! == b`. Likewise `v.<w` is `v .< w`, and `a..<b` is `a .. < b`.

## 2.7 Literals

### Integer literals

```
decimal: 0  42  1_000_000
hex:     0xFF  0xdead_beef
octal:   0o755
binary:  0b1010_0101
```

A decimal integer literal other than `0` cannot begin with `0`: `007`,
`0777`, `00` and `0_1` are errors, because C reads `0777` as octal 511, and
reading it as decimal 777 would change the value of a constant copied from
C. Octal is written `0o777`. The rule is about integers: leading zeros are
valid in a floating-point literal (`00.5`, `01.5`), in an exponent
(`1e-007`) and after a prefix (`0x00FF`, `0o007`). A tuple index is a
decimal integer literal, so `t.01` is an error too.

Underscores may separate digits, and only
digits: `1_000` and `0xFF_FF` are valid, `1_`, `0x_FF` and `1__0` are not.

A numeric literal is read together with any letters, digits and `_` that
follow it directly. If the whole is not one of the forms above, it is one
malformed literal, an error: `0x`, `0b102`, `0o8`, `1e`, `12px`. (A `.` is not
part of this, so `1.max()` and `t.0.1` are valid.)

### Floating-point literals

```
1.0   0.5   1e9   2.5e-3   0x1.8p3
```

A floating-point literal must contain a `.`, an exponent, or both; a
hexadecimal one needs both, a `.` and a `p` exponent (`0x1.8p3`, not `0x1p3`).
`1.` and `.5` are not valid. Underscores separate digits as in integer
literals (`1_000.5`), but not in an exponent. After a `.` token, with or without whitespace between, digits always form a decimal integer
literal, so the tuple access `t.0.1` is `t . 0 . 1` (see
[3.3](03-types.md#tuples)).

### Untyped constants

Numeric literals have no type of their own. A literal takes the type required by
its context, and it is a compile-time error if the value does not fit that type
exactly. An integer literal may take a floating-point type if the type
represents its value exactly (`let x: f32 = 1;`); a floating-point literal
never takes an integer type. A literal that nothing gives a type has its
*default type*: `i64` for an integer literal and `f64` for a floating-point
literal.

The same applies to constant expressions built from literals and untyped
constants (`2 * 1024`, see [5.9](05-expressions.md#59-constant-expressions)).
They are evaluated exactly, as integers and rational numbers (an integer
constant stays an integer: `/` and `%` truncate as in
[5.3](05-expressions.md#53-arithmetic), so `7 / 2` is 3), and only the final
value must fit the type its context gives it: `-128`
is a valid `i8`, and `255 + 1 - 1` a valid `u8`, but `200 + 56` as a `u8` does
not fit. A floating-point constant takes a float type by rounding to nearest
(`0.1` as an `f32`); it does not fit if the rounded value is infinite
(`let x: f32 = 1e39;`). `-1` given an unsigned type does not fit either.

Exact evaluation has fixed bounds. Every value computed in evaluating an
untyped constant expression, literals and intermediate results included,
must lie within them:

- an integer constant has a magnitude below 2^512;
- a floating-point constant, written as a fraction in lowest terms, has a
  numerator of magnitude below 2^2048 and a denominator below 2^2048.

These bounds hold every value of every BunnyHopper type exactly, the smallest
`f64` subnormal (2^-1074) included. A value outside them is an error
(`constant-too-large`), reported at the literal or operation that gives it:
`1 << 600` and `1e-1000` are errors. `1e400` lies within the bounds, and
does not fit `f64`.

A floating-point constant whose value is zero has a sign, as in IEEE 754:
`-0.0` is negative zero, negation flips the sign of a zero, and any other
operation whose exact result is zero gives the sign that IEEE 754 gives
under round-to-nearest (`-0.0 + 0.0` is positive zero, `-0.0 * 2.0` negative
zero). A zero keeps its sign when it takes a float type, so
`let z: f32 = -0.0;` is negative zero.

An untyped constant may also take a distinct type whose underlying type it
fits (`let m: Meters = 1.5;`, `m * 2`).

An expected type that no constant can take as its type, `dyn I` (8.6),
a `..dyn I` argument pack (4.2) among them, gives an untyped constant no
type: it takes its default type, and the value then converts as any value
of that type does, so `describe(5)` for `fn describe(x: dyn Format)`
passes an `i64`, and `io.print("{}", 2.5)` an `f64`.

An untyped constant that is the receiver of a method call is not a
context either: it takes its default type, so `3.cmp(4)` is the `cmp` of
`i64`, and `(-0.0).cmp(0.0)` that of `f64`, which is `.Less` (8.5).

The operand of `as` is not a context: an untyped constant converted with `as`
keeps its exact value, and the conversion applies to that value at compile
time (see [5.6](05-expressions.md#56-conversions)).

No later use gives a constant a type. A constant whose expression gives it
no type takes its default type there, at once: `let d = 7;` makes `d` an
`i64`, and a later `let n: i32 = d;` is `type-mismatch`. The same holds for
the constants of a tuple literal, an `if` or `match` expression, or an
array literal written without its element type (see
[5.8](05-expressions.md#58-literals-of-composite-types)) that initializes a
binding without a type: `let t = (s, 1);` is a `(str, i64)`. A tuple
literal without an expected tuple type gives each of its constants its own
default type, whatever the other tuple literals around it hold
([5.8](05-expressions.md#58-literals-of-composite-types)). Constants that
meet in one expression, as the operands of one operator, the branches of an
`if` or the elements of an array literal, take one default type, `f64` if
one of them is a floating-point constant: `let a = if (c) 1 else 2.5;` is
an `f64`, and so is `let x = 1 + 0.5;`. A constant beside a typed value, as
an operand or as a `match` pattern, takes that value's type: after
`let k = 3;`, `k + 1.5` is `float-constant-to-integer`.

For example, the following rules apply to the numeric comparisons of
5.4 in either operand order. A *typed* operand includes a typed `const`
or a `let` whose type was inferred. The integer constant in the third
row must fit the float type exactly (otherwise `constant-does-not-fit`).

<!-- matrix:numeric-comparisons -->
| Floating-point operand | Integer operand | Outcome | Example |
|---|---|---|---|
| untyped | untyped | valid | `1.0 > 2` is `false` |
| untyped | typed | `float-constant-to-integer` | `1.0 > (2 as i64)` |
| typed | untyped | valid | `(1.0 as f64) > 2` is `false` |
| typed | typed | `operand-type-mismatch` | `(1.0 as f64) > (2 as i64)` |
<!-- /matrix -->

In the first row neither operand converts from one type to another.
In the last row a conversion must be written explicitly (5.6).

```c
let a: u8 = 255;     // ok
let b: u8 = 256;     // error: 256 does not fit in u8
let c: f32 = 0.1;    // ok: rounded to nearest f32
let i: i8 = -128;    // ok: the constant -128 fits
let d = 7;           // i64: the default type, at once
let e: f64 = 2;      // ok: 2.0

var sum: u32 = 0;    // a type other than the default is written
for (x in counts) { sum += x; }   // counts: []u32
```

### Character literals

`'a'`, `'\n'`, `'\u{1F600}'` have type `char` (a Unicode scalar value).
A `\xHH` escape in a character literal is at most `\x7F`.

### Byte literals

`b'a'`, `b'\n'`, `b'\xFF'` are integer literals whose value is a single byte:
an ASCII character, a simple escape (`\n \r \t \0 \\ \" \'`), or a `\x`
escape of any byte. `\u{...}` is not allowed (`invalid-char-literal`). Like other integer literals they have no
type of their own, so they compare directly with `u8` values:
`ch >= b'0' && ch <= b'9'`.

### String literals

- `"hello\n"` has type `str`: an immutable UTF-8 string.
- `c"hello"` has type `cstr`: a pointer to NUL-terminated bytes in static
  storage, for C interoperability.
- `b"bytes"` has type `[N]u8`, where `N` is the byte length.

Escapes: `\n \r \t \0 \\ \" \' \xHH \u{H...}`. Since a `str` is always valid
UTF-8, `\xHH` in a `"..."` literal is at most `\x7F`; write other characters
directly or with `\u{...}`. In `b"..."` and `c"..."` literals, `\xHH` may be
any byte.

Raw strings contain no escapes: `r"C:\path\file"`. To include `"`, surround
the string with one or more `#` characters, matched at both ends:
`r#"say "hi""#`. Raw strings may span multiple lines; other string literals may
not.

### Other literals

`true`, `false` (type `bool`) and `null` (the empty value of any optional type).
`null` takes its type from an expected optional type or from an optional
operand of `==` or `!=` beside it; with neither, as in `let d = null;`,
`n == null` for an `n: i32` or `null == null`, it is `type-mismatch`, at
each such `null`. Parentheses change nothing: `(null) == o` is valid for an
optional `o`.
