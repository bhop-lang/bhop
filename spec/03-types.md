# 3. Types

## 3.1 Type kinds

Every type has exactly one *kind*, determined structurally by the compiler. No
annotation is ever needed.

| Kind | Definition | Copy semantics |
|---|---|---|
| **Parameter-only** | A slice (`[]T`, `[]mut T`), an N-dimensional view, `dyn I`, a `fn` type, a block type `do(...)` or `Scope` (see 3.6) | None: a value of such a type exists only as a parameter, and is never assigned, stored or returned. |
| **Scoped** | A lexical reference (`&T`, `&mut T`), a `scoped` type parameter (8.2), or any type that contains a scoped type (see [7.10](07-memory.md#710-scoped-references-and-reference-bearing-structs)) | None: initialized at declaration, never reassigned (`=`, `swap`, `replace`, `take`), never implicitly copied, and never stored in heap, global, closure or task storage. |
| **Plain** | Not parameter-only or scoped; contains no owned type and no counted type, and has no `drop` method | Assignment copies bits. Both copies remain usable. |
| **Owned** | Not parameter-only or scoped; has a `drop` method, or contains an owned type | Assignment moves. The source becomes unusable (see [7.2](07-memory.md#72-moves)). |
| **Counted** | Not parameter-only, scoped or owned; contains a counted handle: `str`, `shared T`, `shared dyn I` or `shared fn` | Assignment copies the handles, retaining them (see [7.1](07-memory.md#71-copies)). |

"Contains" and "component" are transitive through fields, array and tuple
elements, enum payloads, optional types, both sides of an error union and
the underlying type of a distinct type. An instance of a generic type has
the components of its declaration with the type arguments put in for the
parameters, so its kind follows from its fields: with
`struct Wrap[T] { v: T; }`, `Wrap[i32]` is plain and `Wrap[str]` counted.
"Contains" does not pass through a handle: the target of `shared T`, and the
interface or function type of `shared dyn I` or `shared fn`, is not a
component. A handle is copied by retaining whatever its target holds, so
`shared List[i32]` is counted, while a struct with a `List[str]` field is
owned.

A type that is neither parameter-only nor scoped is *storable*. A storable type may be the
type of a local, a field, an element, a result, a type argument and a
module-level binding (4.6), and its values may be moved or copied to another
task ([chapter 11](11-concurrency.md)): no value refers into another value
or into a task (7.3). A scoped type may appear as a local binding, a field of
another scoped struct, a parameter, a return type, or an argument to a
`scoped` type parameter, subject to the rules of
[7.10](07-memory.md#710-scoped-references-and-reference-bearing-structs).

The kind of a type parameter is not known in the generic body: its values
are moved unless it is constrained by `Plain`
([8.4](08-generics.md#84-checking-generic-code)). A type argument is always
storable (8.2).

A type may contain itself through a collection or through an indirect field
of an enum (4.4), as `struct Tree[T] { v: T; kids: List[Tree[T]]; }` does.
Its kind is then decided by the other types it contains: meeting the type
itself again inside never decides it. So `Tree[T]` is owned, since `List` is.
A recursive generic type whose declaration names itself with a larger
argument has instances without end, so each use of it is an error (see
[8.4](08-generics.md#finite-instantiation)).

A further structural property is derived from the kind:

- **Kernel-compatible:** the type is plain, or a slice or N-dimensional view of a
  kernel-compatible type, or a `fn` type whose parameter and result types
  are kernel-compatible. Only kernel-compatible types may appear in a
  `kernel fn` signature (see [12.2](12-kernels.md#122-the-kernel-subset)).

The plain kind is available in generic code as the predeclared constraint
`Plain` (see [8.5](08-generics.md#85-predeclared-interfaces)).
### Kinds across modules

A type's kind depends on its private fields, which a library may change
without changing its public API. So that such a change cannot break
importers, outside its own module a `pub` type with private fields is plain
only if its declaration lists `Plain`, whatever its fields:

```c
pub struct Instant: Plain, Ord { ns: i64; }          // copied by importers
```

The compiler checks a listed kind at the declaration. Without the listing,
importers treat the type as owned, so it is moved rather than copied. A type
whose fields are all `pub` needs no listing, since its kind follows from what
importers can already see.

## 3.2 Primitive types

<!-- matrix:primitives -->
| Family | Types | Description |
|---|---|---|
| bool | `bool` | `true` or `false`, one byte |
| signed | `i8 i16 i32 i64 i128 isize` | signed two's-complement integers; `isize` is pointer-sized |
| unsigned | `u8 u16 u32 u64 u128 usize` | unsigned integers; `usize` is pointer-sized |
| float | `f16 bf16 f32 f64` | IEEE 754 binary16, bfloat16, binary32, binary64 |
| char | `char` | a Unicode scalar value, 4 bytes |
| void | `void` | the type with one value; the return type of functions that return nothing |
| never | `never` | the type with no values; the result type of `panic`, `return`, `break` |
<!-- /matrix -->

Two further built-in names denote strings, not primitive types:

<!-- matrix:strings -->
| Family | Types | Description |
|---|---|---|
| str | `str` | counted UTF-8 string (3.5) |
| cstr | `cstr` | C string (13.1) |
<!-- /matrix -->

`void` is a type like the others, and its one value can be used as any
plain value can. A call of a function that returns nothing has that
value: it may be bound (`let r = f();` for `fn f()`) and discarded
(`_ = f();`). A function declared without a result type, or with `void`,
still returns with `return;` (6.7). A generic function instantiated with
`void` for a type parameter is valid wherever its body is valid for any
plain type, so a decorator
`fn logged[R](body: fn() R) R { let r = body(); log(); return r; }` wraps
a function that returns nothing as it wraps any other.

An expression of type `never` does not complete. It may still be bound:
`let x = panic("no");` declares a local `x` of type `never`, and the rest
of the block is unreachable, as after a call of `panic` (6.7), so `x` is
never read. Since it has no value, it is also valid wherever a value of
any type is expected, with no conversion: `let n: i32 = panic("no");`,
`return panic("no");` in a function returning `i32`, and an argument
`fail_now()` for a `str` parameter, with `fn fail_now() never`. An operand
of an operator, a bound of a range included, is not such a place:
`x + fail_now()`, `x += fail_now()` and `0..fail_now()` are
`invalid-operand-type`.

Each integer type `T` has two constants, `T.MIN` and `T.MAX`, the least and
the greatest value of `T`, of type `T`: `i8.MIN` is `-128`, `u8.MIN` is `0`
and `i64.MAX` is `9223372036854775807`. They are constants, like a typed
`const` (4.4), so they may appear in constant expressions such as a `const`
initializer or an array length, and they are reached through the type's
name, also through an alias, or, in generic code, through a type parameter
`T: Integer`, where they are the limits of the instantiated type. Other
primitive types have no such constants (`unknown-member`), and a value
does not reach them: `x.MAX` is `unknown-member`.

```c
const LIMIT: i64 = i64.MAX / 2;

fn saturated[T: Integer](x: T) bool {
    return x == T.MIN || x == T.MAX;
}
```

Each integer and float type `T` converts to and from its bytes in memory.
For a `T` of `N` bytes (`N` is 4 for `u32` and `f32`, 2 for `f16` and
`bf16`, and the target's pointer size for `isize` and `usize`), the
methods `x.to_le_bytes()`, `x.to_be_bytes()` and `x.to_ne_bytes()` give a
`[N]u8` in little-endian, big-endian and the target's native byte order,
and the associated functions `T.from_le_bytes(b: [N]u8) T`,
`T.from_be_bytes(b: [N]u8) T` and `T.from_ne_bytes(b: [N]u8) T` do the
reverse. They never trap: every byte array is the bytes of some value, and
a float keeps its exact bits, a NaN's payload included, in both
directions. The associated functions are reached through the type's name
or an alias, as `T.MAX` is, but not through a type parameter
(`unknown-member`). `bool`, `char` and other types have none of them
(`unknown-member`), nor does a distinct type, whose value converts to its
underlying type first (`(d as u32).to_le_bytes()`). They are not constant
expressions.

```c
let n = u32.from_le_bytes([4]u8{ 0x78, 0x56, 0x34, 0x12 });   // 0x12345678
let b = n.to_be_bytes();                                       // 12 34 56 78
let h = u64.from_le_bytes(data[i..i + 8].to_array[8]()!);      // see 5.7
```

Each integer type `T` of `B` bits has these methods, which work on the
bits of a value's two's complement form. None traps, and none is a
constant expression.

<!-- matrix:integer-methods -->
| Method | Result |
|---|---|
| `x.count_ones() u32` | the number of 1 bits |
| `x.leading_zeros() u32` | the number of 0 bits above the most significant 1 bit; `B` for 0 |
| `x.trailing_zeros() u32` | the number of 0 bits below the least significant 1 bit; `B` for 0 |
| `x.rotate_left(n: u32) T` | the bits rotated toward the most significant end by `n % B` places |
| `x.rotate_right(n: u32) T` | the bits rotated toward the least significant end by `n % B` places |
| `x.swap_bytes() T` | the bytes in reverse order; `x` itself for a one-byte `T` |
<!-- /matrix -->

A distinct type has none of them, since it has only the methods declared
for it (3.3): its value converts to its underlying type first,
`(d as u32).count_ones()`. Under `T: Integer` they are called on a value
of `T` (8.5).

```c
let w: u32 = 0x12345678;
let s = w.swap_bytes();                  // 0x78563412
let r = w.rotate_left(8);                // 0x34567812
let n = (0xf0 as u8).count_ones();       // 4
let z = (1 as u64).leading_zeros();      // 63
let t = (0 as i16).trailing_zeros();     // 16
```

All primitive types are plain. `i128` and `u128` are available in kernels only
on targets with the `int128` capability (see
[12.3](12-kernels.md#123-target-capabilities)).

## 3.3 Composite plain types

### Fixed arrays: `[N]T`

`N` is a constant expression of type `i64` (non-negative); only an array literal may
write it `_`, to take the number of its elements (see
[5.8](05-expressions.md#58-literals-of-composite-types)). An array is a value. It is copied
or moved as a whole and never decays to a pointer. Its kind is the kind of `T`.
`a.len()` is its length `N`, as an `i64` (see
[5.7](05-expressions.md#57-indexing-and-slicing)).

Like a tuple, an array has no operators and gets no method through its
elements (8.5); its elements are compared or printed one by one, or through
a `[]T` parameter of a library function. Its only methods are the built-in
`len` and `contains` (5.7), through which it conforms to `Len` and
`Contains[T]`, and, when it is copied implicitly (plain or counted, 3.1),
the built-in `clone`, through which it conforms to `Clone`. A tuple that is
copied implicitly has the built-in `clone` too; `clone` is built in for
every plain and counted type.

```c
var grid: [4][4]f32;           // 4 arrays of 4 f32
let primes = [5]i32{ 2, 3, 5, 7, 11 };
```

### Built-in numeric types

User-defined types cannot overload operators. Instead, the numeric types that
numeric and GPU code needs are part of the language, with operators defined
here. All of them are plain.

The arguments of `vec`, `mat` and `complex` are checked against the ranges
below: `T` must be of the kind each section names, which a distinct type
(4.4) of such a type is not, and `N`, `R` and `C` are
constant expressions of type `i64`, like an array length. An argument
outside its range, such as `vec[f32, 1]`, `vec[str, 4]`, `mat[i32, 2, 2]` or
`complex[i64]`, is an error (`invalid-builtin-type-argument`).

These are the built-in numeric constructors. The element families are those
of 3.2. Each dimension independently takes any integer in the inclusive
range shown. For `vec`, the `TxN` aliases use only signed, unsigned and
float elements at the listed sizes. For `mat`, `TxRxC` covers every shape.

<!-- matrix:constructors -->
| Constructor | Elements | Dimensions | Alias sizes or names |
|---|---|---|---|
| `vec` | signed unsigned float bool | `N=2..64` | `2 3 4 8 16 32 64` |
| `mat` | float | `R=2..4 C=2..4` | all |
| `complex` | float | none | `f32=c32 f64=c64` |
<!-- /matrix -->

#### Vectors: `vec[T, N]`

In generic code, a type parameter as `T` must be constrained by `Integer` or
`Float`, and a constant parameter as `N` is checked when the generic is
instantiated (see [8.4](08-generics.md#84-checking-generic-code)).

- Arithmetic, bitwise and unary operators apply lane-wise, with the same
  overflow rules as scalars (see [5.3](05-expressions.md#53-arithmetic)). A
  scalar operand of the lane type is broadcast to every lane, for every
  lane-wise binary operator, lane-wise comparisons included: `v * 2.0`,
  `v .< 0.0`.
- `a == b` and `a != b` take two vectors of one type and give a `bool`:
  whether every lane is equal (IEEE comparison per lane, as for matrices).
  Vectors, masks included, conform to `Eq` and `Format`, but are not ordered
  and do not conform to `Hash`: `<`, `<=`, `>` and `>=` are not defined on
  them (`invalid-operand-type`).
- The lane-wise comparisons `.==`, `.!=`, `.<`, `.<=`, `.>` and `.>=` compare
  each lane and give a *mask* `vec[bool, N]`. Each is defined when the
  comparison without the dot is defined for the lane type, so `.<` needs
  integer or float lanes, and `.==` also compares masks. They are defined
  only on vectors. When neither operand is a vector, as for two scalars,
  matrices or complex numbers, they are an error (`invalid-operand-type`);
  a vector compared with an operand that is neither of its type nor of its
  lane type is `operand-type-mismatch`. Like the other comparisons, they do
  not chain.
- Masks take the lane-wise `!`, `&&` and `||`, which evaluate both operands
  (there is no short circuit). Like `bool`, they do not
  take `&`, `|` or `^`. The predeclared functions `all(m) bool` and
  `any(m) bool` test whether every lane, or some lane, is true,
  `bitmask(m) u64` packs lane `i` into bit `i` of a `u64` (with higher bits
  zero), and `blend(m, a, b)` takes each lane from `a` where `m` is true and
  from `b` where it is false; `a` and `b` have one vector type with as many
  lanes as `m` (`operand-type-mismatch` otherwise).
- `v[i]` is lane `i`, for any `N`. `i` must be `i64`, an index outside
  `0..N` traps (`index-out-of-bounds`), and `v[i]` is a mutable place when
  `v` is.
- `vec[T, N].from_array(a: [N]T) vec[T, N]` constructs a vector from an array
  of its lanes, `vec[T, N].load(s: []T, at: i64) vec[T, N]` loads `N`
  consecutive lanes starting at `at`, and
  `vec[T, N].store(mut s: []mut T, at: i64, v: vec[T, N])` stores `v`'s `N`
  lanes into `s` starting at `at`, trapping (`index-out-of-bounds`) unless
  `0 <= at` and `at + N <= s.len()`. `vec[T, N].zip_lo(a: vec[T, N], b: vec[T, N]) vec[T, N]`
  and `vec[T, N].zip_hi(a: vec[T, N], b: vec[T, N]) vec[T, N]` interleave the
  lower and upper halves of `a` and `b` lane-by-lane (`[a[0], b[0], a[1], b[1], ...]`
  and `[a[N/2], b[N/2], ...]`). For floating-point vectors, `vec[T, N].sqrt(a)`,
  `vec[T, N].abs(a)`, `vec[T, N].floor(a)`, `vec[T, N].min(a, b)`, and
  `vec[T, N].max(a, b)` apply the corresponding IEEE 754 operation lane-by-lane.
  All are `pure` and require no `unsafe`.
- For `N <= 4`, lanes can also be accessed and rearranged with *swizzles* of
  one to four letters from `x`, `y`, `z` and `w`, which name lanes 0 to 3:
  `v.x`, `v.xy`, `v.zyx`, `v.xxxx`. A swizzle of one letter is a scalar, and
  one of `k` letters a `vec[T, k]`. Any other letter, a lane the vector does
  not have, more than four letters, or a vector of more than four lanes is an
  error (`invalid-swizzle`). On a mutable place, a swizzle whose letters are
  all different is a mutable place; one that repeats a lane, such as `v.xx`,
  is not.
- A literal lists exactly `N` lanes, or none, which makes every lane zero;
  any other number is an error (`array-literal-length`). `T(s)`, for any
  spelling of a vector type `T` and exactly one scalar `s` of its lane type,
  fills every lane with `s`. Like a call, `T(...)` with another number of
  arguments is an error (`type-mismatch`), and its argument is a read
  one, so `T(mut s)` is `unexpected-mut-marker`; like a call's argument
  (4.2), it is still checked against the lane type.

```c
var v = vec[f32, 3]{ 1, 2, 3 };
let ones = f32x3(1);                 // same as vec[f32, 3](1)
v.xy = v.yx;                         // v is (2, 1, 3)
v[2] = 0.5;
let neg = v .< 0.0;                  // vec[bool, 3]
let clamped = blend(neg, f32x3(0), v);
let any_neg = any(neg);
let unchanged = clamped == v;        // bool: every lane equal
```

Examples of the vector aliases: `f32x3`, `f32x8`, `i32x4`, `u8x16`, `f16x8`.

The size of `vec[T, N]` is `N` rounded up to a power of two, times the size of
`T`, and its alignment equals its size (up to a target maximum). So `f32x3` is
16 bytes, as in Metal and in CPU vector registers. A packed three-element value
is written `[3]f32`.

Vectors map directly to CPU vector registers and to GPU vector types. Wide
vectors (larger than the target's registers) are split by the compiler.

Integer vector arithmetic traps on overflow, like scalar arithmetic. Detecting
overflow costs a few instructions per operation in SIMD code; hot loops can use
the wrapping operators `+% -% *%`.

#### Matrices: `mat[T, R, C]`

`R` and `C` count rows and columns. Matrices are stored in column-major
order, as columns of type `vec[T, R]`, matching Metal and common GPU conventions. A matrix has the
alignment of its column type. Aliases: `f32x4x4`, `f32x3x3`, `f16x4x4`, and
so on (`TxRxC`).

| Expression | Meaning |
|---|---|
| `a + b`, `a - b`, `-a` | element-wise |
| `a * s`, `s * a` (scalar `s`) | scale every element |
| `a * b` (`mat[T,R,K] * mat[T,K,C]`) | matrix product, giving `mat[T,R,C]` |
| `m * v` (`mat[T,R,C] * vec[T,C]`) | matrix-vector product, giving `vec[T,R]` |
| `a == b`, `a != b` | whether every element is equal, as a `bool` (IEEE comparison per element) |
| `m[c]` | column `c`, as `vec[T, R]` |
| `m[c][r]` | the element in row `r` of column `c` |

`m[c]` and `m[c][r]` are mutable places when `m` is. `c` must be `i64`,
and a column past the last traps (`index-out-of-bounds`), even when `c` is a
constant, as for arrays (5.7).

The operands of a product must have the same element type
(`operand-type-mismatch` otherwise), and matching dimensions
(`matrix-dimension-mismatch`). A vector times a matrix, `v * m`, is not
defined. Matrices conform to `Eq` and `Format`, but are not ordered and do
not conform to `Hash`.

A matrix literal lists its `C` columns, or none, which makes every element
zero; any other number is an error (`array-literal-length`). `T(s)`, for a
matrix type `T` and one scalar `s` of its element type, fills every element
with `s`; `T(...)` with another number of arguments is an error
(`type-mismatch`).

```c
let m = mat[f32, 2, 2]{ f32x2{ 1, 2 }, f32x2{ 3, 4 } };   // columns (1, 2) and (3, 4)
let e = m[1][0];                     // 3.0: row 0 of column 1
let p = m * f32x2{ 1, 1 };           // (4, 6)
let z = f32x2x2(0);
```

The standard library provides `transpose`, `inverse`, `determinant`, and
element-wise multiplication (`hadamard`).

#### Complex numbers: `complex[T]`

`complex[T]` has the layout and alignment of
C99 `_Complex T`: the real part, then the imaginary part, aligned as `T`.
Aliases: `c32` (`complex[f32]`) and `c64` (`complex[f64]`).

A literal names the parts as fields, `c64{ re = 1, im = 2 }`; a part left
out is 0. The fields `re` and `im` read the parts, and are mutable places
when the value is. They are checked as the fields of a struct are: another
name is `unknown-member`, after `.` or in a literal, a part named twice is
`duplicate-field`, and a positional initializer (`c64{ 1, 2 }`) is
`type-mismatch`. Complex numbers conform to `Eq` and `Format`, but are not
ordered and do not conform to `Hash`.

- `==` and `!=` compare both parts, as floats.
- Unary `-` negates both parts, keeping IEEE 754 signs of zero.
- `+` and `-` work on each part.
- `(a + bi) * (c + di)` is `(ac - bd) + (ad + bc)i`, each operation rounded
  in `T`, without contraction (5.3).
- `(a + bi) / (c + di)` uses Smith's algorithm, each operation rounded in
  `T`. If `|c| >= |d|`, then with `r = d / c` and `t = c + d * r`, the result
  is `(a + b * r) / t + ((b - a * r) / t)i`. Otherwise, with `r = c / d` and
  `t = c * r + d`, it is `(a * r + b) / t + ((b * r - a) / t)i`. Infinities
  and NaNs follow from these formulas.

```c
var z = c64{ re = 1, im = 2 };
z.im = -0.5;
let w = z * c64{ im = 1 };           // multiplied by i: 0.5+1.0i
```

Quaternions, matrices larger than 4×4, and tensors are library types operated
on with functions, not operators.

### Structs

```c
struct Vec2 { x: f32; y: f32; }
struct Particle { pos: Vec2; vel: Vec2; mass: f32; }
```

Fields are laid out in declaration order with C alignment rules. The compiler
never reorders fields. A struct may list interfaces it conforms to; see
[8.3](08-generics.md#83-conformance).

A struct's kind follows from its fields (3.1): plain if all are plain,
owned if one is owned, counted otherwise. A struct that declares a `drop`
method is owned.

### Tuples

```c
fn div_rem(a: u32, b: u32) (u32, u32) { return (a / b, a % b); }

let (q, r) = div_rem(17, 5);
let pair: (str, i32) = ("x", 1);
let n = pair.1;
```

A tuple type `(A, B, ...)` has two or more elements and is laid out like a
struct with those fields in order. Tuple types are structural: `(i32, str)` is
the same type wherever it is written. There is no tuple of one element or of
none: `(x)` is a parenthesized expression, and a function with no result
returns `void`.

`t.0`, `t.1`, ... name the elements. After `.`, digits always form an integer
token, so `t.0.1` is element 1 of element 0. Methods cannot be declared for
tuple types, and a tuple has none but the built-in `clone` of a plain or
counted tuple (above).

A tuple's kind follows from its elements, as a struct's does from its
fields. A tuple conforms to no interface other than `Clone`, as above, and
has no operators: compare or print its elements.

`let (a, b) = e;` binds each element of a tuple to its own name, and `var`
does the same with mutable bindings; parentheses nest: `let (k, (x, _)) = e;`.
The whole tuple is consumed: each element is moved or copied into its
name, and an element bound to `_` is destroyed at the end of the statement. Tuple patterns in `match` and `if let`, and
tuple bindings in `for`, are described in [chapter 6](06-statements.md).

Tuples are for results and pairs that do not deserve a name. A tuple that is
passed around widely, or whose elements are hard to tell apart, should be a
struct.

### Enums (tagged unions)

```c
enum Shape {
    Circle { center: Vec2; r: f32; }
    Rect   { min: Vec2; max: Vec2; }
    Empty;
}

enum Value { Int(i64); Bool(bool); Unit; }

enum Color: u8 { Red = 1; Green; Blue; }    // C-style: all unit variants
```

A variant is a *unit* variant (`Empty;`), carries a struct payload
(`Circle { ... }`), or is a *value* variant that holds one value of the
type in its parentheses (`Int(i64);`).
An enum whose variants are all unit variants may specify an integer underlying
type and explicit values; such an enum is *C-style*, has exactly the layout of
that integer, and is C ABI compatible. A variant without `= value` has the
previous variant's value plus one, and the first defaults to 0, so `Green` is
2 above. A value that does not fit the underlying type is a compile-time
error (`constant-does-not-fit`), reported at the value, or at the variant
when its value is implicit (`B` in `enum P: u8 { A = 255; B; }`). A value on
a variant of an enum without an integer underlying type is `type-mismatch`. An enum that declares no underlying type is not C-style, even if all
its variants are unit variants: it has no `as` conversion and no defined
layout.

The layout of an enum with payloads is a tag followed by a C union of the
payloads, in which an indirect field (4.4) is a pointer. The tag is the smallest of `u8`, `u16`, `u32` that can hold the
variant count.

An enum value can be inspected only through `match` or `if let` (see
[chapter 6](06-statements.md)). Reading a payload as the wrong variant is not
expressible in safe code.

In type position, `E.Variant` names the payload struct of a payload variant:
a struct with the fields the variant declares. It is the type of the binding
in the pattern `Variant(name)` (6.6), so a payload can be passed to a
function:

```c
fn draw_circle(c: Shape.Circle) { fill_disc(c.center, c.r); }

fn draw(s: Shape) {
    match (s) {
        Circle(c) => draw_circle(c),
        Rect(r) => fill_rect(r.min, r.max),
        Empty => {},
    }
}
```

A unit variant has no payload type, and `E.Variant` for one is not a type.
A value variant's payload is its value, of the type the variant names:
`Value.Int` is not a type, and the binding of the pattern `Int(n)` is an
`i64`. A value variant is built with `E.Variant(v)`, or `.Variant(v)`
where `E` is expected (5.8): `let x = Value.Int(5);`.
In an expression, the literal `E.Variant{ ... }` is a value of the enum `E`
(5.8), and a value of the payload type only where that type is expected,
or an optional or error union of it, looking through both layers of
`?T ! E` as the forms with `.` of 5.8 do:
`let q: Expr.Pair = Expr.Pair{ a = 1, b = 2 };`. So `var s =
Shape.Circle{ ... };` is a `Shape`, and can later be assigned a `Rect`.

A payload converts back to its enum wherever the enum is expected (3.10
rule 9): the value of type `E.Variant` becomes the value of `E` of that
variant with that payload, so a pass over a tree can return a node it
does not change:

```c
fn clamp(e: move Expr) Expr {
    match (move e) {                              // owns e, so arms may move parts out (6.6)
        Num(n) => return if (n.v < 0) Expr.Num{ v = 0 } else n,   // n converts to Expr
        Call(c) => return c,                      // moves c
    }
}
```

### Optional types: `?T`

`?T` is either a value of `T` or `null`. Safe code has no unguarded nulls:
non-optional references and handles cannot be `null`, and a `?T` cannot be used
as a `T` without unwrapping it. For `shared T`, `shared dyn I`,
`shared fn`, `Box`, raw pointer, `cstr` and `extern fn` types, `null` is
represented as the zero address and `?T` has the same size as `T`. Otherwise
`?T` is laid out as a `bool` followed by `T`.

An optional conforms to no interface and has no methods, except the
built-in `clone` and `Clone` when it is copied implicitly (8.5). `o == null` and
`o != null` test any optional; other uses go through `if let`, `??` and the
other forms of 5.5.

### Distinct types

```c
type Meters = distinct f64;
type UserId = distinct u64;
```

A distinct type has the representation of its underlying type but is a
different type. Converting between them requires `as`, except that an
untyped constant may take a distinct type directly (see
[2.7](02-lexical.md#untyped-constants)): `let m: Meters = 1.5;`.

A distinct type is opaque. It has the methods declared for it and no
others, and it conforms to the interfaces whose methods it declares (8.3).
Its underlying type's fields, elements, variants, methods, indexing,
slicing and iteration are reached by converting with `as`: for
`type Tag = distinct Point;`, `t.x` is `unknown-member` and is written
`(t as Point).x`. The one thing it keeps is the operators of 5.3 and 5.4
when its underlying type is a number, `bool` or `char`, which call no
code: `Meters + Meters` is a `Meters`, and `Meters < Meters` a `bool`. A
number here is any numeric type of 3.2 and 3.3: an integer, a float, a
vector, a matrix or a complex number. A distinct type over any other type
has no operators, and that includes a distinct type over another distinct
type: for `type Height = distinct Meters;`, `h + h` is
`invalid-operand-type`.

The underlying type of a distinct type is never a parameter-only type
(3.6): `distinct []u8` is `parameter-only-type`, wherever it is written.

A distinct type may have type parameters, which its underlying type uses:
`type Tagged[T] = distinct T;` makes `Tagged[i32]` and `Tagged[str]`
distinct types of their own.

### Type aliases

```c
type Size = usize;
```

An alias is another name for the same type. Aliases that name each other in
a cycle, `type A = B; type B = A;`, name no type (`recursive-struct`).
An alias may name a parameter-only type (3.6), `type Op = fn(i32) i32;`;
where the alias is used, it is checked as the type it names.

## 3.4 Owned types

Owned types are move-only. They are usually defined in the standard library:

| Type | Description |
|---|---|
| `List[T]` | growable array |
| `Map[K, V]` | hash map; `K` must conform to `Eq + Hash` |
| `Box[T]` | a single heap-allocated `T` with unique ownership |
| `Box[dyn I]` | a heap-allocated value of any type that conforms to `I` |
| `StringBuilder` | mutable UTF-8 string under construction |
| `File`, `Socket`, ... | OS resources, closed on `drop` |

User types become owned by declaring a `drop` method
(see [7.8](07-memory.md#78-destruction)).

`Box[T].new(v)`, or `.new(v)` where a `Box[T]` is expected, moves `v` into
a new box. For `b` a `Box[T]`, `*b` is the boxed value, a place that is
mutable when `b` is (6.2). Nothing reaches through a box: the fields,
elements and methods of `T` are reached only through `*b`, as
`(*b).x += 1`, `(*b)[i]`, `(*b).m()` and `f(mut *b)`, and `b.x`, `b.m()` and
`b[i]` are `unknown-member` (`invalid-operand-type` for `b[i]`, as for any
type without indexing), unless `Box[T]` itself has the method
(`b.into_inner()`, std 3). A `Box[T]` converts to `Box[dyn I]` when `T`
conforms to `I` (3.10). For `b` a `Box[dyn I]`, `*b` is a place of type
`dyn I` (8.6): a method of `I` is called on it, `(*b).area()`, dispatching
to the boxed value's type, a `mut self` method only when `b` is mutable;
and it may be passed to a `dyn I` parameter, and as a `mut` argument to a
`mut dyn I` parameter.

## 3.5 Counted types

- `str` is an immutable UTF-8 string. Copying it is cheap. String literals
  are statically allocated.
  `builtin.from_utf8(b: []u8) str ! Utf8Error` validates the complete byte
  sequence and makes an owning copy, as `str.from_utf8` does. Failure reports
  the length of the longest valid prefix in `Utf8Error.valid_up_to`.
  `builtin.from_utf8_unchecked(b: []u8) str` also makes an owning copy, but
  does not validate: the caller must establish that all bytes are valid UTF-8,
  including complete scalar boundaries. It requires an `unsafe` block or
  `unsafe fn` (13.1), in every module, including std. Passing invalid UTF-8
  violates its unsafe precondition. Empty input and embedded NUL are valid.
  Neither constructor borrows its input after returning. Both are predeclared
  with ordinary shadowing; `builtin.` qualification always selects them.
  The unchecked intrinsic is call-only, not a first-class function value.
  The standard-library constructor
  `str.from_utf8_owned(bytes: move List[u8]) str ! Utf8Error` consumes the
  list on success or failure and validates only its initialized bytes. On
  success it transfers ownership of the byte allocation without copying the
  payload; strings and their character-aligned slices share that storage.
  On failure it releases the buffer and reports the same longest-valid-prefix
  error as the borrowed constructor. Spare capacity is not text and may remain
  allocated for nonempty results; empty input releases any reserved storage.
- `shared T` is a handle to an immutable object of type `T` on the heap,
  created by `share(v)`, which moves `v` in (see
  [7.7](07-memory.md#77-sharing)). It is never null; use `?shared T` for an
  optional handle.
- `shared dyn I` is a handle to an immutable object of any type that
  conforms to `I`; a `shared T` converts to it (3.10).
- `shared fn(A) R` is a stored closure (3.7).

Copying a handle retains its object, and destroying a copy releases it
(7.8). A copy out of a local at its last use
([7.2](07-memory.md#last-use-moves)) hands the handle over instead, and
so does `move s` ([5.14](05-expressions.md#514-move-expressions)).

Nothing reaches through a handle. For `s: shared T`, `*s` is the object,
a read-only place, and the object's fields, elements and methods are
reached only through it: `(*s).x`, `(*s)[i]`, `(*s).area()`, and
`show(*s)` or `show((*s).pos)` passes the object or a field to a read
parameter without a copy. `s.x` and `s.area()` are `unknown-member`, and
`s[i]` is `invalid-operand-type`, unless the handle type itself has that
method: `s.clone()` copies the handle (8.5). Nothing reached through
`*s` can be written: shared ordinary data is deeply immutable (chapter 11).
A method of `T` with a `mut self` or `move self`
receiver called on `*s` is `mut-of-immutable`. A `shared T` does not
conform to the interfaces `T` conforms to: as a counted type it conforms
to `Clone` only (8.5). For `s: shared dyn I`, `*s` is a read-only place of
type `dyn I` (8.6), on which the `self` methods of `I` are called,
`(*s).area()`. Calling a `shared fn` value, `f(x)`, is an operation of the
handle itself.

## 3.6 Parameter-only types

The following types are the types of parameters and of nothing else:

<!-- matrix:parameter-only -->
| Type | Modes | Argument marker for read | Description |
|---|---|---|---|
| `[]T` | read | none | read-only slice: pointer and length |
| `[]mut T` | read | `mut` | mutable slice |
| `[rank N]T` | read | none | read-only N-dimensional view of rank at least 2 (see below) |
| `[rank N]mut T` | read | `mut` | mutable N-dimensional view of rank at least 2 |
| `dyn I` | read mut | none | a value of any type that conforms to `I`, with its methods (see [8.6](08-generics.md#86-dynamic-dispatch)); a `d: mut dyn I` parameter may also call its `mut self` methods |
| `fn(A, B) R` | read | none | a function, or a function literal that may use the caller's variables (3.7) |
| `do(A, B)` | read | none | a block (3.7, [5.15](05-expressions.md#515-block-arguments)) |
| `Scope` | read | none | a task scope, bound by `scope (s)` and passed on to functions that spawn in it ([11.2](11-concurrency.md#112-scopes-and-spawn)); the binding of `scope (s)` is its one other occurrence |
<!-- /matrix -->

Such a type may be the whole type of a parameter of a function, a method,
an interface method, a function literal, a function type or a block type:
`fn fill(buf: []mut u8, v: u8)`, `fn each(xs: []i32, f: fn(i32))`,
`body: do([]u8)`. Any other occurrence is
an error (`parameter-only-type`), reported where the type is written: a
local, a result, a field, an element of an array, tuple, optional, slice
or view, a type argument, the target of `shared`, `Box` or `distinct`, a
module-level binding and a `const`. So `?fn()`, `([]u8, u8)`, `[][]u8`
and `List[[]u8]` are errors wherever they are written. Each such
occurrence is one error, also one inside another: `?fn([][]u8)` is
`parameter-only-type` at `fn([][]u8)`, an element of an optional, and
again at the inner `[]u8`, an element of a slice. Two of them on one
line are one diagnostic (docs/diagnostics.md). The exceptions are
storable types that hold such a value behind a handle: `shared dyn I`,
`shared fn(A) R` and `Box[dyn I]` (3.7, 8.6), and the `[]dyn I` that an
argument pack `..dyn I` receives (4.2), which is written only as the
pack. A `const` of a parameter-only type is
this error, for each such occurrence, and no other. A type alias is checked where it is used (3.3),
so `type Op = fn(i32) i32;` is valid, and `Op` may be written wherever
`fn(i32) i32` may; an occurrence inside the alias's own type is reported
at the use, so `b: BB` with `type BB = [][]u8;` is `parameter-only-type`
at `BB` (one diagnostic, for the field and for the inner `[]u8`).

A value of a parameter-only type is made only at a call, by the argument
that the parameter receives (3.10): an array, a `List` or another slice for
a slice parameter, a value of a conforming type for a `dyn I` parameter, a
named function or a function literal for a `fn` parameter, a block for a
`do` parameter. The *view expressions* below, which give a slice or a view
of a place, are written only as such an argument, as the receiver of a
method of the slice or view, as the operand of a `for` (6.5), or as the
operand of another view expression: `sum(xs[1..])`, `fill(mut grid.reshape(h, w), 0)`,
`f(xs[1..].reshape(2, 3))`. View expressions compose: wherever a view
expression may be written, it may be taken apart as a view parameter can,
as the receiver of `transpose`, indexed, or sliced:
`f(s.reshape(2, 3).transpose())`, `s.reshape(2, 3)[i, j]`,
`g(s.reshape(2, 3)[1, ..])`. Written anywhere else, as in
`let s = xs[1..];`, a view expression is `parameter-only-type`. Since a
parameter-only value is never stored or returned, it never outlives the
call that made it, and the rules of 7.3 keep it from overlapping anything
the call changes.

Every view expression gives a read-only slice or view, whatever it is
made from; `mut` written on it makes it mutable (below).

| View expression | Gives, read-only |
|---|---|
| `a[i..j]` and the other ranges of 5.7 | a slice of an array, `List`, slice or `StringBuilder` (as bytes) |
| `s.as_bytes()` | for `s` of type `str`: a `[]u8` of its bytes, read-only |
| `a.reshape(e0, e1)`, `a.reshape_col_major(e0, e1)`, `a.strided((e0, e1), (s0, s1))` | an N-dimensional view (below) |
| `v.transpose()`, `v[r0, r1]` | a view of a view parameter or view expression `v` (below, 5.7) |
| `v[i, ..]`, `v[.., j]` | a slice of a row or column of a view `v`; traps if the stride of the range's dimension is not 1 (`non-contiguous-view`, 5.7) |

A `str` has no other view expression: `s.chars()` gives a value of the
library type `Chars`, which has an `each` method
([std 3](../docs/std.md)), not a slice.

A view expression is read-only, also one made from a mutable place or a
mutable slice or view: for `s: []mut f32`, `s[1..]`, `s.reshape(h, w)` and
`m.transpose()` of an `m: [rank 2]mut f32` are read-only. Written `mut`, as a
`mut` argument (4.2) or by the `mut` of a `for` (6.5), a view expression,
or an element of one, is mutable when its *source*, the place or the
slice or view parameter that the view expressions start from, is a mutable
place or a mutable slice or view: `f(mut a[i..j])`,
`fill(mut s.reshape(h, w), 0)`, `g(mut m.transpose())`; of any other
source it is `mut-of-immutable`. A `[]mut T` parameter passes on to a
`[]T` parameter as well, and a mutable view to the read-only view of its
rank (3.10).

### N-dimensional views

A view `[rank 2]T` sees a two-dimensional grid of `T` elements in memory;
`[rank 8]T` sees an eight-dimensional one. The *rank* is the integer literal
after contextual `rank`. It must be at least two (`invalid-view-rank`);
there is no language upper bound on rank. `[]T` remains the rank-one slice.
The mutable spelling is `[rank 8]mut T`. Rank is fixed in the type, not a
runtime value; the rank position accepts an integer literal, not a general
constant expression or a type parameter. `[rank]T` still denotes an array
whose length is the expression `rank`.

A view holds a pointer and, for each dimension
`d`, an *extent* (the number of positions) and a *stride* (the distance in
elements between neighbors). Element `(i0, i1)` of a rank-2 view is
`i0 * stride(0) + i1 * stride(1)` elements past the pointer, and likewise for
the other ranks. For rank 2, dimension 0 is the row and dimension 1 the
column. Strides are non-negative `i64` values, so a view never runs backwards.

Views are made from a slice, an array or a `List`, as arguments:

| Expression | View |
|---|---|
| `s.reshape(e0, e1)`, with one extent per dimension for any rank of at least 2 | all of `s`, row-major: the last stride is 1 and each other stride is the product of the extents after it |
| `s.reshape_col_major(e0, e1)`, and any higher rank | all of `s`, column-major: the first stride is 1 |
| `s.strided((e0, e1), (s0, s1))`, and any higher rank | the given extents and strides, from the start of `s` |

The arguments are `i64` and must be non-negative (a negative extent or stride
traps with `invalid-argument`). `reshape` and `reshape_col_major` trap unless
the product of the extents is `s.len()` (`invalid-argument`), and `strided`
traps if an element would lie past the end of `s` (`index-out-of-bounds`).
These checks compute exactly, so extents whose product overflows `i64`
give the same traps. A nested array `[M][N]T` converts to `[rank 2]T`, and as a
`mut` argument to `[rank 2]mut T` (3.10), with extents `(M, N)`, so `v[i, j]` is
`a[i][j]`; so do arrays nested to any depth of at least two, to a view of that
rank, with their extents in the same order.

A mutable view must reach a different element for each index. When one is
made, its dimensions with an extent above 1 are ordered by stride, and the
smallest stride must be at least 1 and each other at least the previous
stride times the previous extent; otherwise the creation traps
(`invalid-argument`). A view with an extent of 0 has no elements and always
passes. Read-only views may overlap, and a stride of 0 repeats a row or a
column. A `strided` view that both reaches past the end and fails this check
traps with `index-out-of-bounds`.

| Method | Result |
|---|---|
| `v.extent(d)`, `v.stride(d)` | `i64`: the extent or stride of dimension `d`; traps if `d` is negative or not below the rank (`index-out-of-bounds`) |
| `v.rows()`, `v.cols()` | rank 2: `v.extent(0)` and `v.extent(1)` |
| `v.transpose()` | rank 2, a view expression: the same elements with the extents and strides swapped, so `v.transpose()[j, i]` is `v[i, j]`; copies nothing |
| `v.is_contiguous()` | `bool`: whether the elements are adjacent in row-major order, that is, each stride of a dimension with an extent above 1 is the product of the extents after it |

```c
fn scale_rows(m: [rank 2]mut f32, k: f32) {
    for (i in 0..m.rows()) {
        for (j in 0..m.cols()) { m[i, j] *= k; }
    }
}

fn halves(data: []mut f32, h: i64, w: i64) {
    let mid = h / 2 * w;
    scale_rows(mut data[..mid].reshape(h / 2, w), 2.0);
    scale_rows(mut data[mid..].reshape(h - h / 2, w), 0.5);
}
```

## 3.7 Function types

| Type | Kind | Typical use |
|---|---|---|
| `fn(A) R` | parameter-only | callbacks during a call: `sort_by`, `retain`. A function literal given to it may use and change the caller's variables (5.11, 7.5). Never allocates. |
| `once fn(A) R` | owned | a stored callback that is consumed by invocation and can move out its captures (5.11). |
| `shared fn(A) R` | counted | stored callbacks, event handlers, work sent to tasks. A function literal converted to it copies or moves what it uses when it is made, and cannot change it (5.11). |
| `extern fn(A) R` | plain | C function pointers |
| `do(A)` | parameter-only | a block given to a call ([5.15](05-expressions.md#515-block-arguments)) |

A closure type written with `pure` or `hermetic`, as `pure fn(A) R` or
`shared hermetic fn(A) R`, holds only code of that kind (see
[14.1](14-contracts.md#141-pure-and-hermetic-functions)): a named function
declared `pure` (for a `hermetic` type, `pure` or `hermetic`), or a function
literal written with that word (for a `hermetic` type, `pure` or
`hermetic`: `pure fn(x) => x > 0`, 5.11). A pure closure type converts to the
same type with `hermetic` in place of `pure`, and either to the same type
without it; nothing converts the other way (`type-mismatch`), so a literal
written without `pure` or `hermetic` is never of such a type. Pure and
hermetic functions may call a closure of either kind. A `pure` closure type
with a `mut` parameter, or a parameter whose type is mutable (`[]mut T`, a
mutable view), is an error at that parameter (`impure-operation`), as it is
on a pure function.

```c
pure fn count_if(xs: []i32, keep: pure fn(i32) bool) i64 {
    var n: i64 = 0;
    for (x in xs) { if (keep(x)) { n += 1; } }
    return n;
}
```

The return type extends as far as possible: `fn(A) R ! E` is a function
returning `R ! E`. For an error union of a function, name the function type
with an alias: `type Op = shared fn(A) R;` and then `Op ! E`.

The parameters of a function type are not named: `fn(a: i32) bool` is an
error (`named-function-type-parameter`). Two function types are identical
when their parameters with their modes, their results and their `pure` or
`hermetic` are.

A block type `do(A, B)` lists the types of the block's parameters, each with
`mut` or `move` before it as for a parameter (4.2): `do(mut T)` gives the
block a mutable place. Like a function type's parameter types, they may be
parameter-only types (3.6): `do([]u8)`. It has no result type: calling a
block gives a `bool` (5.15).

A non-variadic `extern fn` declaration already has the corresponding
`extern fn` type when named as a value, even without an expected type.
A variadic C function must be called directly (`type-mismatch`).

A named BunnyHopper function converts to `fn` and to `shared fn`, and to
`extern fn` only if it is marked `@export` (see
[13.5](13-c-interop.md#135-exporting-to-c)). A named BunnyHopper function, and a function literal that
uses nothing of the enclosing function, converts to `shared fn` as a static
object: nothing is allocated. A named function with no expected type, as
in `let f = twice;`, is a `shared fn` with the function's parameters,
their modes, its result and its `pure` or `hermetic`. A `shared fn` value
is passed to a `fn` parameter of the same type.

## 3.8 Raw pointers

`*T` and `*const T` are C-compatible raw pointers. They are plain types and may
be stored anywhere, but dereferencing them, doing arithmetic on them, and
converting other values to them requires `unsafe` (see
[13.1](13-c-interop.md#raw-pointer-operations)). Raw pointers are never
null; use `?*T` for a pointer that may be null. `*c_void` and
`*const c_void` point to an opaque target, as C's `void *` does (13.2).

`cstr` is a plain type with the representation of `*const c_char`: a pointer
to NUL-terminated bytes, for passing strings to C. `c"..."` literals have this
type and point to static storage. Other `cstr` values come from C, from
`cstr.from_ptr`, or from a `CString`, the standard library's owned copy of a
`str` in a NUL-terminated buffer; reading through a `cstr` requires `unsafe`
([13.1](13-c-interop.md#raw-memory-as-slices-and-strings)).

## 3.9 Untagged unions

```c
union IntOrFloat { i: i32; f: f32; }
```

Untagged unions exist for C interoperability. Every field must be plain,
and a field has no default value (`union-field-default`). Writing a field is
safe; reading one requires `unsafe`. A compound assignment such as
`u.f += 1.0` reads the field, so it requires `unsafe` too. Writing a field
changes exactly the bytes of that field; the other bytes of the union keep
their values.

A union value is made by a literal that names exactly one field,
`IntOrFloat{ f = 1.5 }`, which needs no `unsafe`. The bytes of the union that
the field does not cover are zero (see
[5.8](05-expressions.md#58-literals-of-composite-types)).

```c
union Wide { lo: u8; both: [2]u8; }

fn halves() {
    var w = Wide{ lo = 7 };          // both is [7, 0]
    w.lo = 9;                        // both is [9, 0]
    unsafe { w.lo += 1; }            // reads lo
    let hi = unsafe { w.both[1] };   // 0
}
```

## 3.10 Type identity and conversion

Two types are identical if they are the same named type, or are built by the
same type constructor from identical types. Structurally equal named types are
different types.

Conversions happen implicitly only where a value of another type is expected,
and only in these cases:

1. A value of type `T` converts to `?T`.
2. As an argument for a `[]T` parameter, `[N]T`, a `List[T]` and the other
   owned collections of the standard library that store their elements
   contiguously convert to the slice of all their elements; written as a
   `mut` argument of a mutable place, to `[]mut T` (see
   [4.2](04-declarations.md#parameter-passing-modes)). In the same way, a
   nested array `[M][N]T` converts to `[rank 2]T` and `[rank 2]mut T`, and arrays
   nested to any depth of at least two to the view of that rank (3.6). An
   argument that is a value, such as a call or an `if` expression giving an
   array, is a temporary (5.1) that converts in the same way to a read-only
   slice or view: `sum(if (c) a else b)` for `fn sum(xs: []i32)`.
3. As an argument, a `[]mut T` parameter converts to `[]T`, and a mutable
   view parameter to the read-only view of the same rank.
4. As an argument for a `dyn I` parameter, a value whose type conforms to
   `I` converts to `dyn I`, and written as a `mut` argument of a mutable
   place, under the condition of 8.6, to the `mut dyn I` that may call its
   `mut self` methods. A `Box[T]` converts to `Box[dyn I]` and a
   `shared T` to `shared dyn I` when `T` conforms to `I`, moving or
   retaining the object. `dyn I`, `Box[dyn I]` and `shared dyn I` convert
   to the same form of an interface `J` that `I` includes (see
   [8.6](08-generics.md#86-dynamic-dispatch)).
5. A named function converts to a closure type (see 3.7), a `pure` one also
   to a `pure` or `hermetic` closure type and a `hermetic` one to a
   `hermetic` closure type; a `pure` closure type converts to the same type
   with `hermetic` instead, and either to the same type without it. As an
   argument, a `shared fn` value converts to the `fn` type with the same
   parameters and result, and with the same `pure` or `hermetic`, the
   `hermetic` of a `pure` one, or neither, in this one step: a
   `shared pure fn(i32) i32` is passed to a `fn(i32) i32` parameter.
6. Errors do not convert implicitly between error types. At an unwrap of
   `try` and at `fail`, the error must have the function's error type
   (see [9.3](09-errors.md#93-propagating-errors)).
   An error value never converts to an error union by assignment or
   `return`.
7. A value of type `T` converts to `T ! E`, as a success:
   `let r: u32 ! ParseError = 5;`.
8. A raw pointer `*T` converts to `*const T`, to `*c_void` and to
   `*const c_void`, each in one step, and a `*const T` to `*const c_void`
   (see [13.1](13-c-interop.md#raw-pointer-operations)); with rule 1, a
   `*T` also converts to `?*const c_void`. An optional raw pointer converts
   in the same way under its `?`, as a base step: `?*T` to `?*const T`,
   `?*c_void` and `?*const c_void`, and `?*const T` to `?*const c_void`.
   No conversion goes the other way; `ptr_cast` does that, in `unsafe`
   code.
9. A value of a payload type `E.Variant` (3.3) converts to the enum `E`,
   the value of that variant with that payload. The payload is moved
   when its type is not copied implicitly, and copied otherwise, as a
   binding of it would be (7.1, 7.2). A payload whose type is not copied
   implicitly converts only where the value is consumed, never as a read
   argument, which would move it into a temporary (`type-mismatch`): bind
   it first, `let v: E = p;`, or pass the payload type. Nor does a payload
   convert as the operand of an operator, or at `fail`, which requires the
   function's error type. A value variant's value never converts: an `i64` is not a
   `Value`, and `Value.Int(n)` builds one.

These conversions compose in one way only. A *base step* is one of rules 2
to 5, 8 and 9. A value of type `S` converts to an expected type `X` other
than `S` thus:

- when `X` is an error union `U ! E`, the value is a success (rule 7): it
  is of type `U`, or converts to `U` by the next two steps;
- when `X`, or that `U`, is an optional `?V`, the value is wrapped
  (rule 1): it is of type `V`, or converts to `V` by one base step, except
  that an optional raw pointer converts by rule 8 under its `?`;
- otherwise, one base step converts it.

No other composition exists. So with `b: Box[C]` for a `C` that conforms
to `Shape`, `let a: ?Box[dyn Shape] = move b;` (rule 4, then 1),
`let o: ?shared fn() u8 = one;` (rule 5, then 1) and `let r: ?u32 ! E = 5;`
(rules 1 and 7) are valid, while `5` does not convert to `? ?u32`, which
would take rule 1 twice, and a `?Box[C]` does not convert to
`?Box[dyn Shape]`. Which
conversion applies is decided on the value's type, which is always known
where the value is written (8.2).

At a `mut` argument (`f(mut x)`, 4.2) the callee changes the caller's
place, so the argument is never converted into a temporary whose changes
the caller would not see. For a `mut` parameter, the argument is a place of
the parameter's type; a `mut dyn I` parameter takes a place whose type
conforms to `I` (rule 4), and a mutable slice or view parameter a place that
rule 2 or 3 converts. An argument whose type is the read-only form of
the parameter's, a `[]T` given for `[]mut T` or a read-only view for the
mutable view of its rank, is not a mutable place: `mut-of-immutable`
(4.2), and only that. Any other difference from the parameter's type is
`type-mismatch`. So with `fn g(x: mut ?i32)` and `var a: i32`, `g(mut a)`
is `type-mismatch`; a `?i32` must be passed.

A value is expected to have a type also as an element of a tuple or array
literal, or a field of a struct literal, whose type is known, so these
conversions apply to each element and field: with `fn one() u8`,
`let t: (shared fn() u8, u8) = (one, 2);` and `H{ f = one }` for a field
`f: shared fn() u8` are valid. Where `?T` is expected for a closure type
`T`, a named function converts to `T` by rule 5 and then to `?T` by rule 1,
and a function literal is a literal of type `T` (5.11):
`let o: ?shared fn() u8 = one;`, and passing `one` or `fn() => 4` for a
`?shared fn() u8` parameter, are valid.

Three more positions *convert as a binding does*: a branch of an `if` or
`match` expression that has an expected type, with that type (5.12); the
right operand of `??` in its value form, with the left operand's payload
type (5.5); and the handler expression of `catch`, with the left
operand's success type (9.4). A value there takes every conversion that
a binding with the type written takes.

All other conversions use `as` (see [5.6](05-expressions.md#56-conversions)).
Numeric types never convert implicitly; the one exception is an operator
applying a scalar to every lane of a vector (3.3).

### Type depth

A type built from other types by a type constructor has those types as its
*components for depth*, which, unlike the components of 3.1, include the
targets of handles: the `T` of `?T`, `[N]T`, a slice or view of `T`, `*T`,
`shared T` and `Box[T]`; both sides of `T ! E`; the elements of a tuple; the
parameter and result types of a function or block type; the type arguments
of a generic type, a `dyn` interface or a built-in `vec`, `mat` or `complex`
type. Constant arguments are not components. An alias stands for the type
it names. A type's *depth* is 1 when it has no components for depth, such
as a primitive type, `str`, a type parameter or a named type without type
arguments, and otherwise 1 more than the greatest depth of these
components: `?List[(u8, str)]` has depth 4.

A type's *size* is the number of its parts: 1 for the type itself, plus
the sizes of its components for depth, each occurrence counted again. So
`(u8, u8)` has size 3, `?List[(u8, str)]` size 5, and a pair nested in
pairs `n` deep, `((u8, u8), (u8, u8))` for `n = 2`, size `2^(n+1) - 1`.
An alias counts as the type it names.

A type deeper than 64 is an error (`type-too-deep`), and so is a type
larger than 4,096 (`type-too-complex`), reported where it is written, or,
for the type of an expression, at the expression. A type written in a
body, such as the argument of `sizeof` or `alignof`, a type argument, a
cast's target or a binding's written type, is written there. For the types that
instances of generic declarations need, see
[8.4](08-generics.md#finite-instantiation).
