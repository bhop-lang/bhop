# 5. Expressions

## 5.1 Evaluation order

Operands and arguments are evaluated left to right, and each is fully evaluated
before the next begins. This is a guarantee, not a convention: there is no
unspecified or unsequenced evaluation order in BunnyHopper. The elements of a
composite literal (5.8) are operands too: struct fields in the order they are
written, and array and tuple elements from left to right.

A call fixes its receiver and its arguments left to right, and then makes
the call ([7.3](07-memory.md#fixing-arguments)). An argument that is a
place is *fixed*, not read: its index expressions are computed and
bounds-checked, and nothing more. Any other argument is evaluated to a
temporary.

In an assignment, the right side is evaluated first, then the place on
the left is fixed, including its index expressions and bounds checks, and
then the value is stored (6.2). In `a[f()] = g()`, `g` is called before
`f`, and an out-of-range index traps after `g` has returned. A call on the
right may change the left place: `xs[i] = f(mut xs);` locates `xs[i]` in
the list `f` left.
A compound assignment such as `a[i] += v` evaluates the place once.

### Temporaries

A value produced by an expression and not bound to a name is a *temporary*.
Temporaries are destroyed in reverse order of creation, at the end of the
statement that creates them, except in these places:

- the temporaries of an `if` or `while` condition are destroyed once the
  condition has been evaluated, before the branch or the body runs, at every
  evaluation;
- those of the operand of a `match` or `if let` live until the end of that
  statement, since its bindings stand for parts of the operand
  ([7.4](07-memory.md#74-bindings-of-match-if-let-and-for)), and those of
  the operand of a `for` until the end of the loop;
- those of the operand of `return` or `fail` are destroyed once the result
  is computed, before the function's locals.

## 5.2 Operator precedence

From highest to lowest. All binary operators are left-associative.

| Level | Operators |
|---|---|
| 1 | postfix: `f(...)`, `f(...) do (x) { ... }` (see 5.15), `a[i]` `a.b` `t.0` `a[i..j]`, optional chains `a?.b` `a?[i]` and `a!` (see 5.5) |
| 2 | prefix: `-` `!` `~` `*` (the value in a `Box` or the object of a `shared T`, see 5.10, or the target of a raw pointer, unsafe; postfix binds tighter, so `(*b).x`) `spawn` `move` (see 5.14) |
| 3 | `as` |
| 4 | `*` `/` `%` `*%` |
| 5 | `+` `-` `+%` `-%` |
| 6 | `<<` `>>` |
| 7 | `&` |
| 8 | `^` |
| 9 | `|` |
| 10 | `..` `..=` (non-associative) |
| 11 | `==` `!=` `<` `<=` `>` `>=` `.==` `.!=` `.<` `.<=` `.>` `.>=`, `is` and `is not` (see 5.4) (non-associative) |
| 12 | `&&` |
| 13 | `||` |
| 14 | `??` `catch` (right-associative; see [9.4](09-errors.md#94-handling-catch-and-match)) |
| 15 | `try e` (see [9.3](09-errors.md#93-propagating-errors)), `if (c) a else b` (see 5.12), function literal bodies `fn(x) => e` and `pure fn(x) => e` (see 5.11) |

`return`, `fail`, `break` and `continue` are expressions only on the
right of `??` and `catch`, as an arm of a `match` expression and as a
branch of an `if` expression (see
[9.4](09-errors.md#94-handling-catch-and-match) and 5.12). The operand of
such a `return` or `fail` is a whole expression, which extends as far to
the right as possible, like the forms of level 15.

The forms of level 15 extend as far to the right as possible, so `try`
covers everything after it: `try f().g() + h(x)` covers all three calls. An
operator never takes one of them as its right operand without parentheses:
`a + try f()` is a syntax error, written `try a + f()`.

Unlike C, the bitwise operators bind tighter than comparisons, so
`a & MASK == 0` means `(a & MASK) == 0`. Comparisons do not chain: `a < b < c`
is an error.

Assignment is a statement, not an expression (see
[6.2](06-statements.md#62-assignment)).

## 5.3 Arithmetic

Both operands of a binary arithmetic operator must have the same type, except
that a vector may be combined with a scalar of its element type, which is
applied to every lane (see [3.3](03-types.md#vectors-vect-n)). The broadcast
applies to every lane-wise binary operator, lane-wise comparisons included,
so `v .< 0.0` is a mask. There is no integer promotion and no mixing of signed and
unsigned.

The following table gives the operator domains for two operands of the
**same** type (one operand for a prefix operator). `signed`, `unsigned`
and `float` denote the families of 3.2. `vec` uses the indicated lane
family; `mat` here is square. `same` means the operand type, `mask` a
boolean vector of the same length. The two forms of `-` are separate.
For these types an unlisted operation is invalid (`invalid-operand-type`).

<!-- matrix:operators -->
| Form | Operators | Operand families | Result |
|---|---|---|---|
| prefix | `-` | signed float complex mat vec.signed vec.float | same |
| prefix | `~` | signed unsigned vec.signed vec.unsigned | same |
| prefix | `!` | bool vec.bool | same |
| binary | `+` | signed unsigned float complex mat str vec.signed vec.unsigned vec.float | same |
| binary | `- *` | signed unsigned float complex mat vec.signed vec.unsigned vec.float | same |
| binary | `/` | signed unsigned float complex vec.signed vec.unsigned vec.float | same |
| binary | `%` | signed unsigned float vec.signed vec.unsigned vec.float | same |
| binary | `+% -% *% & \| ^ << >>` | signed unsigned vec.signed vec.unsigned | same |
| binary | `&& \|\|` | bool vec.bool | same |
| binary | `== !=` | signed unsigned float bool char str complex mat vec.signed vec.unsigned vec.float vec.bool | bool |
| binary | `< <= > >=` | signed unsigned float char str | bool |
| binary | `.== .!=` | vec.signed vec.unsigned vec.float vec.bool | mask |
| binary | `.< .<= .> .>=` | vec.signed vec.unsigned vec.float | mask |
<!-- /matrix -->

This table covers the primitives, strings and numeric constructors of
3.2–3.3, not operations specific to other types (e.g. pointer subtraction).
See 3.3 for distinct types, broadcasts and rectangular products, below for
mixed shift amounts, and 5.4 for other equality and ordering rules.

### Integer overflow

| Operation | On overflow |
|---|---|
| `+ - *` | traps |
| `+% -% *%` | wraps (two's complement) |
| `/ %` by zero | traps |
| `MIN / -1`, `MIN % -1` | traps |
| `<< >>` by ≥ bit width | traps |
| unary `-` of `MIN` | traps |

Inside a `kernel fn`, integer `+`, `-`, `*`, unary `-`, and `+=`, `-=`, `*=`
wrap in two's complement instead of trapping; a `kernel? fn` inherits its
caller's mode (see [12.2](12-kernels.md#wrapping-integer-arithmetic-and-kernel-fn)).

Integer `/` truncates toward zero, and `%` has the sign of its left operand:
`-7 / 2 == -3` and `-7 % 2 == -1`, so `(a / b) * b + a % b == a`.

The right operand of `<<` and `>>` may have any integer type. For a vector
left operand, it is a scalar of any integer type, applied to every lane, or a
vector of any integer type with the same number of lanes
(`operand-type-mismatch` otherwise); an amount that is not of an integer
type, or of an integer vector type, is an error (`invalid-operand-type`). A negative
amount, or one at least the bit width of the left operand, traps. Within
range, `<<` shifts bits out without trapping, including into and out of the
sign bit of a signed type: shifts are bit operations, not arithmetic. `>>` on
a signed type is an arithmetic shift. When the left operand of `<<` or `>>` is
an untyped integer constant and the right operand is not, the left operand
takes the enclosing expected integer type (see [8.2](08-generics.md#type-arguments-and-expected-types)),
or `i64` if there is none, and the shift has that type; when both operands are
untyped constants, the shift evaluates as an untyped constant expression (see
[2.7](02-lexical.md#untyped-constants)).

Unary `-` is not defined for unsigned types. The untyped constant `-1`
given an unsigned type does not fit it (see
[2.7](02-lexical.md#untyped-constants)).

The bitwise operators `&`, `|` and `^` take two operands of the same integer
type, and `~` one; they operate on the two's complement representation. They
are not defined for `bool`, which uses `&&`, `||` and `!`.

Saturating and checked arithmetic (returning `?T`) are standard library
functions.

These rules apply in every build mode. A program's meaning does not depend on
how it was compiled. A trap may be reported before the operation that causes it
is reached, under the conditions in
[9.10](09-errors.md#910-panics).

### Floating point

Floating-point `%` is the remainder of division truncated toward zero, with
the sign of its left operand (C's `fmod`). Division by zero follows IEEE 754
and does not trap.

Floating-point arithmetic follows IEEE 754 with round-to-nearest-even. The
compiler never reassociates or contracts floating-point operations (for example
into fused multiply-add). Code that wants a fused multiply-add calls
`math.fma`. Standard library reductions such as `par.reduce` fix their
order of operations by the input alone, never by the number of threads, so
a float reduction gives the same bits on every run
([std 3](../docs/std.md#tasks-and-synchronization)).
Kernels on GPUs may not match CPU results exactly; see
[12.6](12-kernels.md#126-numeric-semantics-on-devices).

### String concatenation

`+` is also defined on two `str` operands, producing a `str` whose bytes are
the bytes of the left operand followed by the bytes of the right operand.
Both operands must have type `str` (`operand-type-mismatch` otherwise);
there is no implicit conversion from other types. No other arithmetic
operator (`-`, `*`, `/`, `%`, `+%`, etc.) is defined on `str`
(`invalid-operand-type`). Compound assignment `s += t` is defined for a
mutable `str` place `s` and a `str` right-hand side `t`, following the
standard evaluation order of [6.2](06-statements.md#62-assignment).

When both operands are constant expressions (5.9), `a + b` is a constant
expression folded at compile time without heap allocation. Otherwise,
concatenation allocates a new `str` at run time (chained `a + b + c` may be
combined into a single allocation). Runtime string concatenation allocates
and is disallowed in `kernel fn` ([12.2](12-kernels.md#122-the-kernel-subset)),
though a compile-time constant `str` concatenation may appear where a
constant string message is permitted (such as `panic`).

## 5.4 Comparison and logic

The comparison operators apply to built-in types only, and call no code.
`==` and `!=` are defined for primitive types other than `void`, raw
pointers and `extern fn` values (by address, two of the same type), `str`,
vectors, matrices and complex numbers, enums whose variants are all unit
variants (including C-style enums), distinct types over a number, `bool`
or `char` (3.3), and
optionals of these (below). They are not defined for `cstr`, where comparing
contents and comparing addresses would both be plausible
(`invalid-operand-type`), between two `cstr` or `?cstr` operands in any
mix: compare `s.ptr()`, or call C's `strcmp`. Only `x == null` and
`x != null` apply to a `?cstr`. `<`, `<=`, `>`, `>=` are defined for integer
and floating-point types, `char`, `str` and distinct types over a number or
`char`, and in
`unsafe` code for two raw pointers of the same type
([13.1](13-c-interop.md#raw-pointer-operations)). Strings compare
lexicographically by bytes, as `memcmp` does, which for UTF-8 is the order
of code points: `"Z" < "a"` and `"ab" < "b"`.

For any other type, a struct, a tuple, an array, an enum with a payload
variant, a `shared T` or a collection among them, the operators are not
defined (`invalid-operand-type`), whatever interfaces the type conforms to.
The method is called instead: `a.eq(b)`, `a.cmp(b) == .Less`. `==` on an
enum is defined only where its type has `==`, an enum whose variants are
all unit variants, so `s == .Empty` for a `Shape` with a payload variant is
`invalid-operand-type`; the variant of any enum is tested with `is`
(below).

In a comparison, as with every binary operator (8.2), each operand gives
the other an expected type when it has one, so `x == .Low` compares with a
variant of `x`'s enum. When neither
has one, as in `.A == .B`, each `.Variant` is `missing-expected-type`.

`x == null` and `x != null` test any optional `x`, whatever its element
type. Two optionals of type `?T` can be compared with `==` and `!=` when `T`
can; `null` equals only `null`. When one operand has type `?T` and the other
`T`, for a `T` that has `==` above, the comparison is allowed: the `T`
operand converts to `?T` (3.10 rule 1), so `opt == 5` is true only when
`opt` holds 5.

`==` and the other comparisons compare floats by IEEE 754, also inside
vectors, matrices, complex numbers and optionals: `nan == nan` is false. The
methods `eq` and `cmp` of the float types use the total order of floats
instead. The table in [8.5](08-generics.md#85-predeclared-interfaces) sets
`==`, `.==`, `<`, `eq` and `cmp` side by side.

On vectors, `==` and `!=` give a `bool`, true when every lane is equal, and
`<`, `<=`, `>` and `>=` are not defined. The lane-wise comparisons `.==`,
`.!=`, `.<`, `.<=`, `.>` and `.>=` compare each lane and give a mask
`vec[bool, N]`; they are defined only on vectors (see
[3.3](03-types.md#vectors-vect-n)).

`&&` and `||` short-circuit. `!` requires a `bool` operand, or one of a
distinct type over `bool`, whose type it gives, as `&&` and `||` do (3.3). There is no
truthiness: conditions must be `bool`. On vector masks, `!`, `&&` and `||`
work lane-wise and evaluate both operands (see
[3.3](03-types.md#vectors-vect-n)).

### Variant tests

```c
let round = s is .Circle;                    // s: Shape, a payload variant
if (tok is not Token.Eof) { advance(); }
```

`e is .V` is `true` when the value of `e` is the variant `V` of its enum,
and `e is not .V` when it is not; both are `bool`. The variant is written
`.V`, or with its enum's name, `E.V` (qualified by a module as a type is,
`m.E.V`), never as a bare name, and nothing is bound: a payload or value
variant is tested without its payload, `s is .Circle`. `e` is a value of
any enum type, payload variants included, or an optional of one at any
depth, `?E` or `? ?E`, which gives `.V` its expected type (8.2); a `null`
is no variant, so for a `null` `o`, `o is .V` is `false` and
`o is not .V` is `true`. `e` is evaluated once and read, never moved: a
place is read where it is, as by a read argument, and a value that is not
a place is a temporary (5.1). `is` and `is not` bind as the comparisons
do and do not chain (5.2).

An operand whose type is neither an enum nor an optional of one is
`invalid-operand-type`, whichever form the variant is written in, and
nothing more is reported; one with no type of its own, such as `.A` in
`.A is .B`, is `missing-expected-type`, and nothing more is reported. A
variant that the operand's enum does not have, written `.V` or `E.V`, is
`unknown-member`, as `.V` is wherever the expected enum has no such
variant (5.8), and an `E.V` whose `E` is not the operand's enum is
`type-mismatch`.

## 5.5 Optional values

```c
let name: ?str = lookup(id);
let n = name ?? "anonymous";        // default if null
if let (s = name) { use(s); }       // see 6.4
```

`a ?? b` evaluates to the value inside `a` if it is not null, and otherwise
evaluates `b`. The left operand `a` must be an optional
(`coalesce-not-optional`); an error union is handled with `catch` (see
[9.4](09-errors.md#94-handling-catch-and-match)). With `a` of type `?T`,
either `b` has type `T` or converts to it, and the result is a `T`, or `b`
has type `?T`, and so has the result, which tries one optional and then
another: with `primary, backup: ?str`, `primary ?? backup` is a `?str`. `b`
is checked with the expected type `T`, which gives a type only to the
forms that have none of their own: an untyped constant, `null`, `.V`,
`.{ ... }` or `.name(...)` as `b`, or as a branch of an `if` or `match`
expression `b`, takes `T` (so `o ?? null` is `type-mismatch` for a `T`
that is not optional). The result is a `?T` exactly when `b`'s own type
is `?T`, an `if` or `match` expression whose branches have the type `?T`
included: with `p, q: ?i32`, `o ?? (if (c) p else q)` is a `?i32`. With
`o: ?i32` and `xs: List[?i32]`,
`o ?? first[i32](xs)` for `fn first[T](xs: []T) T` is `type-mismatch`, and
the second form is written `o ?? first[?i32](xs)`. In the value form, `b`
converts to `T` as a binding with that type would (3.10). An owned left
operand is used by value, so a local binding is moved (see
[7.2](07-memory.md#72-moves)).

Member access through an optional is not implicit: `a.b` on an optional
`a` is an error. It is written with an optional chain or an asserting
unwrap.

### Optional chaining

```c
struct Span { start: ?Pos; name: ?str; }
struct Pos { line: u32; col: u32; }

fn start_line(s: Span) ?u32 { return s.start?.line; }
fn name_len(s: Span) i64 { return s.name?.len() ?? 0; }
fn label(names: ?List[str], i: i64) str { return names?[i] ?? "none"; }
```

`a?.b`, `a?.0`, `a?.m(args)` and `a?[i]` apply to an optional `a`, of any
type `?T`, `?shared T` included. The operation after
`?.` or `?[` and every postfix operation after it in the same postfix
expression (field accesses, tuple indexes, calls, indexing, `!`, and further
optional chains) form the *chain*. `a` is evaluated once. If it is null, the
rest of the chain is not evaluated, its arguments and indexes included, and
the chain's value is `null`: in `a?.b.c(f(x))`, neither `c` nor `f` is
called when `a` is null. Otherwise the rest of the chain is evaluated on
the value inside `a`, as in `a!.b.c(f(x))` (below). Parentheses end a chain:
`(a?.b).c` applies `.c` to the optional.

The chain's value is an optional of the type of the last operation, and is
not nested: when the last operation gives a `U`, the chain gives a `?U`,
and when it gives a `?U` already, the chain gives that `?U`. An expected
type of the chain does not flow into its operations, since a `?U` could
come from a last operation of type `U` or `?U`: the chain's value converts
to it afterwards (3.10). In a generic function it is decided on the
definition, for every instance alike, as for `try` (9.3): a last operation
whose type is a type parameter `T` gives `?T`, so
`fn get[T: Plain](o: ?Cell[T]) ?T { return o?.v; }` called with
`T = ?i32` on a `v` that is `null` returns a non-null `??i32` holding
`null`. A chain whose last operation gives `void`, such as a call of a
method returning nothing, has type `void`, and is an expression statement
like a call (6.9): `s.start?.show();`. `a?.b?.c` chains through several
optionals, and `a?.b ?? d` gives a default, since a chain binds tighter than
`??`.

The value inside `a` is reached in place, as by `a!`: `a?.items.len()`
neither moves nor copies `a`, and a receiver or argument reached through a
chain is passed as the place it stands for (7.3). The chain's own value, when
its last operation is a field, tuple element or element, is that part read
out by value: it is copied when its type is copied implicitly (3.1), and a
part of an owned type, such as `a?.items` for a `List` field, cannot be
taken by value from inside the optional (`move-out-of-place`); it is
reached with `if let`, or used in place, as in `a?.items.len()`.

A chain reads; it never writes the value inside the optional. It is not a
place: it cannot be assigned or compound-assigned (`a?.b = v`,
`a?.b += v`), passed as a `mut` argument, or be the receiver of a method
with a `mut self` receiver (`chain-not-assignable`): with `o: ?Counter`,
`o?.inc()` is an error, and is written `if let (c = mut o) { c.inc(); }`.

`?.` and `?[` apply only to optionals. On any other type they are an error
(`chain-on-non-optional`), and on an error union an error of its own
(`chain-on-error-union`), since an error is not null: a success value is
reached with `try` (9.3), as in `try f().b`, and within the operand of
`try` an error union is unwrapped before a chain continues from it, so
`try f()?.b` applies to an `f` returning `?T ! E`.

### Asserting unwrap

```c
fn first_line(s: Span) u32 { return s.start!.line; }   // s.start is not null here
```

`a!` is the value inside an optional `a`. If `a` is null, it panics
(`unwrap-null`), reported at the `!`. It applies only to optionals: on any
other type, an error union included, it is an error
(`unwrap-non-optional`).

`a!` denotes the value inside `a` the way `a.f` denotes a field: when `a` is
a place, so is `a!`, mutable when `a` is. A field, method or index through
it works in place (`opt!.len()` does not move `opt`), `a!.x = 1` assigns
inside a `var a: ?Point`, and `f(mut a!)` passes the value inside `a` as a
`mut` argument. Used as a whole by value, `a!` uses `a` by value, as `??`
does: an owned local is moved (see [7.2](07-memory.md#72-moves)).

`a!=b` is `a != b`, since tokens are formed greedily (2.6): an unwrap
compared with `==` or `!=` is written with a space, `a! == b`. `!` binds
tighter than any prefix operator: `!a!` is `!(a!)`, and `-a!` is `-(a!)`.
In kernel code, an unwrap of a null traps like an out-of-range index
([12.6](12-kernels.md#126-numeric-semantics-on-devices)).

## 5.6 Conversions

`x as T` converts numeric values, `char`, `bool`, C-style enums, distinct
types, and vectors. The target `T` is a named type, possibly with generic arguments; it is
never a pointer, optional or function type, so `x as T * y` multiplies:

<!-- matrix:casts -->
| From | To | Behavior |
|---|---|---|
| integer | integer | exact if the target holds every source value (`u8` → `i16`, `i32` → `i64`); otherwise traps if the value is out of range |
| integer | float | rounds to nearest, ties to even; never traps, and a value too large for the float type becomes `inf` |
| float | integer | truncates toward zero, then traps if the result is out of range; traps on NaN |
| float | float | rounds to nearest |
| `bool` | integer | `false` is 0, `true` is 1 |
| `char` | integer | the scalar value; traps if it is out of range, as integer → integer |
| integer | `char` | traps if the value is not a Unicode scalar value |
| C-style enum | integer | the variant's value; traps if it is out of range, as integer → integer |
| integer | C-style enum | traps if no variant has the value |
| `T` | `distinct T` | exact in both directions |
<!-- /matrix -->

Since a float is truncated before the range check, `-0.9 as u8` is 0,
`255.5 as u8` is 255 and `-128.5 as i8` is -128, while `256.0 as u8` traps.
`'é' as u8` is 233, and `'é' as i8` traps. `bool` does not convert to floats.
A distinct type converts only to and from its own underlying type; a
conversion between two distinct types goes through the underlying type.
A value also converts to its own type, unchanged, whatever that type is:
`flag as bool`, `p as Point` and `d as Meters` are valid when `flag`, `p`
and `d` already have those types.

A vector converts to a vector type with the same number of lanes, each lane
by the table above: `i32x4 as f32x4`. The conversion traps if the conversion
of any lane would. Any other conversion of a vector, such as
`f32x4 as i32x3`, is an error.

An untyped constant operand (see
[2.7](02-lexical.md#untyped-constants)) gets no type from the conversion,
and its default type does not apply. The conversion applies to its exact
value, as an integer or as a float, at compile time, and its result is a
typed constant (5.9). A conversion that would trap at run time is a
compile-time error. So `16777217 as f32` is 16777216.0, `1.5 as i32` is 1,
`65 as char` is `'A'`, `18446744073709551615 as u64` is valid and `5 as Meters`
is a `Meters` (a `distinct f64`), while `300 as u8`, `-1 as u8`,
`256.0 as u8` and `3000000000 as i32` are errors.

For a distinct type `D` whose underlying type is `U`, `c as D` is
`(c as U) as D`: the constant is converted to `U` by the table. So for
`type Count = distinct u32;`, `2.5 as Count` is 2.

Two functions of `std/math` give non-trapping conversions:
`math.truncate[T](x)`, which keeps the low bits of an integer, and
`math.try_as[T](x) ?T`, which gives `null` where `x as T` would trap
([std 13.3](../docs/std.md#133-integers)). They are built in, as
`bitcast[T](x)` is (13.1): `T`, the target, is their only type argument,
written at every call, and the source type is the type of `x`, never
written; an untyped constant `x` has its default type there (2.7): one of the exceptions of 8.2 to the rule that every type argument
is written. `math.truncate[u8](x)` with `x: u32` is valid, and
`math.truncate[u32, u8](x)` is `type-argument-count`.

Reinterpreting bits (`bitcast`) and pointer conversions require `unsafe` (see
[chapter 13](13-c-interop.md)).

## 5.7 Indexing and slicing

Indexing and slicing apply to the built-in sequences: arrays, slices,
`List`s, N-dimensional views and vectors, and to `str` (below). `a[i]` is
the element at index `i`, a place
([7.3](07-memory.md#places)), mutable when `a` is a mutable place or a
mutable slice or view. Indexing a value of any other type, a declared type
included, is `invalid-operand-type`; such a type gives access to its
elements through its own methods, passing an element down to a block where
it must not be copied (5.15). `i` must be `i64` (`index-not-i64`). An
out-of-range index (negative or `>= len`) traps, even when it is a constant and the array's length
is known: this is not a compile-time error. Indexing a `List[T]` traps the
same way, with `index-out-of-bounds` reported at the indexing expression.

Arrays and slices have the built-in methods `a.len() i64`, the number of
elements, and, when the element type `T` has `==` (5.4),
`a.contains(x: T) bool`, whether some element equals `x`:
`[3]u8{ b' ', b'\t', b'\n' }.contains(ch)`. They are the methods of `Len`
and `Contains[T]` (8.5).

Slices and `List`s whose element type `T` is plain (3.1) have the built-in
method `s.to_array[N]()`, which behaves as if declared
`fn to_array[N: i64](self) ?[N]T`: it gives a copy of the elements as an
array when `s.len() == N`, and `null` otherwise. `N` is written; an array is
sliced first (`a[..].to_array[4]()`), and a `str` through `s.as_bytes()`. A
non-constant `N` is `non-constant-argument`, and a `T` that is not plain is
`constraint-not-satisfied`. With `!` it is the usual way to read a
fixed-size field out of a byte buffer, with the conversions of 3.2:

```c
fn read_u32(buf: []u8, at: i64) u32 {
    return u32.from_le_bytes(buf[at..at + 4].to_array[4]()!);
}
```

A vector is indexed by lane, `v[i]` (see [3.3](03-types.md#vectors-vect-n)).

An N-dimensional view (see [3.6](03-types.md#n-dimensional-views)) takes one
index per dimension: `v[i, j]` is the element in row `i` and column `j` of a
rank-2 view. Each index is `i64` and traps if it is negative or not below its extent
(`index-out-of-bounds`). The element is a mutable place when the view is
mutable; an element of a view expression, which is read-only (3.6), is
mutable only where `mut` is written on it: `f(mut s.reshape(2, 3)[i, j])`. With a range in every position, `v[r0, r1]` is a view of the same
rank over that block, with the same strides; each range follows the rules
for slices. With a range in one position and indices in the others,
`v[i, ..]` or `v[.., j]` is a slice of that row or column, and traps if
the stride of the range's dimension is not 1 (`non-contiguous-view`). A
block or slice of a mutable view written as a `mut` argument,
`f(mut v[0..2, ..])`, is mutable, as a slice of a mutable place is.

Only views take more than one index. It is an error (`index-arity`) to
index a view with another number of positions than its rank, or with a mix
of ranges and indices other than exactly one range, and to index a value of
any other type with more than one.

`a[i..j]` stands for a slice of elements `i` up to but not including `j`, and
`a[i..=j]` one that includes `j`;
`a[i..]` and `a[..j]` omit a bound, and `a[..]` is the whole sequence. An
inclusive slice needs its upper bound: `a[i..=]` is an error.
Slicing traps if `i < 0`, `i > j`, or `j > len` (`index-out-of-bounds`). `a[i..=j]`
is `a[i..j + 1]`, where `j + 1` is computed exactly, so it never overflows:
with `j` the largest `i64`, `a[0..=j]` traps with `index-out-of-bounds`,
never `integer-overflow`. So `a[i..=j]` is empty when `i >= 0` and `j + 1 == i`, as
`a[1..=0]`, and traps when `i < 0`, `i > j + 1`, as `a[2..=0]`, or when `j >= len`. Slicing applies to arrays, slices, `List`s,
`StringBuilder`s (as bytes) and `str`; slicing a value of any other type,
a declared type included, is `invalid-operand-type`. A slice is a parameter-only type
([3.6](03-types.md#36-parameter-only-types)), so a slice expression is
written only where a parameter receives it: as an argument of a call,
`f(xs[a..b])`, as the receiver of a method, `xs[a..b].len()`, or as the
operand of a `for` (6.5). Anywhere else, such as the initializer of a
`let`, it is `parameter-only-type`. It stands for the place
`a[some element]` of 7.3, and is passed without a copy. The same holds for
a block of an N-dimensional view, `v[r0, r1]` (below). A slice expression
is read-only, also of a mutable place or a mutable slice; written as a
`mut` argument, `f(mut a[i..j])`, of a mutable place or a mutable slice,
it is a `[]mut T` (3.6).

A `str` is indexed and sliced by Unicode scalar position (not by byte or
by grapheme cluster). `s[i]` returns a `char`; `s[i..j]` returns a `str`
sharing the original buffer. The same range and bounds checks apply as for
other sequences, with the length in scalars. Neither is a mutable place.
Locating a scalar by position can require scanning from the start.
`s.as_bytes()[i]` indexes the encoding. `s.slice_bytes(i, j)` shares an
exact byte range: bounds are checked first (`index-out-of-bounds`), then
both ends must be character boundaries (`not-char-boundary`).

```c
let s = "aé!";
let c = s[1];              // 'é'
let t = s[1..2];           // "é"
let b = s.as_bytes()[1];      // 0xc3
let u = s.slice_bytes(1, 3); // "é"
```

The compiler removes bounds checks it can prove redundant. Some forms are
check-free by construction, such as `for (x in xs)` and
`for (i in 0..xs.len()) { xs[i] }` when `xs` is not modified in the loop.

## 5.8 Literals of composite types

```c
let p = Vec2{ x = 1, y = 2 };
let s = Shape.Circle{ center = p, r = 3 };
let e = Shape.Empty;
let a = [3]f32{ 1, 2, 3 };
let b = [_]{ 1, 2, 3 };                     // [3]i64
let z = [100]u8{};                          // all zero
let o: ?Vec2 = null;
```

A slice type has no literal: `[]T{ ... }` is `type-mismatch`, and the
literal is written with an array type. An array literal `[N]T{ ... }` has exactly `N` elements, or none, which makes
every element the zero value of `T`; with `N > 0`, `T` must have one
(`no-zero-value`, see [4.1](04-declarations.md#initialization)). Any other
number of elements is an error (`array-literal-length`).

The length may be written `_`: `[_]T{ e1, ..., en }` has type `[n]T`, and
`[_]T{}` is a `[0]T`, the same as `[0]T{}`. `_` is
a length only in an array literal: a type `[_]T` anywhere else, such as in a
declaration, a parameter or a field, is an error (`cannot-infer-type`).

The element type may be left out, with either length: `[_]{ 1, 2, 3 }`,
`[3]{ 1, 2, 3 }`, `[100]{}`. It is then taken from the expected type, else
from the elements; never from a later use. When the
expected type is an array type `[M]T`, a slice type `[]T` or `[]mut T`, or
`?A` or `A ! E` for such a type `A`, each element has `T` as its expected
type; the literal is a `[N]T`, which then converts as in 3.10, such as to
a slice parameter. Otherwise the elements are typed like
the branches of an `if` expression (5.12): an untyped constant takes the
type of the other elements, and a typed value never converts, so
`[_]{ a, b }` with `a: i32` and `b: i64` is an error (`type-mismatch`). Elements that are all untyped constants and that nothing
else gives a type take their default type (see
[2.7](02-lexical.md#untyped-constants)): `i64`, or `f64` when one of
them is a floating-point constant. So the empty literal `[_]{}` takes its
element type from the expected type, as in `sum([_]{})` for
`fn sum(xs: []i32)`. `[N]{}` or `[_]{}` with no expected type is an error
(`cannot-infer-type`).

An expected type of any other kind, such as `dyn I`, gives the elements no
type: the literal is typed by itself, as with no expected type, and then
converts as its array type does (3.10). So for `fn count(x: dyn Len)`, `count([_]{ 1, 2 })` passes a
`[2]i64`, as `let a = [_]{ 1, 2 }; count(a);` does. An array has no
`format` (3.3), so `io.print("{}\n", [_]{ 0.5, 2 })` is `type-mismatch`.

```c
let xs = [_]{ 1, 2.5, 3 };                  // [3]f64
let ys: [4]u8 = [_]{ 1, 2, 3, 4 };
let zs = [_]f32{ 0.5, 1 };                  // [2]f32
var acc: [8]u32 = [8]{};                    // [8]u32, from the expected type
acc[0] = total;                             // total: u32
```

An array literal always begins with its length in brackets: `[1, 2, 3]` and
`.{ 1, 2, 3 }` are not array literals.

A tuple literal `(e1, ..., en)` has the tuple type of its elements. Where
the tuple literal itself has an expected tuple type, that type gives each
element its element type (8.2), and a constant that does not fit it is an
error at the constant (2.7). Otherwise each untyped constant element takes
its default type at once (2.7), `i64`, or `f64` for a floating-point
constant, whatever the other elements are. Nothing else gives a position a
type: no expected type flows between the tuple literals that are elements
of one array literal, nor backward through an element access `(...).k`.
So `[_]{ (1, 2.5), (3, 4.0) }` is a `[2](i64, f64)`, while
`[_]{ (1, 2), (2.5, 3) }` has elements of two types, `(i64, i64)` and
`(f64, i64)`, and is `type-mismatch` by the rule for arrays above, as
`[_]{ ("x", 1), ("y", x) }` with `x: u8` is; the array's element type is
written there, `[_](str, u8){ ("x", 1), ("y", x) }`. `let b: u8 = (300, 1).1;`
is `type-mismatch`: the tuple is an `(i64, i64)`.

Vector and matrix literals follow the element-count rule of array literals,
with lanes and columns, and a complex literal names the fields `re` and
`im` (see [3.3](03-types.md#built-in-numeric-types)):

```c
let v = f32x4{ 1, 2, 3, 4 };
let m = f32x2x2{ f32x2{ 1, 0 }, f32x2{ 0, 1 } };
let z = c64{ re = 1, im = -1 };
```

A value variant (3.3) is built by calling it with its value:
`Value.Int(5)`. The value has the variant's type as its expected type.
A variant built in another shape than it declares is an error
(`type-mismatch`), with its enum's name or with `.`: a unit variant with
a value or a payload (`Value.Unit(1)`, `Shape.Empty{}`), a payload variant
without its payload or with a value (`Shape.Circle`, `Shape.Circle(1)`),
and a value variant without exactly one value or with a payload
(`Value.Int`, `Value.Int()`, `Value.Int(1, 2)`, `Value.Int{}`).

When the expected type is known, the type name may be replaced by `.`:

```c
let s: Shape = .Circle{ center = p, r = 3 };
let v: Value = .Int(5);
draw(.Empty);
```

For a struct, the whole name may be left out, which suits options arguments.
A payload type `E.Variant` is a struct (3.3), so it may be built the same
way:

```c
var f = try fs.open("log.txt", .{ append = true, create = true });
let c: Shape.Circle = .{ center = p, r = 3 };
```

In the same way, `.name(args)` calls the associated function `name` of the
expected type, which must return that type:

```c
let roles: List[Role] = .new();
let b: Box[Stats] = .new(Stats{});
```

If the expected type is an optional `?T` or an error union `T ! E`, each of
these forms, `.Variant`, `.Variant{ ... }`, `.Variant(v)`, `.{ ... }` and `.name(args)`,
refers to `T`, looking through both layers of `?T ! E`. The value then converts to the expected type as
a `T` does (3.10). `.name` may also return the expected type itself: with
`fn Counter.maybe(n: i32) ?Counter`, `let c: ?Counter = .maybe(3);` is
valid. So with `enum L { A; B; }`, `g(.A)` for `g(x: ?L)`, `x == .A` for
`x: ?L`, and `return .A;` in a function returning `L ! E` are valid. The
error side of an error union is never looked into: to fail with a
variant, write `fail .V`, whose expected type is `E` (9.2).

A variant named after `.` or after its enum's name that the enum does not
have is an error (`unknown-member`), in an expression and in a pattern:
where a `sync.LoadOrder` is expected, `.Release` names nothing, since
`LoadOrder` has no `Release` variant. Where the expected type is neither an
enum nor an optional or error union of one, `.Variant` and `.Variant{ ... }`
are `type-mismatch` (`let e: i32 = .Red;`, `if (.Red)`), and `.name(args)`
calls an associated function of that type, so a name it does not have is
`unknown-member` (`let n: i32 = .Int(5);`). Where the expected type is
neither a struct nor an optional or error union of one, `.{ ... }` is
`type-mismatch` (`let n: i32 = .{};`). `missing-expected-type` is only for a
context with no expected type.

A union literal (see [3.9](03-types.md#39-untagged-unions)) has the form of a
struct literal and names exactly one field: `Bits{ f = 1.0 }`. It sets that
field, and the other bytes of the union are zero. A union literal with no
field or with more than one is an error. It needs no `unsafe`.

## 5.9 Constant expressions

A constant expression is one of:

- a literal;
- a named constant: a `const`, local or module-level;
- an operator, `as` conversion, or `if` expression applied to constant
  expressions (for `if`, its condition and both branches);
- `sizeof(T)` and `alignof(T)`, the size and alignment of `T` in bytes, of
  type `i64`, and `a.len()` where `a` is a name of fixed array type, of type
  `i64`: only the type of `a` is used, so `a` may be any binding;
- an array, struct, tuple, or C-style enum literal whose elements are
  constant expressions;
- a vector, matrix or complex literal, or a broadcast `T(s)`, whose elements
  are constant expressions; a swizzle or lane `v[i]` of a constant vector, a
  column `m[c]` or element `m[c][r]` of a constant matrix, and the part
  `z.re` or `z.im` of a constant complex number, with constant indexes.

A `let` is never a named constant, whatever its initializer, so in
`let x: u8 = 200; let y = x + 100;` the addition traps at run time. A
module-level `let` cannot appear in a constant expression.

Function calls are not constant expressions. There is no compile-time execution
of user code. The reserved embedding initializers (4.1) are permitted only at
module-level `const` declarations, not as general expressions. The resulting named
constants are fixed-type constant values and may be referenced by ordinary constant
expressions.

A constant expression is *untyped* if it is built only from literals and
untyped `const`s (normally a `const` without a type, excluding embedded-input
constants and their aliases, see
[4.1](04-declarations.md#41-bindings)), with operators other than the
wrapping `+%`, `-%` and `*%`, and `if`: so
`const X = if (1 < 2) 3 else 4;` is untyped, and `let y: u8 = X;` is
valid. The branches of an untyped `if` need not have the same kind of
constant: `if (B) 1.5 else 2` is a floating-point constant, which takes the
type of its use. It is evaluated exactly, within the
bounds of [2.7](02-lexical.md#untyped-constants) (`constant-too-large`), and
takes its type from its context, like a literal. Any other constant expression is
*typed*: it involves a `const` with a type, a conversion with `as`,
`sizeof`, `alignof` or `len()`, or a vector, matrix or complex literal or
broadcast, which names its type. The operand of `as` may itself be untyped; it
is converted from its exact value (see
[5.6](#56-conversions)).
Wrapping is defined only in a type, so an expression that applies `+%`,
`-%` or `*%` is typed: its untyped operands take the type its context gives
the whole expression, as a literal would (`i64` when nothing gives one), and
it wraps in that type. `let y: u8 = 255 +% 1;` is 0, while
`const X = 255 +% 1;` is the `i64` 256, so `let y: u8 = X;` is an error
(`type-mismatch`).
Arithmetic on typed constants is done in their type, and overflow there is a
compile-time error, as is an `as` conversion of a constant that would trap.
An operation of a constant expression, untyped or typed, that has no
value is an error too, reported at the operation: `/` or `%` by zero,
integer or floating-point (exact evaluation has no infinity, so
`1.0 / 0.0` is an error, not a constant infinity), and a shift by a
negative amount or, in a typed shift, by at least the bit width of its
left operand (5.3). All these are `constant-overflow`.
For a float type, an operation on finite typed constants whose result is
infinite or NaN overflows, a float → float `as` included: with
`const H: f16 = 65504.0;`, `H * 2.0` and `1.0e10 as f16` are errors.
An `as` conversion from an integer to a float type is the exception: it
never traps, and gives the constant infinity when the value is too large
(5.6).
So is `f32x2{ 0, 1 } / f32x2{ 0, 1 }`; to get a NaN lane at run time,
divide a `let`.

A constant expression evaluated at compile time (a `const` initializer, an
array length, a field default, an enum value) whose lane, column or element
index is past the end is an error (`constant-index-out-of-bounds`).
Elsewhere in a function body, the same index traps at run time (5.7).

A type whose size exceeds the target's maximum object size is an error, so
`sizeof(T)` always fits in `i64`. The limit is implementation-defined.
The error is reported once for each such type, where it is written, or at
the declaration of a struct, enum or union that exceeds the limit although
the types of its fields do not; never again at a type that contains one
already reported, or at the uses of such types.

## 5.10 Boxes and handles

`Box[T].new(v)`, or `.new(v)` where a `Box[T]` is expected, moves `v` into
a new heap object and gives a `Box[T]`, its
only owner ([3.4](03-types.md#34-owned-types)); `share(v)` moves it into a
new immutable object and gives a `shared T`
([3.5](03-types.md#35-counted-types),
[7.7](07-memory.md#77-sharing)). If memory cannot be allocated, the program
panics. The predeclared functions `take`, `replace`, `swap`, `share` and
`unshare` are built in and take their type from their first argument, so
no type argument is written for them: `share(d)`, `take(mut x)`; one
written, as in `take[i32](mut x)`, is `type-argument-count`. Every
other generic function, method and type is called with its type arguments
written ([8.2](08-generics.md#type-arguments-and-expected-types)). Code that must handle allocation failure uses the `try_` functions
and methods of the standard library, such as `try_push`. In freestanding
environments, the runtime's allocator can be replaced.

For `b` of type `Box[T]`, `*b` is the boxed value. It is a place
([7.3](07-memory.md#places)), a part of `b`, so it is mutable when `b` is
a mutable place, and overlaps `b`: `(*b).x += 1`, `f(mut *b)`. For `s` of
type `shared T`, `*s` is the object, a place that is never mutable (6.2):
`show(*s)` passes it to a read parameter without a copy. `*` is the only
way to the value behind a box or a handle: a field, element or method of
`T` is written on `*b` or `*s`, as `(*b).x` and `(*s).len()`, never on `b`
or `s` (3.4, 3.5). Used by value,
`*b` and `*s` are copied when `T` is copied implicitly (3.1); a value of an
owned type is not moved out of either (`move-out-of-place`): it is taken
out of a box with `take(mut *b)`, and out of a
`shared T` by `unshare(s)` (7.7).

## 5.11 Function literals

```c
sort.sort_by[i64](mut xs, fn(a, b) => b.cmp(a));    // descending
var seen: u32 = 0;
xs.retain(fn(x) { seen += 1; return x > 0; });     // xs: List[i64]
let square = fn(x: f64) => x * x;                   // no expected type: shared fn(f64) f64
```

A function literal is written `fn(params) R { ... }`, or `fn(params) => e`,
whose body is the single expression `e` and whose result is its value.
Either form may begin with `pure` or `hermetic`, which the literal then is
(below): `pure fn(x) => x * 2`. The
`=>` form extends as far to the right as possible, like `try` (5.2). Its
value is returned as by `return e;`, so every rule on what a `return` may
move (7.2) applies to `e` alike, parenthesized or not. A literal is a
function of its own: `return` in it returns from the literal, and it never
leaves the function around it, unlike a block (5.15).

When the literal has an expected function type, or an optional of one, such
as a parameter type, with the callee's written type arguments substituted
in it, or a binding's declared type, its parameter types, their modes and
its result type may be left out and are taken from that type; a
parameter is then written as its name alone. Written types must match the
expected ones. Without an
expected type, each parameter's type must be written (`let f = fn(x) => x;`
is `cannot-infer-type`, reported at the parameter and not again at the
binding), and the result type is
inferred from the body: from the values of the `return` statements of a
block (`void` if there are none), and for `fn(params) => e` from those of
`{ return e; }`, the `return`s in `e` included, so that `fn(c: bool) => if
(c) return 1 as u8 else 2` returns a `u8`. Several `return`s give the
type as the branches of an `if` expression do (5.12), in the order they
are written, a value after the `return`s in it, as `e` is: the first value whose
type is not `never` and that is neither an untyped constant nor `null`
gives the type, a `return;` giving `void`, and every other value is then
checked against it as a `return` in a function of that result type is. An
untyped constant takes the type when it can, `null` only an optional
type, and a value of another type is `type-mismatch`, at it. An untyped
constant that cannot take the type is `type-mismatch` at the later of it
and the value that gives the type, and so is a `return;` beside a value,
or a value beside a `return;`, but as `return-mismatch`. Untyped constants
alone default together (2.7): `return 1` and `return 1.5` give `f64`.
`null` alone is `type-mismatch`, at each. Such a literal has the type
`shared fn`, with the `pure` or `hermetic` it is written with. With an
expected type, the literal has that type's kind, `fn`
or `shared fn`, also when the expected type is an optional of a
`shared fn` (3.10).

A mismatch in a literal's parameter count, parameter types or modes does
not stop checking its body. A parameter with a written type keeps that type
and its written mode (read when omitted). A parameter written as a name
alone takes the type and mode of the expected parameter at the same
position, where one exists. A surplus parameter written as a name alone
has no type: it is bound in the body, and its uses add no type-dependent
diagnostics. The count mismatch is not also `cannot-infer-type`, since
the literal has an expected function type. Each written parameter type
and mode is checked against its expected counterpart where one exists,
even when the counts differ. A written result type is checked against the
expected result type, but remains the return type used to check the body,
even on mismatch. When the result type is omitted, the expected result
type is used despite parameter count, type or mode errors. Each signature
component is checked independently. A pure literal’s parameter restrictions
are checked on these retained types and modes, including written surplus
parameters.

A function literal may use the variables of the enclosing function. What
that means depends on the function type it is converted to
([3.7](03-types.md#37-function-types)):

- **`fn(...) R`** is a parameter-only type (3.6), so such a literal is
  written only as an argument for a `fn` parameter, and lives only during
  that call. It uses the enclosing function's variables in place, reading
  them and writing them as its body says: assigning one, also by compound
  assignment, passing it as a `mut` argument or to a `mut self` receiver,
  writes it, and the variable must then be a mutable place (6.2). The
  places of the enclosing function that the literal names, each a variable
  or a part of one with its path (7.3), such as `p.a` or `xs[i]`, count as
  arguments of the call it is given to, written when the literal writes
  them and read otherwise, under the rules of [7.3](07-memory.md#overlap) and
  [7.5](07-memory.md#75-blocks-and-function-literals): with
  `fn apply(xs: mut List[i64], f: fn(i64))`, `apply(mut xs, fn(x) { seen += x; })`
  is valid, while `apply(mut xs, fn(x) { xs.push(x); })` is
  `overlapping-arguments`. Since the callee may call it more than once, the
  literal cannot move a variable it uses out (`move-out-of-place`, also for
  `move x`, 5.14). It allocates nothing.
- **`once fn(...) R`** is an owned, storable function value. A literal made
  for this type captures plain and counted values by copy and owned values by
  move. As for a stored `shared fn`, captures must be storable and `Send`.
  Calling the value consumes it before entering the body. The body may
  therefore move a capture out; captures not moved out are destroyed on exit.
  Dropping an uncalled value destroys its captures without calling the body.
  It does not convert to a reusable `fn` or `shared fn`.
- **`shared fn(...) R`** is a reusable function type that is stored: in a
  binding, a field, a collection, or given to `spawn`. A literal converted
  to it copies each variable it uses at the point where the literal is
  evaluated, a plain or counted value by copying it, an owned one by moving
  it, so that the variable is moved there (7.2). Inside the literal these
  copies are read-only, since changing a copy would not change the
  variable: assigning one is `assign-to-immutable`, passing it as a `mut`
  argument `mut-of-immutable`, and moving one out, as the literal
  may be called again, `move-out-of-place` (`fn() => x.clone()` copies it
  instead). A variable of a parameter-only type, such as a slice, a `dyn I`
  or `fn` parameter, or a block parameter, cannot be copied into it
  (`parameter-only-type`, reported at its first use in the literal). Each
  capture must also satisfy structural `Send` (11.2), or its first captured use
  is `capture-not-sendable`: a stored closure cannot conceal task or scope
  authority. Parameter-only capture errors retain precedence. The
  literal is allocated as a counted object (3.5), except one that uses no
  variable, which is static (3.7). State that a stored callback must change
  belongs to a controller-owned struct with a mutable method; a stored callback
  returns owned results instead of changing captured state (chapter 11).

A literal written `pure` or `hermetic` is a function of that kind (see
[3.7](03-types.md#37-function-types)): its body is checked as the body of a
function declared so is, as hermetic code by the rules of
[14.1](14-contracts.md#141-pure-and-hermetic-functions), and a `pure`
literal, like a pure function, has no `mut` parameter and no parameter of
a mutable slice or view type (`impure-operation`, at the parameter). A
literal written without either word is neither, whatever its body does,
and is not given where a `pure` or `hermetic` function type is expected
(`type-mismatch`, at the literal, as for any function that is not of that
kind, 3.7): for `count_if` of 3.7, `count_if(xs, fn(x) => x > 0)` is an
error and `count_if(xs, pure fn(x) => x > 0)` is valid. A literal in a
`pure` or `hermetic` function, and the body of a decorated `pure` or
`hermetic` function (4.8), is hermetic code too, as part of that
function's body, while its type has only the word it is written with.
Hermetic code in a literal may read the variables it uses but not modify
them: assigning to one, also by compound assignment, passing it as a `mut`
argument or to a `mut self` receiver is `impure-operation`, reported at
that use. Its own locals and its `mut` and `move` parameters stay mutable.

```c
let job: shared fn() = fn() { compress(chunk); };                 // moves chunk
let greet: shared fn(str) = fn(name) { io.print("{}{}\n", prefix, name); };  // copies prefix
```

## 5.12 Conditional expressions

```c
let sign = if (x < 0) -1 else 1;
let size = if (n < 1024) "small" else if (n < 1048576) "medium" else "large";
```

`if (c) a else b` evaluates the condition `c`, which must be `bool`, and then
exactly one of `a` and `b`. The expected type of the `if` expression, if it
has one, is the expected type of each branch (8.2), so
`let o: ?Node = if (found) n else null;` converts `n` to `?Node`: a branch
converts as a binding does (3.10). If any branch or arm has no type, or
cannot convert to the expected type, the whole `if` or `match` has no
type. This includes a constant whose value does not fit the expected
type. Every branch or arm is still checked against that expected type;
its errors and independent placement errors remain, but expressions
using the conditional report no further errors that depend on its type
([diagnostics](../docs/diagnostics.md)). An error that preserves a branch's
type and does not prevent its conversion does not make the conditional
typeless. Otherwise the branches
must then have the same type, or one may have type `never`. Without an
expected type, the first branch or arm whose type is not `never` and that
is not an untyped constant gives the type, and each later one of another
type, other than `never`, is `branch-type-mismatch`, at that branch or arm.
An untyped constant branch or arm takes that type when it can (2.7), and
is `constant-does-not-fit`, at the constant, when its value does not fit.
When no branch or arm gives the type, every one being an untyped constant
or `never`, the constants take one default type together (2.7): after
`let a = match (k) { 0 => 1, _ => 2.5 };`, `a` is an `f64`.
One that cannot take it, such as `1` beside a `bool` or `1.5` beside an
`i32`, is of another type: `branch-type-mismatch`, at the later of the
constant and the branch or arm that gives the type. An `if` that is the
`else` branch, as in an `else if` chain, is one branch with the type of
its own branches: with `x: i32` and `y`, `z` of type `i64`,
`if (a) x else if (b) y else z` is one `branch-type-mismatch`, at the
second `if`. The `else` branch is required.

Either branch may also be a jump: a `return`, `fail`, `break` or
`continue`, written as in a statement without its `;`. A jump has type
`never`, so the `if` has the type of the other branch, or `never` when
both are jumps. The operand of a `return` or `fail` branch is a whole
expression and extends as far as it can (9.4), up to the `else` in the
first branch:

```c
let k = if (n < -5) 1 else return 0;
let v = if (valid(x)) x * 2 else continue;
```

A jump is allowed only as a whole branch, as it is in the other places
9.4 lists: `if (c) 1 else 2 + return 0` and `f(if (c) 1 else 2, return 0)`
are not programs. Such an `if` may stand wherever an `if` expression may,
and is also the handler of a `catch` (9.4), so a handler chooses between a
replacement value and leaving.

An `if` expression is not a place, also when its branches are: as an
argument, a receiver or an operand, it is evaluated to a temporary (5.1),
and the chosen branch is used by value, copied when its type is copied
implicitly and moved otherwise (7.2). So with `l` and `r` of type `Expr`,
`eval(if (c) l else r)` moves whichever the condition chooses; to pass
one without moving it, write the call in each branch of an `if`
statement.

Like the body of `fn(x) => e`, the `else` branch extends as far to the right as
possible, so an `if` expression combined with other operators is
parenthesized: `(if (a) x else y) + 1`. After the condition, a `{` always
begins the block of an `if` statement (6.3), so an `if` expression's first
branch cannot be a block.

### Match expressions

```c
let label = match (kind) {
    .Dir => "d",
    .File => "-",
    .Link if (broken) => "!",
    .Link => "l",
};
```

A `match` in expression position is written as the `match` statement
is (6.6): each arm is `patterns => body,`, where the body is an
expression, a `return`, `fail`, `break` or `continue` of type `never`, or
a block. A block body runs its statements and has the value and type of
the expression it ends in; its locals are destroyed after that value is
computed (7.8). Its final expression is typed as an expression body in
its place would be: it has the arm's expected type, an untyped constant
there is an untyped constant arm, and a `branch-type-mismatch` of the arm
is reported at it. A block body that ends in no expression has type
`never` when its end is unreachable (6.7), and type `void` otherwise, and
its `branch-type-mismatch` is reported at the block:

```c
let size = match (shape) {
    Circle(c) => c.r * 2.0,
    Rect(r) => {
        let w = r.max.x - r.min.x;
        let h = r.max.y - r.min.y;
        if (w > h) w else h
    },
    Empty => { return 0.0; },
};
```

Patterns, guards, exhaustiveness, what the bindings stand for
([7.4](07-memory.md#74-bindings-of-match-if-let-and-for)) and their
mutability, which only `match (mut e)` gives, are as for the `match`
statement (6.6), and the arms are typed, and used by value, like the
branches of an `if` expression. A statement
that begins with `match` is always a `match` statement, so a `match`
expression that begins an expression statement, such as
`(match (k) { ... }).show();`, or the final expression of a block with a
value, is parenthesized.

## 5.13 Ranges

```c
for (i in (0..n).rev()) { ... }              // n-1, n-2, ..., 0
for (i in (0..=100).step(10)) { ... }        // 0, 10, ..., 100
let digits: Range[u8] = b'0'..=b'9';         // the expected type gives u8
if (digits.contains(ch)) { ... }             // ch: u8
```

A range is a finite sequence of integers. `a..b` is the values from `a` up to
but not including `b`, and `a..=b` also includes `b`; both bounds have the same
integer type `T`. Each bound that is not an integer is `type-mismatch`, at
that bound; two integer bounds of different types are
`operand-type-mismatch`. When one bound is typed, the other, an untyped
constant, takes its type. When both bounds are untyped constants, `T` is
the expected type's, and otherwise `i64`, at once (2.7), whatever the
range is used for later: `for (i in 0..4) { out[i] = 0; }` gives an `i64` `i`
that indexes directly, and `for (i in 0..4 as u32)` a `u32` one. If `b` is less than `a`
(or, for `a..b`, equal to it), the
range is empty. A range has the predeclared plain type `Range[T]`, with
the method `next`: `r.next()` on a mutable range returns its first
value, or `null` when it is empty, and removes that value from it, so a
`var` range, and a range given to a `mut` parameter, advance the range
itself.
A `for` loop never does: it iterates a copy of the range (6.5). A range
also has these methods, the first two those of `Len` and `Contains[T]`
(8.5):

| Method | Result |
|---|---|
| `r.len() i64` | the number of values; traps if it does not fit in `i64` |
| `r.contains(x: T) bool` | whether `x` is one of the values |
| `r.rev() Range[T]` | the same values in the opposite order |
| `r.step(k: i64) Range[T]` | every `k`-th value, starting with the first; traps if `k <= 0`, with panic kind `invalid-argument` |
| `r.start() T`, `r.end() T` | the bounds `a` and `b` the range was written with |
| `r.is_inclusive() bool` | whether it was written `a..=b` |

`start`, `end` and `is_inclusive` describe the range as written: `rev`
and `step` keep them, and `next` does not change them, so they are not
the remaining values, which `len`, `contains` and `next` give.

So `(0..10).step(3).rev()` is 9, 6, 3, 0. Since `..` binds more loosely than
arithmetic and postfix operators, a method call on a range needs parentheses,
and `0..n - 1` is `0..(n - 1)`.

Slicing (5.7) and range patterns (6.6) use the same syntax, but are not range
values: a slice bound may be omitted, as in `a[i..]`, and a slice is always
contiguous. Slicing is syntactic: the `..` or `..=` must appear directly
inside the brackets, and `a[i..=j]` includes element `j`. A `Range[i64]`
value cannot be used as an index.

## 5.14 Move expressions

```c
let b = move a;                  // a's value; a is moved
consume(move xs);                // the same as consume(xs) for an owned xs
_ = move file;                   // destroys file's value here
let s2 = move s;                 // a shared handle handed over: no retain, no release
let n = move count;              // a u32 copied; count cannot be used again
```

`move e` is the value of the place `e`, transferred out of it: it gives
that value and ends `e`. Afterwards `e` is moved, as after any move (7.2):
using it before it is assigned again is `use-after-move`. `move e` is the
only move that is written; every other move in the language is implicit,
made by using an owned value where a value is needed (7.2).

What `e` leaves behind is the same for every type, and what the value
costs depends on its kind (3.1):

- A value of an owned type, or another type that is moved by assignment,
  is moved, as using it by value would move it. So `f(move xs)` is `f(xs)`,
  and `let b = move a;` is `let b = a;`. The `move` is redundant there, and
  allowed without a warning: it says at the use that the value ends.
- A value of a counted type (`str`, `shared T` and the other types of
  [3.5](03-types.md#35-counted-types), or a type holding them and nothing
  owned) hands its handles over without a retain and a later release, as a
  copy at a last use does ([7.2](07-memory.md#last-use-moves)):
  `let b = move s;` leaves the count of `s`'s object unchanged, and `s`
  ends there, also where it is not the last use.
- A plain value is copied, and `e` cannot be used again. Ending a plain
  value is allowed, so that `move` works for every type argument in a
  generic body (8.4) and can mark a value that must not be read again.

The operand must be a place that can be moved from (7.2), whatever its
type:

- a local binding, a `move` parameter or a `move self` receiver;
- a part of an owned local that 7.2 lets be moved out: a field or tuple
  element, at any depth, with no `drop` method on the way. `move a.b.c`
  moves the field `c` of the field `b` of `a`, which is then partially
  moved (7.2);
- a pattern binding of a `match` or `if let` that owns its part of the
  operand, because the operand is `move e` or a value that is not a place
  (6.6), or a part of one;
- a loop variable that owns its value, or a part of one: the variable of
  a loop over a range, or of a consuming loop over a built-in sequence
  (6.5), which is moved like a local;
- a parameter of a block that its block type declares `move` (5.15), the
  variable of `for (x in move c)` over a declared type included.

Anything else is `move-out-of-place`, as an implicit move of the same
place is, and also for a plain type: an element, as in `move xs[i]`; a
read or `mut` parameter, `self` or `mut self`; a binding of a `match`,
`if let` or `for` over a place, which stands for its part of that place
(7.4); a block parameter not declared `move`; a field or element reached
through one of them, or through `*b` of a box or `*s` of a `shared T`
(`move (*s).items`); a part of a value whose type has a `drop` method; and a
variable of the enclosing function used in a function literal or a block
(below). `move o!` moves `o` as a whole, as `o!` used by
value does (5.5). An expression that is not a place, such as a call, a
literal, an operation or an optional chain, already gives a value that
nothing else holds, so `move f()` and `move a?.b` are errors
(`move-not-a-place`). Parentheses around the place change nothing.

`move` is a prefix operator at level 2 of 5.2, so its operand is a postfix
expression with its own prefixes: `move a.b.c` is `move (a.b.c)`,
`move xs[i]` is `move (xs[i])`, `move a + b` is `(move a) + b`, and
`move x as T` is `(move x) as T`.

**Ending a value early.** `_ = move x;` moves `x`'s value into a temporary
that the discard destroys at the end of the statement (5.1), so the value
is destroyed there, its `drop` included, rather than at the end of `x`'s
scope ([7.8](07-memory.md#78-destruction)). For a counted value, the
handle is released there, which destroys the object if it was the last
one.

**Operands of `match`, `if let` and `for`.** A `match`, an `if let` or a
`for` loop whose operand is a value that is not a place owns that value:
a `match` or `if let` over one may move its bindings out (6.6), and a loop
over a built-in sequence that is not a place consumes it (6.5). `move e`
gives such a value, so `match (move e)` is a moving `match`,
`if let (p = move e)` a moving `if let`, and `for (x in move xs)` a
consuming loop, with no syntax of their own. Over a declared type,
`for (x in move c)` calls `c.each_move()` (6.5).

**Where `move` may appear.**

- In a function literal, `move` of a variable of the enclosing function
  is `move-out-of-place`: a `fn` literal uses it in place and a
  `shared fn` literal holds a read-only copy, and either may be called
  again (5.11). In a block, it is the same error, since a block may run
  more than once (5.15). The literal's or block's own parameters and
  locals are moved like any others.
- In kernel code (12.2), `move` is allowed, of the kernel's own locals and
  parameters as anywhere. A kernel callback still cannot move out captured
  variables, as for other borrowing literals.
- A deferred statement (6.8) may move a local declared before its
  `defer`, explicitly or not: the move happens at each exit at which the
  statement runs, and the local is then not destroyed there.

## 5.15 Block arguments

```c
struct Bag { items: List[i64]; }

fn Bag.each(self, body: do(i64)) {
    for (x in self.items) {
        if (!body(x)) { return; }          // the block stopped: return now
    }
}

fn Bag.each_mut(mut self, body: do(mut i64)) {
    for (i in 0..self.items.len()) {
        if (!body(mut self.items[i])) { return; }
    }
}

fn first_big(b: Bag, limit: i64) ?i64 {
    var seen: u32 = 0;
    b.each() do (x) {
        seen += 1;                         // a variable of first_big, changed in place
        if (x < 0) { continue; }           // ends this run of the block
        if (x > limit) { return x; }       // stops each, then leaves first_big
    };
    io.print("{} seen\n", seen);
    return null;
}

fn clamp(b: mut Bag, hi: i64) {
    b.each_mut() do (mut x) { if (x > hi) { x = hi; } };
}
```

A call may be followed by a *block argument*: the keyword `do`, the
block's parameters in parentheses, and a block, as in
`f(a) do (x, y) { ... }`. The call's own arguments are always written in
parentheses, `()` when there are none, and so are the block's parameters:
`retry(3) do () { ... }` (A.8, rule 15). A block parameter is a name
with the mode that the block type gives the parameter in its position:
`do (x)` for a read parameter, `do (mut x)` for a `mut` one and
`do (move x)` for a `move` one, so `b.each_mut() do (mut x) { ... }` for
`each_mut(mut self, body: do(mut i64))`. The mode is required, so that a
change through a block parameter shows `mut` where it is made, as a `mut`
argument, a `mut self` receiver and `for (mut x in e)` do. A written mode
that differs from the block type's, in either direction (`do (x)` for a
`do(mut i64)`, `do (mut x)` for a `do(i64)`, `do (x)` or `do (mut x)` for
a `do(move i64)`), is `block-parameter-mode`, reported at that parameter.
As for an argument (4.2), a read parameter whose type grants mutable
access, such as `[]mut T`, `[rank 2]mut T` or `mut dyn I`, is written `mut`:
`do (mut room, mut n)` for a `do([]mut u8, mut i64)`, and `do (room, mut n)`
there is `block-parameter-mode`.
The type is taken from the block type and is never written: a block
parameter written with a type, as in `do (x: i64)` or `do (v: mut u64)`,
is `invalid-function-literal-parameter`. A
call with a block argument is an expression like any call; as a
statement, it ends with `;`.

### Block parameters

A function receives a block in a parameter of a block type `do(A, B)`
([3.7](03-types.md#37-function-types)), whose parameter types take `mut`
or `move` as a function's parameters do. A function has at most one block
parameter, and it is its last parameter; a parameter of a block type in
any other position is `block-parameter-not-last` (4.2). A call passes a block to that
parameter, either as a block argument or, inside a function that has a
block parameter itself, by naming that parameter as its last argument:
`walk(t.left, body)` passes `body` on. A call to a function with a block
parameter that passes no block is `type-mismatch`. A block argument given
to a call whose callee has no block parameter is `type-mismatch`, reported
at `do`, and nothing else about the block's parameters is reported, such
as `cannot-infer-type` or `block-parameter-mode`. The block argument's parameters are as many as the block
type's (`type-mismatch`, at `do`); when they are not, the modes of the
parameters that both have, paired by position from the first, are still
checked (`block-parameter-mode`).

The callee runs the block by calling its parameter: `body(x)`. Each
argument is given as to a parameter of that mode (4.2): `mut` is written
at the call for a `mut` parameter, `body(mut self.items[i])`, and a `move`
parameter takes the value. The call gives a `bool`: `true` when the block
asks to go on, `false` when it asks to stop. The result must be used, as
any result must (`unused-result`, 6.9), and a callee that receives
`false` puts its own state right and returns. Nothing runs in the callee
that is not written there: there is no unwinding. Calling a block again
after it gave `false` panics (`block-stopped`), reported at that call.

A block parameter is called, or passed on as the block of another call,
and nothing else. It is not bound, stored, returned, converted to a `fn`
or `shared fn`, given to a `spawn` (11.2), or used in a
function literal: each is
`parameter-only-type`, at the use. It may be called inside a block
argument of the same function, as in a callee that walks a tree with the
help of another callee:

```c
fn Tree.each(self, body: do(i64)) {
    self.leaves.each() do (x) {
        if (!body(x)) { break; }           // stops the inner call
    };
}
```

### Running a block

Each call of the block parameter runs the block once, with its parameters
bound to the arguments. The parameters are passed down under the rules of
[7.3](07-memory.md#73-parameters-and-arguments), without a copy: a `mut`
parameter is a mutable place, as a `mut` parameter of a function is (6.2),
a read parameter is read-only, and a `move` parameter is owned by the run,
which destroys what it does not move out. The block has no value. The
places of the enclosing function that the block names, each a variable or
a part of one with its path (7.3), count as arguments of the call it is
given to, written when the block writes them and read otherwise
([7.5](07-memory.md#75-blocks-and-function-literals)). A conflict between
one of them and another operand of the call is reported at the later of
the two, which for a use in the block is that use in its body.

A block is part of the function it is written in, not a function of its
own, so the jumps in it act as they would in the body of a loop:

- `continue` without a label ends this run of the block, and the callee's
  call of the block gives `true`. Reaching the end of the block is the
  same.
- `break` without a label stops the call the block was given to: the
  callee's call of the block gives `false`, and when the callee returns,
  execution goes on after the call with the block, whose value is the
  callee's result.
- `return`, `fail`, a `try` that fails, and a `break` or `continue` with
  the label of a loop around the call (labels reach across blocks, so
  `break outer` names a loop of the enclosing function) also stop the
  call: the callee's call of the block gives `false`, and when the callee
  returns, its result is destroyed and the jump is made, from the call
  with the block, as if it were written there. When the jump leaves the
  enclosing function, the callee's result is destroyed before the
  enclosing function's deferred statements run.

A `break` or `continue` inside a loop of the block, without a label,
applies to that loop, as anywhere. A `break` or `continue` without a label
in a block applies to the block even when the call is inside a loop:
`while (c) { xs.each() do (x) { break; }; }` stops `each`, not the
`while`. The operand of a `return` is checked against the result type of
the enclosing function, and a `fail` against its error type.

`defer` in a block runs when that run of the block ends, by any of these
exits (6.8), and `errdefer` when it ends by an error leaving the function
(9.6). The callee's own `defer` statements run when it returns, before the
jump that the block asked for is made.

A `for` over a value of a declared type is written as a loop but is a call
with a block argument: `for (x in c) { ... }` is `c.each() do (x) { ... }`
(6.5). Its names are checked against the block type as 6.5 says, not by
`block-parameter-mode`: `for (x in move c)` writes no `move` on `x`.
