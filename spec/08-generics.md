# 8. Generics and interfaces

Generics and interfaces are one feature. An interface declares a set of
methods. It can be used as a *constraint* on a type parameter (static dispatch,
compiled once per type) or as a *dynamic type* (`dyn I`, dispatched through a
vtable).

## 8.1 Interfaces

```c
interface Shape {
    fn area(self) f32;
    fn scale(mut self, k: f32);
}

interface Ord: Eq {                   // Ord includes Eq's methods
    pure fn cmp(self, other: Self) Ordering;
}

interface Source[T] {
    fn next(mut self) ?T;
}
```

An interface contains only method signatures. Within an interface, `Self`
denotes the conforming type. Interfaces may list other interfaces after `:`,
whose methods they include. The includes form no cycle: an interface that
includes itself, directly or through other interfaces (`interface A: B`
and `interface B: A`), is an error (`interface-include-cycle`), reported
at each interface on the cycle. An interface reached along several paths,
as in a diamond, is included once. Two functions of one name that an
interface declares or includes from different interfaces, or that the
constraints of one type parameter name, are one function where their
signatures are the same, markers included, with their interfaces'
arguments put in as they are written. Where they differ no type could
conform to both (4.3), and it is an error (`duplicate-declaration`),
reported at the interface or at the type parameter.

An interface may also declare functions without a receiver, which a
conforming type provides as associated functions (see
[4.3](04-declarations.md#43-methods)). Generic code calls them through the type
parameter:

```c
interface Decode {
    fn decode[D: Decoder](d: mut D) Self ! DecodeError;
}

fn load[T: Decode](text: str) T ! DecodeError {
    var d = json.Decoder.new(text);
    return T.decode[json.Decoder](mut d);
}
```

A method or associated function of a constraint is called through the
type parameter, `T.decode[json.Decoder](mut d)`, as one of a type is called through the
type (4.3), but it is never named as a function value: `T.decode` without
a call is an error (`must-be-called`), since which function it is depends
on the type argument. A function literal that calls it is written
instead, `fn(d) => T.decode[json.Decoder](mut d)`.

Interfaces have no:

- default method bodies;
- associated types (use type parameters on the interface instead, as in
  `Source[T]`);
- fields or constants.

An interface may require a method or associated function with type or constant
parameters of its own. These parameters are written and supplied as on an
ordinary generic method (4.3, 8.2). Such an interface is a static constraint;
it is not dyn-compatible (8.6), including when the generic function is inherited
from an included interface. Generic functions may call these methods through
their constrained type parameters without erasing the concrete receiver type.

A method in an interface may be marked `pure` or `hermetic` (see
[14.1](14-contracts.md#141-pure-and-hermetic-functions)).

## 8.2 Generic declarations

```c
fn max[T: Ord](a: T, b: T) T {
    return if (a.cmp(b) == .Greater) a else b;   // error: T is move-only; see 8.4
}

struct Pair[A, B] { first: A; second: B; }

fn sum[T: Number](xs: []T) T { ... }

struct Matrix[T: Number, R: i64, C: i64] { data: [R][C]T; }
```

Type parameters are written in square brackets after the name. Each has an
optional constraint, which is an interface or several joined with `+`:
`[K: Eq + Hash, V]`.

A method of a generic type has exactly the type's parameters, with the
constraints the type declares on them; it cannot add constraints to them
(`constrained-method`, see [4.3](04-declarations.md#43-methods)). A
method's own type parameters, written after its name, may be constrained
as a function's are: `fn List[T].index_of[U: Eq](self, ...)`. An
operation that needs more of the type's parameters than the type requires
is a generic free function of the type's module, or the type declares the
constraint on its own parameter: `struct Set[T: Eq + Hash]`.

### Constant parameters

A parameter declared with an integer type (`R: i64`) is a constant parameter.
Constant parameters must have integer types: a parameter declared with
another primitive type (3.2), such as `[N: f32]` or `[B: bool]`, is
`type-mismatch`, at that type.

The argument of a constant parameter is a constant expression of the
parameter's type (5.9), or a constant parameter of the enclosing
declaration standing alone: `Matrix[f32, 4, 4]`, `zero[N]()`. Anything else
is an error: an expression that is not constant, such as a parameter or a
`let`, is `non-constant-argument`, and an expression that computes with a
constant parameter, such as `N + 1` or `N * 2`, is
`constant-parameter-arithmetic`.

Inside its declaration, a constant parameter is used in array, vector and
matrix sizes, under the same rule: a size that mentions a constant
parameter is that parameter alone, `[N]u8` or `vec[T, N]`, and `[N + 1]u8`
or `[(N * 2)]u8` is `constant-parameter-arithmetic`. So two sizes are the
same when they are the same parameter or the same value. Elsewhere in a
body, a constant parameter standing alone is a constant expression of its
type, so `const K: i64 = N;` is valid. An expression that computes with
it, such as the index `N - 1`, is evaluated as any other expression, at
run time; it is not a constant expression (5.9), so
`const K: i64 = N - 1;` is `non-constant-initializer`.

`sizeof(T)` and `alignof(T)` of a type that mentions no type parameter
are constant expressions, and so arguments of a constant parameter:
`zero[sizeof(u32)]()`, and in a type, where a constant argument that
begins with a name is parenthesized (A.8, rule 6), `Buf[(sizeof(u32))]`.
Of a type that mentions a type parameter they are not:
`zero[sizeof(T)]()` is `non-constant-argument`.

### Type arguments and expected types

Generic types and generic functions used as values take written type
arguments, as in `List[i32]` and `max[u8]`. A method or associated
function of a generic type takes the type's arguments from the receiver
or the qualified type. Write the remaining arguments as in
`max[i32](a, b)` and `xs.map[i64](f)`, or omit them all in a direct
call to infer them from the value arguments.

Inference proceeds left to right. A parameter whose type still contains
an inferred variable is matched structurally against its argument. An
array or list can match a slice through its element type, and a function
argument can match a callable parameter subject to its ordinary callable
conversions. A parameter whose type is known provides the ordinary
argument context and conversions. Untyped numeric constants can take the
type inferred from another argument, or their default type (2.7) if
still unbound at the end of the call. A context-dependent expression
such as `.{ ... }` needs the corresponding type to be known when it is
checked. The result context and the set of available specializations
never contribute type arguments. If an argument remains undetermined,
write the entire type argument list (`type-argument-count`).

A written list of the wrong length, or a list on a non-generic declaration,
is `type-argument-count`. Type names and function values that require
type arguments also report it when those arguments are missing. Other
forms supply type arguments from their own context: the forms that
start with `.` take the expected type (below); the built-in `take`,
`replace`, `swap`, `share` and `unshare` take the type of their first
argument (5.10); the built-in conversions `math.truncate[T](x)`,
`math.try_as[T](x)` and `bitcast[T](x)` are written with their target `T`
only, and take their source type from the argument `x` (5.6, 13.1); and a
decorator takes the type arguments of its function from the decorated
function's written signature (4.8).

A type argument to an ordinary type parameter is storable: a parameter-only
type (3.6) or a scoped type (3.1, 7.10), or a type that contains one, is
never an argument to an ordinary type parameter (`parameter-only-type` for a
parameter-only type, `lexical-reference-signature` for a scoped type), so
`List[[]u8]`, `Pair[fn(), i32]`, `keep[dyn Shape]()` and `List[Writer]` are
errors. A generic function takes a slice, a `dyn` value or a closure as a
parameter written with that type, `xs: []T` or `f: fn(T) R`, never as a value
of a type parameter. A generic function or interface method that accepts a
scoped type (7.10) marks its type parameter `scoped`, as in
`fn visit_writer[scoped W: RecordWriter](value: T, writer: mut W)`. Both
storable and scoped types may instantiate a `scoped` type parameter; an
ordinary type parameter never stands for a parameter-only or scoped type.

Types are not inferred from later uses. Signatures, field types, and the
types of module-level declarations are written out. A `let` or `var`
without a type takes the type of its initializer, and an untyped constant
there takes its default type at once (2.7): `var i = 0;` is an `i64`,
whatever later uses of `i` would need, so a counter compared with
a `u32` is declared `var i: u32 = 0;`. An initializer that has no
type of its own, such as `null`, `.Red` or `.new()`, needs a written
type: `let xs: List[u8] = .new();`.

What remains is the *expected type*, which flows into an expression from
its context and gives a type to the forms that have none of their own:
untyped constants (2.7), `null` (3.3), the forms that start with `.`
(`.V`, `.V{ ... }`, `.{ ... }`, `.name(...)`, 5.8), array literals written
without their element type (5.8), and the parameter types of function
literals (5.11).

1. A declared binding type, a parameter type, the function's return type,
   a field type, the target of an assignment, and the other operand of a
   binary operator give an expression an expected type. The operands of
   every binary operator, arithmetic, bitwise and comparison alike, give
   each other one in both directions, whenever one has a type: `.V + x`
   gives `.V` the type of `x`, and is then whatever `+` on that type is,
   `invalid-operand-type` for an enum (5.3). A condition (of `if`, `while`
   or a guard) gives an expected type too, `bool`, and so does an index
   or a slice bound, `i64`. An argument's expected type is its
   parameter's type, with the call's type arguments put in:
   `max[u8](1, 2)` gives each constant the type `u8`, and
   `sort.sort_by[i64](mut xs, fn(a, b) => b.cmp(a))` gives the literal's
   parameters the type `i64`.
2. The expected type flows on through parentheses, into each branch of an
   `if` or `match` expression, an expected optional one into the handler of
   a `catch` (9.4), and an expected tuple type gives each element of a
   tuple literal its element type: in `let p: (u8, ?str) = (1, "x");`, `1`
   is a `u8` and `"x"` converts to `?str`. An expected array or slice type
   gives each element of an array literal written without its element type
   that type's element type in the same way (see
   [5.8](05-expressions.md#58-literals-of-composite-types)). An expected
   integer type also flows into an untyped integer left operand of `<<` or
   `>>` when the right operand is not an untyped constant (5.3).
3. An expected `?T` or `T ! E` passes `T` on in the same way, looking
   through both layers, and the value then converts (3.10): in a function
   returning `?(Tok, i64)`, `return (.LParen, 1);` is valid.

An expected type only gives a type to these forms and decides the
implicit conversions of 3.10. It never chooses a type argument, and an
expression that has a type of its own keeps it: `let n: u64 = max[u32](a,
b);` is a `type-mismatch`, never `max[u64]`.

### Exact specializations

Within the declaring module, a function or method name can have one generic
primary and concrete bodies for distinct argument tuples. The primary is the
declaration found by name resolution. Its visibility, type parameters,
constraints and signature govern every call and function value.

```c
struct Point { x: i64; }

fn tag[T](x: T) str { return "generic"; }
fn tag(x: Point) str { return "point"; }

fn label[T]() str { return "generic"; }
fn label::[Point]() str { return "point"; }
```

A concrete declaration supplies the full substituted signature, including
the result, receiver and parameter modes, and the same effects as the
primary. Parameter names may differ. When the signature determines all
arguments uniquely by structural matching, the key may be omitted.
Otherwise write `::[...]` after the name. For a member of a generic type,
write the entire key in that form with the receiver type's arguments first,
as in `fn Box.tag::[i64, Point](self, x: Point) str`. The key must satisfy
the primary's constraints. Specializations must have a body and cannot
declare their own generic parameters. Kernel, scoped-result and external
functions cannot be specialized. Declaration order does not affect
selection. Multiple primaries or duplicate keys are `duplicate-declaration`.
A malformed specialization is `invalid-specialization`.

After type argument resolution and constraint checking, the compiler
selects the body whose key exactly equals the argument tuple, with the
generic body as fallback. `tag(p)`, `tag[Point](p)` and a function value of
`tag[Point]` therefore use the same body when `p` has type `Point`.
Specializations do not contribute separate methods to interface conformance.

### Decisions on known types

Some rules decide what an expression means from a type: which values `try`
unwraps and whether their error types match the function's (9.3), whether an optional chain's
result is flattened and which form of `??` applies (5.5), whether the
operand of `!` is an optional (5.5) and the left operand of `catch` an
error union (9.4), what `null` (3.3) and the forms that start with `.`
stand for, which implicit conversion of 3.10 applies, and which method or
field a name finds. Each such decision is made on the types known at that
expression, which are all of them: an expression's type follows from its
parts and its expected type, and nothing is left for a later use to fix.

Within an expression, its parts are checked from left to right: the
elements of a tuple or array literal and the fields of a struct literal,
the operands of an operator, `??` and `catch` included, and a receiver
before its arguments. The one exception is an operand that takes its type
only from the other operand, such as an untyped constant, `null` or `.V`,
which is checked after it: `.Low == x` is valid. The errors that name a
wrong shape, such as `unwrap-non-optional`, `catch-not-error-union`,
`missing-expected-type` and `type-mismatch` for `null`, are reported where
the decision is made.

In a generic definition, the decisions are made on the types as written
there, a type parameter being a type of its own, and every instance
follows them (8.4).

## 8.3 Conformance

A type conforms to an interface if it has a method with a matching name and
signature for every method of the interface. Conformance is structural: no
declaration connects the type to the interface. A `dyn I` type is the
exception: it conforms only to `I` and the interfaces `I` includes (8.6).
An interface method marked `pure` is matched only by a `pure` method, one
marked `hermetic` by a `pure` or `hermetic` method, and one marked neither
by any of these.

A method matches an interface method when, after the interface's arguments
and `Self` are put in, it has the same receiver and parameter modes,
parameter types and result type. Parameter names do not matter. Generic methods match by the number and kinds
(including `scoped`) of their own parameters, the same constraint sets, and the same signature after
positional renaming of those parameters. Receiver-type and interface arguments
are substituted separately from the method's own parameters. The method must
work for every argument permitted by the required constraints; no instantiation
search or implicit choice of method arguments is performed. Generic and
non-generic methods do not match. A missing or mismatched method is
`constraint-not-satisfied` at an instantiation and `does-not-conform` at a
conformance declaration, as for other signature mismatches. An argument
for a `dyn I` parameter or for an argument pack `..dyn I` whose type does
not conform to `I` fails the conversion of 3.10, and is `type-mismatch`.

Since methods must be declared in the type's own module (see
[4.3](04-declarations.md#43-methods)), the full method set of every type is part
of its module's interface, and checking conformance is a lookup in that set.
There are no orphan rules, no overlapping implementations, and no search.
Only methods visible where conformance is checked count: outside the type's
module, that means its `pub` methods. A private method satisfies an
interface only inside its type's module.

Built-in types conform through their built-in methods in the same way. A
built-in type has the methods that this specification or the standard
library ([std 3](../docs/std.md#3-prelude-types)) gives it: the
methods of the predeclared interfaces it conforms to (8.5), such as `cmp`
of `i64`; `len` and `contains` of arrays and slices (5.7);
the methods of N-dimensional views (3.6); those of `str` and the byte
methods of `[]u8` (std 3). Each counts for conformance, as a type argument
and in a conversion to `dyn`, exactly as a `pub` method declared with the
signature given there would, and is matched by the usual rules: one given
only for some element types, such as `contains` for an element type with
`==`, counts only for those, and one that is `pure` matches a `pure`
interface method. The methods std 3 marks `pure` are pure, and those it
marks `hermetic` hermetic; those of 5.7, 5.13 and 3.6 are pure, since they
only read their receiver, except a range's `next`. The byte methods are
declared for `[]u8`, so a `[]mut u8` does not conform through them. So
with `interface Sized { fn len(self) i64; }`, `str`, `[4]u8`, `[]u8`
and `List[i32]` all conform to `Sized`, and with
`interface Finder { fn find(self, sub: str) ?i64; }`, `str` conforms to
`Finder` while `[]u8`, whose `find` takes a `[]u8`, does not:

```c
fn size[T: Sized](x: T) i64 { return x.len(); }
fn first(f: dyn Finder, sub: str) i64 { return f.find(sub) ?? 0; }

fn sizes(s: str, xs: List[i32], b: []u8) {
    io.print("{} {} {} {}\n", size[str](s), size[List[i32]](xs), first(s, "l"), b.len());
}
```

The conformance of a type argument is checked where the instantiation is
written: at the call, the type or the conversion to `dyn`, with the
visibility there, whatever module declares the generic. With
`pub fn generic_eq[T: Eq](a: T, b: T) bool` declared in the module of a
`pub struct S` whose `eq` is private, `generic_eq[S](a, b)` is valid in
that module and `constraint-not-satisfied` in a module that imports it. A
function of the type's module may still use the private method for its
callers: `pub fn same(a: S, b: S) bool { return generic_eq[S](a, b); }` is
valid everywhere, since the instantiation is written in that module.

To make a type from another module conform to an interface it doesn't already
satisfy, wrap it in a distinct type and add the methods there.

### Conformance declarations

A type declaration may list interfaces:

```c
struct Point: Eq, Hash, Format { x: i32; y: i32; }
```

The listing only checks: the compiler checks conformance at the
declaration and reports missing methods there, rather than at a distant
use (`does-not-conform`), once for each listed interface the type does
not conform to, at that interface's name in the listing. A declared method that does not match, such as
an `eq` that is not `pure` beside a listing of `Eq`, is reported there
too. The listing generates nothing. This holds for `Eq`, `Ord`, `Hash`,
`Clone`, `Format`, `Encode` and `Decode` as for any other interface: the
type declares their methods itself, written by hand or by the generator
`tools/derive`, which writes them as ordinary source. For a generic type the
check does not depend on type arguments: the type's methods have the
type's constraints (8.2), so `struct Pe[T]: Eq` whose `eq` compares a
field of type `T` declares `struct Pe[T: Eq]: Eq`.

A `pub` type conforms to an interface it lists with methods visible
wherever the type is, when the interface is `pub` or predeclared: a method
that the listing needs, for the interface or one it includes, and that the
type declares without `pub` makes the listing an error
(`does-not-conform`), although inside the module that method satisfies
the interface. So a listing never states a conformance that holds only
inside the module: `pub struct S: Eq { pub v: i32; }` with a private
`pure fn S.eq(self, o: S) bool` is an error, while the same `S` without the
listing is valid and conforms to `Eq` inside its module only (above). A
private type, and a listing of a private interface, which no other module
can name, may be satisfied by private methods.

Listing an interface is never required for conformance, with one exception:
outside its module, a `pub` type with private fields conforms to `Plain`
only if it lists it (see [3.1](03-types.md#kinds-across-modules)). `Plain`
can be listed but not implemented: the listing is checked against the
type's fields.

## 8.4 Checking generic code

Generic bodies are type-checked once, at their declaration, against their
constraints. Move checks (chapter 7), the check of overlapping arguments
(7.3) and the check of definite assignment (4.1) also run once on the
generic body, never per instance. Inside a generic body, a value of an ordinary type parameter `T` supports only:

- the methods of `T`'s constraints;
- being moved, passed and dropped.

A `scoped` type parameter `W` (7.10) is even more restricted, checked once at
its generic definition: `W` may appear only as the whole type of a read or
`mut` parameter of the function or method (never as a result, local, field,
element or argument to a non-`scoped` type parameter), and values of `W`
support only calling the methods of `W`'s constraints or forwarding to another
`scoped` parameter of the same mode. Assigning, moving, swapping, replacing or
taking a value of `W` is `lexical-reference-use` at the generic definition
itself. Because these rules are checked once on the generic body, instantiating
a `scoped` type parameter with a reference-bearing struct never requires
post-monomorphization error checking.

A method that `T`'s constraints do not provide, called or named on a value
of `T` or through `T`, is `unknown-member`.

In particular, `T` is treated as move-only unless constrained by `Plain`, or
by an interface that includes it, such as `Number` (8.5), and values of `T`
cannot be implicitly copied. The `max` example in 8.2 fails because `a` is
a read parameter, and returning it would require a copy. It is written as:

```c
fn max[T: Ord](a: move T, b: move T) T {
    if (a.cmp(b) == .Greater) { return a; }
    return b;
}
```

A numeric literal that takes type `T` in a generic body must fit every type
that `T`'s constraints admit, which is checked at the declaration
(`constant-does-not-fit`, reported at the literal):

<!-- matrix:bounds -->
| Bound | Admitted families | Fit rule |
|---|---|---|
| `Integer` | signed unsigned | integer from 0 to 127 |
| `Float` | float | fits both `f16` and `bf16` (2.7) |
| `Number` | signed unsigned float complex | integer from 0 to 127; the real part for a complex type |
<!-- /matrix -->

So `let x: T = 1;` is valid under each of them, and `let x: T = 300;` under
`Integer`, `-1` under `Integer` or `Number` and `0.5` under `Number` are not.
Under `Integer` without `Float`, a floating-point literal is an error as at
an integer type, since every type admitted is one (`float-constant-to-integer`,
2.7).

A vector type `vec[T, N]` written with a type parameter `T` requires `T` to
be constrained by `Integer` or `Float`, or by an interface that includes one
of them, so that every admitted lane type is valid; otherwise the type is an
error at the declaration (`invalid-builtin-type-argument`).

A body that type-checks is valid for every type argument that satisfies the
constraints. Instantiation never produces new type errors, with three
exceptions, each reported at the uses, outside every generic body, whose
instances need it. First, a lane count given by a constant
parameter, such as `N` in `vec[T, N]`, is checked when the generic is
instantiated, and a count outside 2 to 64 is an error
(`invalid-builtin-type-argument`): with `fn outer[N: i64]() { _ =
zero[N](); }`, at `outer[70]()`. A count that no constant parameter
supplies, such as the `70` of `zero[70]()` written in a generic body, is
checked where it is written, as outside every generic body; so is a type
or a use, written in a generic body, that names no type parameter, for
the two limits that follow, whether or not the generic is ever used.
Second, a type that an instance needs and that is deeper than 64 or
larger than 4,096 (3.10) is an error (`type-too-deep`, `type-too-complex`).
Third, an instance whose type arguments are deeper than 32
(`instantiation-too-large`). Both are the limits of finite instantiation,
below.

### Finite instantiation

Each instance is compiled, so the instances a program needs must be
finitely many. This is checked on the instances themselves, for each
module.

A *use* is an instantiation written in a module outside every generic
body: a generic type written with arguments, or a call of a generic
function, method or associated function, or one named as a value, in a
signature, a body, a field, a variant payload, a module-level binding or
the type a distinct type names; a construct there that makes one of the
calls below is a use too, and so, as above, is one written in a generic
body that names no type parameter; a generic declaration's body here
includes its signature, its fields and its variants' payloads. The instances a module *needs* are
those its uses make, together with, for each instance, recursively, the
instances that its body, signature and fields make with its arguments
put in for its parameters, and those of the calls the language makes in
it:

- the `each`, `each_mut` or `each_move` that a `for` calls (6.5);
- the methods put in the method table of a conversion to `dyn I` (8.6),
  an argument pack's and printing's included: every method of `I` and of
  the interfaces `I` includes (8.1), called or not;
- a call through a constraint, written (`x.clone()`, `U.decode[D](mut d)`)
  or made by the language, which calls the method or associated function
  of the type actually bound to the parameter in that instance;
- the `drop` of a generic type that declares one (7.8): an instance of
  the type needs its `drop` with the same arguments, whether or not a
  value of it is destroyed, so the `drop` that destroying a value calls is
  always among the instances its type made.

The declarations are those of the module and of the modules it imports,
directly or through another. A type alias is transparent: an application
of an alias is the type it names with the arguments put in, so an
instance made through an alias is made, and reported, at the use that
applies it, like any other; an argument that the alias discards, as `T`
in `type Ignore[T] = i32;`, makes no instance. A generic body that no use
reaches makes no instance and is not checked here, so a generic that
refers to itself with a growing argument is valid while it is not used.

Two limits apply to each instance a module needs. An instance whose type
arguments are deeper than 32 (3.10) is an error
(`instantiation-too-large`). A type that an instance needs, its type
arguments and an instance of a generic type itself included, that is deeper than 64 or larger than 4,096 (3.10)
is an error (`type-too-deep`, `type-too-complex`). Each error is reported
at each use, outside every generic body, whose instances lead to the
instance beyond the limit. A use that leads to several instances beyond one limit
has that error once. There is no other rule of finite
instantiation: a module whose instances are finitely many and all within
the limits is valid.

The check terminates. The instances are found by a walk from the uses,
which stops on each path at the first instance beyond a limit. Within
the limits, a type has bounded depth and size and is built from the
finitely many declarations and built-in types of the module and its
imports, and a constant parameter holds only a constant written in the
program, so the instances within the limits are finitely many. Instances
without end always pass the depth limit, so they are always reported.

```c
struct Tree[T: Clone] { v: T; kids: List[Tree[T]]; }

pure fn Tree[T].clone(self) Tree[T] {
    return Tree[T]{ v = self.v.clone(), kids = seq.from[Tree[T]](self.kids) };   // valid
}

struct Graph[T: Clone] { nodes: List[T]; out_v: List[shared List[T]]; }

pure fn Graph[T].clone(self) Graph[T] {
    return Graph[T]{ nodes = seq.from[T](self.nodes), out_v = seq.from[shared List[T]](self.out_v) };   // valid
}
```

`Tree[i32].clone` needs `seq.from[Tree[i32]]`, whose `clone` through its
constraint calls `Tree[i32].clone` again: two instances. `Graph[str].clone`
needs `seq.from[str]` and `seq.from[shared List[str]]`, whose `clone`
copies a handle and calls no generic.

```c
fn nest[T](n: u32) {
    if (n > 0) { nest[List[T]](n - 1); }
}

pub fn main() {
    nest[i32](3);                    // error: instantiation-too-large
}
```

`nest[i32]` needs `nest[List[i32]]`, which needs `nest[List[List[i32]]]`,
and so on, whatever `n` is when the program runs: the instance whose
argument has depth 33 is reported at `nest[i32](3)`. Without `main`,
`nest` is valid. With `nest[(T, T)]`, the argument doubles in size at
each step, and the first error is `type-too-complex`, at depth 13.
Growth through a constraint is found the same way: a `Wrap[T].step` that
calls `run[Wrap[Wrap[T]]]`, where `run[U: Step]` calls `x.step(n)`, makes
instances without end from any use of `run[Wrap[i32]]`, and
`struct Chain[A] { next: ?Box[Chain[(A, A)]]; }` from any use of
`Chain[i32]`, where the size limit is met first. Polymorphic recursion, where a generic function calls
itself with a larger type, therefore has no valid use; a `Box[dyn I]`, an
enum or a collection serves instead.

The check is per module: a module is checked with its own uses and the
declarations it imports, and no step considers the whole program. The
instances of a program are those its modules need, so a program is valid
when each of its modules is. A module that declares a generic and does
not use it is not checked for that generic's instances; each module that
uses it is, at its own uses. How many instances a program has is not a
rule of the language; an implementation may limit it, as it limits other
resources, and reports a program beyond its limit from its back end
(`too-many-instances`, an implementation limit,
[diagnostics](../docs/diagnostics.md#implementation-limits)).

## 8.5 Predeclared interfaces

The table lists what each interface provides to generic code constrained by
it. Operators apply to the built-in types only (5.3, 5.4). In a generic
body they apply to a value of a type parameter only under `Number`,
`Integer` and `Float`, which admit only built-in types; under `Eq`, `Ord`
and `Hash` the methods are called: `a.eq(b)`, `a.cmp(b)`. An operator in a
generic body is the operator of the instantiated type: the operators
defined for a concrete type are those of chapter 5, so `%` under `Float`
is the floating-point `%` of [5.3](05-expressions.md#53-arithmetic), and
`a < b` for `T: Float` instantiated with `f64` is the IEEE 754 `<`, not
`cmp`.

A value of a type parameter constrained by `Integer` is of an integer type
for the rules that accept any integer type: it may be the amount of a shift
(5.3), and it converts with `as` to and from the integer and floating-point
types (5.6), as does a value of a type parameter constrained by `Float`, and
both convert to and from each other. In
`fn f[T: Integer](x: T, n: u32)`, `n << x`, `x as f64` and `n as T` are
valid; `x as char` and `true as T` are not (`invalid-conversion`).

| Interface | Satisfied by | Provides |
|---|---|---|
| `Plain` | plain types (structural, 3.1) | implicit copy; use in kernels; includes `Clone` and `Send`: a parameter constrained by `Plain` has `.clone()` and proves task-free data |
| `Send` | storable types whose reachable data contains no `Task` or `Scope` authority (11.2) | transfer across a worker boundary; automatic structural checking, not an opt-in promise |
| `Number` | integer, floating-point and `complex` types | `Plain` and `Eq` plus `== != + - * /` and literals |
| `Integer` | integer types | `Number` and `Ord` plus `< <= > >= % & \| ^ ~ << >>`, wrapping operators and the bit methods of 3.2, such as `count_ones` |
| `Float` | floating-point types | `Number` and `Ord` plus `< <= > >= %` and standard math functions |
| `Eq` | primitive types, `str`, unit-only enums, vector, matrix and complex types, and types with `pure fn eq(self, other: Self) bool` | `a.eq(b)` |
| `Ord` | integer and floating-point types, `char`, `str`, and `Eq` types with `pure fn cmp(self, other: Self) Ordering` | `a.cmp(b)` |
| `Hash` | integer types, `bool`, `char`, `str`, and types with `hermetic fn hash(self, h: mut Hasher)` | use as `Map` keys |
| `Clone` | types that are copied implicitly, plain and counted (3.1), and types with `pure fn clone(self) Self` | `.clone()`, which on a type that declares no `clone` copies the value |
| `Format` | primitive types, `str`, vector, matrix and complex types, and types with `fn format(self, f: mut Formatter)` | printing |
| `Len` | arrays, slices, ranges, `str`, and types with `pure fn len(self) i64`, such as `List`, `Map`, `Set` and `StringBuilder` | `x.len()`, the number of elements, values or bytes |
| `Contains[T]` | arrays and slices whose element type `T` has `==` (5.4), ranges of `T`, `str` (with `T` = `str`), and types with `pure fn contains(self, x: T) bool` | `x.contains(v)`, whether `v` occurs in `x`: an element of a collection, a value of a range, a substring of a `str` |
| `Cancel` | types with `fn cancelled() Self`, such as `IoError`, `runtime.Cancelled` and `Error` | the error of a cancelled `select` (11.5) |
| `Encode` | primitive types, `str`, and types with `fn encode[E: Encoder](self, e: mut E) void ! EncodeError` | serialization to any format (8.8) |
| `Decode` | primitive types, `str`, and types with `fn decode[D: Decoder](d: mut D) Self ! DecodeError` | deserialization from any format (8.8) |

`Ordering` is the predeclared enum
`enum Ordering: Eq, Ord, Hash, Format { Less; Equal; Greater; }`, whose
methods are predeclared. `Formatter` is the predeclared type through which
`format` writes (see [std 5.3](../docs/std.md#53-formatter)). `Hasher`,
which a hand-written `hash` takes, is not predeclared: it is declared in
`std/hash`, so a module that writes `hash` imports it
(`import "std/hash";`, then `hash.Hasher`). `Encoder`, `Decoder`,
`EncodeError` and `DecodeError`, which the methods of `Encode` and `Decode`
name, are predeclared with those interfaces: they are the declarations of
`std/encoding` ([std 9](../docs/std.md#9-encoding-and-json)), named
without an import. `AllocError` is the predeclared
error type of fallible allocation (5.10), with no fields. `Utf8Error` is the
predeclared error of `str.from_utf8`
([std 3](../docs/std.md#strings)),
`struct Utf8Error: Eq, Format { pub valid_up_to: i64; }`, whose methods
are predeclared, where `valid_up_to` is the length of the longest valid
prefix.

`Eq`, `Ord`, `Len`, `Clone` and `Contains[T]` are pure interfaces, and
`Hash` a hermetic one (see
[14.1](14-contracts.md#141-pure-and-hermetic-functions)): a type conforms
only through `pure` methods, or for `Hash` `pure` or `hermetic` ones, so
`x.eq(y)`, `x.cmp(y)`, `x.len()`, `x.clone()` and `x.contains(v)` through a
type parameter are valid in pure and hermetic code. An `eq`, `cmp`, `hash`,
`len`, `clone` or `contains` that is not so declared is an ordinary method,
called by name: the type does not conform. A type that is copied
implicitly conforms to `Clone` whatever it declares, so a `clone` that it
declares must be `pure fn clone(self) Self`; one with another signature, or
not `pure`, is an error at that method (`does-not-conform`). The built-in
`clone` is pure.

Floating-point types conform to `Eq` and `Ord`. The operators `==`, `<` and
the others keep their IEEE 754 meaning, so `NaN != NaN` and every comparison
with NaN is false. `cmp` is the IEEE 754 total order:
`-NaN < -inf < ... < -0.0 < +0.0 < ... < +inf < NaN`. So sorting and `max`
are well defined for every value, and `eq` agrees with `cmp` (`x.eq(y)` is
`x.cmp(y) == .Equal`) rather than with `==`. These are the laws that `Map`,
`Set`, sorting and deduplication rely on, and total-order equality of
floats is equality of their bits. The sign and payload of a NaN that an
operation makes are not specified, as in IEEE 754: `0.0 / 0.0` at run time
may be `-NaN` on one target and `NaN` on another, so where its place in the
order matters, fix the sign with `math.abs[T]` ([std 13.2](../docs/std.md#132-absolute-value-min-and-max)), which clears it. The `eq` and `cmp` of vectors (lane by
lane), matrices and complex numbers (both parts) compare element by element
with each element's own `eq` and `cmp`, so a float element is compared by
the total order wherever `eq` is used:

| Comparison | Defined on | Result | Float elements |
|---|---|---|---|
| `a == b`, `a != b` | built-in types (5.4) | `bool` | IEEE 754 `==` |
| `a .== b`, `a .!= b` | vectors (3.3) | mask `vec[bool, N]` | IEEE 754 `==`, per lane |
| `a < b`, `a <= b`, `a > b`, `a >= b` | built-in ordered types (5.4) | `bool` | IEEE 754: an unordered pair (a NaN) makes the comparison false |
| `a.eq(b)` | `Eq` types | `bool` | total order: a NaN equals itself, `-0.0` differs from `+0.0` |
| `a.cmp(b)` | `Ord` types | `Ordering` | total order: `-0.0` is `Less` than `+0.0`, a NaN is `Equal` to a NaN with the same bits |

A type gets no method through its parts: a tuple, an array, an optional,
a struct or an enum conforms to `Eq`, `Ord`, `Hash`, `Format`, `Encode`
and `Decode` only through methods declared for it, and the built-in
tuple, array and optional types have none. Every type in the `Clone` row
has a `clone` method, called as `v.clone()` on a concrete type as well as
through `T: Clone`. On a type that is copied implicitly and does not
declare `clone`, it copies the value (its bits, retaining its handles); a
declared `clone` replaces it everywhere, generic code included. The
built-in `clone` of a type is that copy only: it does not call the `clone`
that the type of one of its fields or elements declares.

A distinct type has only the methods declared for it (3.3). It conforms to
`Eq`, `Ord`, `Hash`, `Clone`, `Format`, `Encode` and `Decode` through those
methods, and to `Clone` also when it is copied implicitly; it is `Plain`
when its underlying type is, and it never satisfies `Number`, `Integer` or
`Float`.

`Number` includes `Plain` and `Eq`, and `Integer` and `Float` include `Number`
and `Ord` (8.1). So under any of the three a value of `T` is copied and has
`==`, `!=` and `eq`, and under `Integer` or `Float` it also has `< <= > >=`
and `cmp`:

```c
fn clamp[T: Integer](x: T, lo: T, hi: T) T {
    if (x < lo) { return lo; }
    return if (x > hi) hi else x;
}
```

Vector and matrix types do not satisfy `Number`, `Integer` or `Float`
(`constraint-not-satisfied`). Generic vector code takes the lane type and
the lane count as parameters:

```c
fn lerp[T: Float, N: i64](a: vec[T, N], b: vec[T, N], t: T) vec[T, N] {
    return a + (b - a) * t;
}
```

`Plain`, `Number`, `Integer` and `Float` cannot be implemented by user
types. User-defined types therefore cannot overload arithmetic operators. The
vector, matrix and complex types that numeric and GPU code needs are built into
the language instead (see [3.3](03-types.md#built-in-numeric-types)).

## 8.6 Dynamic dispatch

An interface type can be used as a value with dynamic dispatch:

| Type | Kind | Representation | Rules |
|---|---|---|---|
| `dyn I` | parameter-only (3.6) | data pointer + vtable pointer | a parameter; `mut dyn I` may call `mut self` methods |
| `Box[dyn I]` | owned (3.4) | owned heap object pointer + vtable pointer | can be stored; methods are called on `*b`, `mut self` ones when the box is mutable |
| `shared dyn I` | counted (3.5) | immutable object pointer + vtable pointer | can be stored and sent; only `self` methods can be called, on `*s` |

```c
fn draw_all(shapes: List[Box[dyn Shape]]) {
    for (s in shapes) { io.print("{}\n", (*s).area()); }
}

fn describe(s: dyn Shape) { ... }

fn show(circle: Circle) {
    describe(circle);                                       // passed in place; no allocation
    let b: Box[dyn Shape] = Box[Circle].new(circle);        // explicit heap allocation
    describe(*b);
}
```

A value converts to `dyn I` only as an argument for a `dyn I` parameter,
passed under 7.3 without a copy (an untyped constant first takes its
default type, 2.7), and a place to `mut dyn I` only as a
`mut` argument for such a parameter, which may then call `I`'s `mut self`
methods on it. There is no hidden boxing. `*b` of a `Box[dyn I]`, and `*s`
of a `shared dyn I`, is a place of type `dyn I`, the only way to the value
behind the handle (3.4, 3.5): `I`'s methods are called on it, `(*b).area()`,
and it may be given to a `dyn I` parameter; `*b` of a mutable box also as
a `mut` argument to a `mut dyn I` parameter, and as the receiver of a
`mut self` method. A `Box[T]` converts to `Box[dyn I]` when `T` conforms to `I`
(3.4). A `shared T` converts to `shared dyn I` where that type is
expected, sharing its object, and so does `share(v)` of a conforming
value; a value that is not a `shared T` does not convert to it
(`type-mismatch`): `share` is always written. `*s` of a `shared dyn I` may
be given to a `dyn I` read parameter, never as a `mut` argument
(`mut-of-immutable`).

A `dyn I` value itself conforms to `I` and to every interface that `I`
includes (8.1), through `I`'s methods; a `mut self` method is available only
through `mut dyn I`. So a `dyn I` parameter can be passed on to a parameter
of type `dyn J` for an interface `J` that `I` includes, and a `d: dyn Format`
can be passed on to an argument pack `..dyn Format`. In the same way a
`Box[dyn I]` converts to `Box[dyn J]`, and a `shared dyn I` to
`shared dyn J`. A `dyn I` conforms to no other interface, even one whose
methods match `I`'s: with `interface Twin` declaring the same methods as an
unrelated `interface Base`, a `dyn Base` does not convert to `dyn Twin`
(`type-mismatch`).

`shared dyn I` is the form for values such as handlers, codecs and loggers
that many tasks use at once. Because the object is immutable, only the
methods of `I` with a `self` receiver can be called on `*s`; calling a
`mut self` method is a compile-time error (`mut-of-immutable`).

```c
let log: shared dyn Logger = share(JsonLogger{ level = .Info });
spawn (s) serve(conn, log);                // copies the handle
```

### Dyn-compatibility

An interface can be used as `dyn I`, `Box[dyn I]` or `shared dyn I` only if
every function in it has a receiver other than `move self`, has no type or
constant parameters of its own, and uses `Self` only as the receiver
(`not-dyn-compatible`). For
example, `Shape` above is dyn-compatible; `Eq` and `Decode` are not.

## 8.7 Compilation model

This section is informative.

- Callers of a generic function need only its signature, which is in the
  check interface (10.3), for type-checking. Its body is in the
  instantiation interface, so changing it never requires type-checking
  callers again. The checks that 8.4 makes on instances, of lane counts,
  of the depth of type arguments and of the depth and size of types, run
  when the instances are made.
- A specialized body is checked and compiled as the concrete function for
  its key. Changing the set of specialization keys changes which instances
  callers reference. Editing a specialized body changes its code.
- Generic bodies are checked once, moves and overlapping arguments
  included; an instance is only compiled. The instances a module needs
  (8.4) follow from its own uses and the declarations of the modules it
  imports, so they are checked for each module with those.
- Each instantiation is compiled once, keyed by the instantiation hash of
  the generic body and the hashes of the definitions of its type arguments,
  and cached across the whole build. The linker removes duplicate
  instantiations. The key holds no other body, not even those of the
  generics the body instantiates in turn: which instances an instance calls
  follows from its own body and arguments, and it calls them through their
  signatures, as a non-generic function calls another (10.4), so editing a
  generic body compiles only its own instances again, however many
  generics instantiate it. An optimizing build that inlines one instance
  into another keys that code separately.
- The instantiation hash of a body covers its source (tokens, file and start
  position) and, for each name it uses (10.3), the declaration the name
  resolves to and that declaration's check-interface hash. So moving a
  generic, or changing the signature of a function its body calls,
  compiles its instances again.
- The definition of a type is its declaration: type parameters, fields with
  their types, defaults and attributes, listings, and which methods it has,
  with their signatures. It never includes a method body: code that
  destroys a value calls its `drop`. The code of a non-generic function
  depends on less: the layouts of the types it uses and the types of the
  fields it reads.
- Kernel functions with closure parameters are specialized the same way,
  keyed by the closures passed to them (see
  [12.2](12-kernels.md#closures-in-kernel-code)).
- Implementations may share one compiled body among instantiations that have
  identical layout and behavior (for example, all `Box[T]`), passing method
  tables as hidden arguments. This does not change program behavior.

## 8.8 Encoding and decoding

`Encode` and `Decode` connect types to data formats such as JSON. A format
implements the `Encoder` and `Decoder` interfaces of `std/encoding` once,
and any type that conforms to `Encode` and `Decode` can be written and read
in it:

```c
interface Encode {
    fn encode[E: Encoder](self, e: mut E) void ! EncodeError;
}
interface Decode {
    fn decode[D: Decoder](d: mut D) Self ! DecodeError;
}
```

The value type and format type remain concrete through generic calls. A
codec is universal over its own encoder or decoder parameter; a method
accepting only one format, a `dyn` format, or stricter own bounds does not
satisfy the requirement. `Encode` and `Decode` are not dyn-compatible,
since their methods have own type parameters (8.6).

`Encoder` and `Decoder` describe a small, format-independent *data model*.
Ordinary codec dispatch uses their concrete implementing types as the
explicit own arguments.

Whole dynamic values are passed to a required generic format operation:
`Encoder.value[V: Model](mut self, value: V) void ! EncodeError` and
`Decoder.value[V: ModelBuilder](mut self) V ! DecodeError`.
Neither interface is dyn-compatible. Std names only the structural constraints,
not a concrete document type. There is no support negotiation or fallback.

Model has `model_kind(self) Kind` and
`visit[W: ModelVisitor](self, writer: mut W) void ! EncodeError`.
The visit selects the value's variant and lends its payload to the concrete
visitor. ModelVisitor receives scalars through `model_none`, `model_bool`,
`model_number`, `model_string` and `model_bytes`; its generic `model_seq[V: Model]`
receives `[]V`, and `model_map[V: Model]` receives `encoding.Object[V]`.
The visitor owns child traversal and format state. Objects have unique member
names. The format specifies any member order guarantees. A visitor error
propagates immediately without more processing.
The model does not allocate an intermediate document or drive child recursion.

ModelBuilder provides associated constructors `model_null`, `model_from_bool`,
`model_from_number`, `model_from_string`, `model_from_bytes`, `model_from_seq`
and `model_from_map`. All return Self; counted and owned payloads are consumed.
Formats own parsing and choose when to construct each value. Event operations
remain available for typed record, sequence, map and variant codecs.
Individual map events retain duplicate-name checks. Whole-value processing obeys
the same outer context, null-omission, key restrictions and format depth limits.

The data model is:

| Data model | BunnyHopper types | JSON |
|---|---|---|
| null | `null` of `?T` | `null` |
| bool | `bool` | `true`, `false` |
| integer | integer types | number |
| float | `f16`, `bf16`, `f32`, `f64` | number |
| number | a number of any size, an `i64` or its decimal text (`encoding.Number`), such as `json.Value`'s | number |
| string | `str`, `char` | string |
| bytes | `List[u8]` fields marked `@bytes` | base64 string |
| sequence | `[N]T`, `List[T]` | array |
| map | `Map[K, V]` with string or integer keys | object |
| record | structs | object |
| variant | enums | string, or object (see below) |

Tuples have no codec: a type that holds one has a hand-written codec, or
holds a struct instead.

A codec passes its `e: mut E` or `d: mut D` on to the codecs of its fields,
elements and payloads without erasing the format: `field.encode[E](mut e)`
and `T.decode[D](mut d)`. Code that accepts any encodable or decodable
value takes a value type parameter too. Runtime variants of a concrete
enum do not change either concrete type or select an erased codec path.
The `Encoder` and `Decoder` methods, the error types and the JSON format are
described in the standard library documentation
([std 9](../docs/std.md#9-encoding-and-json)).

### Written codecs

This section is informative. The compiler generates no codec (8.3). The
generator `tools/derive` writes `encode` and `decode` methods as ordinary
source for the types that list `Encode` and `Decode`, reading the
attributes of [4.7](04-declarations.md#47-attributes), which have no other
effect on compilation. The methods it writes:

- encode a struct as a record, its fields in declaration order, each under
  its name or the name given by `@key("name")`; fields marked `@skip` are
  not encoded, and private fields are encoded like public ones;
- encode a unit variant of an enum as its name, and a variant with a
  payload as a variant whose content is the payload record; with
  `@tag("t")` on the enum, a format that supports it writes the variant
  name as a field `t` of the record instead (in JSON,
  `{"t": "Circle", "r": 1.0}` rather than `{"Circle": {"r": 1.0}}`), and a
  unit variant as a record with only that field;
- encode a distinct type as its underlying type, and `shared T` and
  `Box[T]` as the value they hold;
- decode a record's fields in any order: a missing field takes its default
  (see [4.4](04-declarations.md#field-defaults)) if it has one, `null` if
  its type is optional, and is otherwise an error; a `@skip` field always
  takes its default, and a field that appears twice is an error;
- treat a value outside the range of its integer type, a float for an
  integer field, an unknown variant name and an array of the wrong length
  for an `[N]T` as decoding errors. Decoding never traps on bad
  input, and a decoded value owns its data: nothing in it refers to the
  input;
- pass the encoder and decoder a static description of the type: its name,
  its fields' or variants' names after `@key`, their `@alias` names,
  documentation comments, whether each is optional, has a default or is
  marked `@positional`, and the `@tag` field name. `pkg/cli`, for example,
  uses it to generate `--help` output.

The generator rejects a type whose encoded names are not distinct (its
fields' names after `@key`, their `@alias` names and the `@tag` field name,
among the fields of one struct or one variant's payload; its variants'
names and aliases), and a type with a field that has no codec, such as a
`shared fn`, a raw pointer or an untagged union. Writing the
methods by hand is always allowed, for example to encode a timestamp as a
string.
