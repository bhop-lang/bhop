# 4. Declarations

## 4.1 Bindings

```c
let x = 10;              // immutable binding, i64
let y: f32 = 1.5;        // with explicit type
var count: i32 = 0;      // mutable binding
var buf: [256]u8;        // must be assigned before it is read
const N: i64 = 64;       // compile-time constant
const K = 1024;          // untyped constant: typed at each use, like a literal
let (q, r) = div_rem(17, 5);   // one binding per tuple element (3.3)
```

- `let` introduces an immutable binding. The bound value cannot be modified
  through it: it cannot be assigned, given as a `mut` argument or used as the
  receiver of a `mut self` method.
- `var` introduces a mutable binding.
- `const` introduces a named compile-time constant, local or module-level.
  Its initializer must be a constant expression (see
  [5.9](05-expressions.md#59-constant-expressions)). A constant is never an
  error union: a `const` whose type is or names one, such as
  `const R: u8 ! E = 5;`, is an error (`const-error-union`). A `const` without a type
  is normally an untyped constant: it takes its type at each use, like a literal (see
  [2.7](02-lexical.md#untyped-constants)). When the initializer of an
  untyped `const` is not a constant expression, as in `const E = fn() => 3;`,
  the `const` has no type, and only `non-constant-initializer` is reported.

The type of a local binding may be left out. It is then the type of its
initializer, fixed at the declaration. An untyped constant there takes its
default type at once, `i64` or `f64` (see
[2.7](02-lexical.md#untyped-constants)), and the type arguments of a generic
call can come from its arguments (see
[8.2](08-generics.md#82-generic-declarations)). No later use of the binding
changes its type:

```c
let n = 10;                       // i64, whatever n is later used as
var names = List[str].new();      // the type argument is written
let t: u8 = 10;                   // a written type gives the constant its type
```

An initializer whose type is not known without an expected type, such as
`.new()`, `.Red` or `null`, needs a written type (5.8).

A local binding cannot have a parameter-only type (see
[3.6](03-types.md#36-parameter-only-types)), written or taken from its
initializer (`parameter-only-type`): `let s = xs[1..];` is an error. A slice
or view is written as the argument that receives it, `sum(xs[1..])`.

### Package definition constants

`@define("KEY")` or `@define("KEY", "fallback")` as the entire initializer
of a module-level `const` produces a `str` constant. Arguments must be string
literals. A decoded key is case-sensitive and matches `[A-Za-z_][A-Za-z0-9_]*`.
Invalid placement, arguments or keys are `invalid-define`. Only selected
declarations look up the key in their own package's explicit build inputs
([toolchain](../docs/toolchain.md#1-packages-and-bhopmanifest)). An absent key
uses the fallback or reports `missing-define`. An empty value is present.
No process environment is consulted and values are not interpreted as code.

### Embedded input constants

A module-level `const` may use one of two reserved file embedding operations as its
entire initializer. These are not calls, decorators, or general constant expressions:

```c
pub const NOTICE = @embed_str("data/NOTICE.txt");
const TZDB = @embed_bytes("data/tzdb.bin");
const SAME_DATA = TZDB;
```

`@embed_str` establishes the fixed type `str`; the input must be valid UTF-8.
`@embed_bytes` establishes `[N]u8`, where `N` is the exact input length, including
`[0]u8` for an empty file. Unlike ordinary unannotated constants, these constants
retain their fixed type at every use, through imports and through aliases such as
`SAME_DATA`. An annotation must match that type exactly, after ordinary type-alias
resolution; it cannot resize the array or request an implicit conversion
(`type-mismatch`). This exact annotation rule also applies to a `const` initialized
by a direct name or qualified-name alias of an embedded constant, recursively through
such aliases; parentheses around the name do not change this rule. It does not prohibit ordinary conversions at other value uses, such as
initializing a local `let`, or explicit expressions using the constant. Ordinary
operations on these values obey their fixed types.

Each embedding operation takes exactly one ordinary quoted string literal path. Raw strings,
byte strings, concatenations, computed paths, and additional arguments are not
accepted. An embedding operation anywhere except the entire initializer of a
module-level `const`, including inside parentheses or a local `const`, is
`invalid-embed`. Unknown `@` initializer operations are also `invalid-embed`.

The path is interpreted relative to the directory containing the declaring source
file, never the compiler's working directory. Absolute paths and any `..` path
component are rejected (`invalid-embed`). After resolving symlinks, the resource
must remain within the resolved declaring source directory; prefix matching must
respect directory boundaries. The resource must be a readable regular file.
Missing, unreadable, or non-regular resources are `embed-read`, at the operation.
A symlink escaping the directory is `invalid-embed`. No environment expansion,
globbing, URL access, or implicit network access occurs. Invalid UTF-8 is
`embed-utf8`, with the offending resource byte offset in the message.

The compiler uses one byte snapshot for validation, dependency hashing, and
emission. It preserves every byte: no newline normalization, BOM removal, added
NUL, or interpolation. The resource is a compilation dependency even when its
contents came from a cached interface. Content changes, deletion, and changes to
selection or the resolved resource invalidate affected cached results before reuse.
An inactive declaration selected out by `@when` does not read its resource.

The executable needs no sidecar resource. Embedded byte constants have static
read-only backing storage. Passing `TZDB` or `TZDB[..]` to a read-only slice
parameter borrows that storage without a resource-sized temporary. In contrast,
`var bytes = TZDB` creates an independent mutable array value: mutations cannot
change `TZDB` or another copy. Ordinary array storage limits apply to value copies;
compiler size calculations are checked and limits are diagnosed, never truncated.
Cross-module storage deduplication is an optimization, not a requirement.

### Scopes and shadowing

A local name is visible from the end of its declaration to the end of the
enclosing block, so its own initializer still sees an enclosing binding of
the name: in `let y = y + 1;` the right side reads the outer `y`. `for` loop variables, the bindings of `if let`, `match`
and `select` arms, and the parameters of a function literal or a block
argument are visible in their body or arm. A function's parameters belong to the outermost block of its body, so
`fn f(x: i32) { let x = 2; }` declares `x` twice in one block, an error; an
inner block may shadow a parameter.

A name declared in an inner scope may *shadow* a local of an enclosing one: an
inner block, loop, arm, function literal or block argument may declare a name that an outer local
already has, and the outer local is hidden until the inner scope ends. Two
locals of the same block cannot have the same name, so `let x = 1;
let x = x + 1;` is an error. A local may shadow a module-level declaration,
but not a name brought in by an `import`, so `io.print` always means the
imported module.

A module-level declaration may take the name of a predeclared function, type
or interface, such as `panic`, `take`, `Error` or `Plain`. It hides the
predeclared one in that module only, so a new predeclared name never breaks
an existing program. The predeclared names include C's scalar types and
`c_void` ([13.2](13-c-interop.md#132-type-correspondence)), so a module
that declares its own `c_int` keeps it. No module-level declaration may take the name of a
built-in type (`duplicate-declaration`): the primitive types of
[3.2](03-types.md#32-primitive-types), `str`, `cstr`, `vec`, `mat`,
`complex`, and the vector, matrix and complex aliases such as `f32x4`,
`f32x4x4` and `c64`.

Every predeclared name, including the built-in types, can also be written
`builtin.<name>`, which reaches it even where a declaration hides it:
`builtin.Error`, `builtin.panic`, `builtin.i32`. `builtin` is not a keyword,
but no declaration, module-level or local, and no import may take that name
(`duplicate-declaration`).

```c
struct Error { code: i32; }          // hides the predeclared Error here
fn take(a: i32) i32 { return a; }   // hides the predeclared take here
type f32x4 = [4]f32;                 // error: duplicate-declaration

fn check(n: builtin.i32) void ! builtin.Error {   // the predeclared Error
    if (n < 0) { builtin.panic("negative"); }
}
```

### Initialization

A local `var` may be declared without an initializer. It must then be
*definitely assigned* before it is read: on every path from the declaration to
a read, the variable must have been assigned. The compiler checks this within
the function, using the same flow analysis as moves (see
[7.2](07-memory.md#72-moves)). It counts whole variables only: assigning a
field or element of a `var` that may be unassigned (`var p: Point; p.x = 1;`)
is an error, as a read is. The error is reported once for each variable, at
the first such use; later uses of it are not reported again. `a.len()` of an
array does not read it, since its length is its type's, also when the array
is a field or element of a variable (`s.arr.len()`, `b[0].len()`), as long
as every step from the variable to the array is a field, a tuple element or
an element of an array. An element of a `List`, a slice or any other
sequence is not exempt: `xs[0].len()` reads `xs`, whose length bounds the
index. Only the array is exempt: an index on the way to it is still
evaluated, so it is a read (`b[i].len()` reads `i`).
A `while (true)` loop with no `break` out of it does not complete, as in
[6.7](06-statements.md#67-return).

```c
var total: i64;
if (n > 0) { total = sum(xs); } else { total = 0; }
use(total);                         // ok: assigned on both paths

var buf: [4096]u8;
read(mut buf);                      // error: buf may be unassigned
var buf2 = [4096]u8{};              // explicitly zeroed
```

A `let` must always have an initializer. Reading an uninitialized value is
impossible.

Some types have a *zero value*:

- numbers are `0`, complex numbers `0 + 0i`, `bool` is `false`, `char` is
  `'\0'`, `str` is `""`, `void` is its one value, and every optional
  type, including `?*T` and `?shared T`, is `null`;
- arrays, vectors, matrices, tuples and structs have one if every element or
  field does, and it is the zero value of each (field defaults are not used);
- a C-style enum has one if it has a variant with the value 0;
- a distinct type has one if its underlying type does, and it is that type's
  zero value;
- an untagged union is all zero bits;
- a standard library type has one where
  [std 3](../docs/std.md#zero-values) lists it, and no other does: such as
  `List[T]`, `Map[K, V]` and `StringBuilder`, whose zero values are empty.

Other types have none: `never`, non-optional raw pointers, `cstr`, `extern
fn`, the `shared` types, `Box[T]`, enums that are not C-style (also those
whose variants are all unit variants), C-style enums without a 0 variant,
distinct types whose underlying type has none, and parameter-only types.
Only the types listed above have a zero value.

The zero value is used by an empty array literal `[N]T{}` or `[N]{}` (see
[5.8](05-expressions.md#58-literals-of-composite-types)), by module-level
variables without initializers (see 4.6), and by `take` (see
[7.2](07-memory.md#moving-out-of-places)). Each needs a type with a zero
value (`no-zero-value`), except an array of length 0. A field without a
default left out of a struct literal is an error of its own
(`missing-field`), never filled with a zero value.

```c
enum Level: u8 { Low = 1; High; }

fn zeros() {
    let a = [4]Level{};             // error: no-zero-value
    let e = [0]Level{};             // ok: no element
}
```

## 4.2 Functions

```c
fn add(a: i32, b: i32) i32 {
    return a + b;
}

fn log(msg: str) {               // returns void
    io.print("{}\n", msg);
}
```

The return type follows the parameter list. A function with no return type
returns `void`.

A *call* is any of the forms that call a function: a named function
called by name, `f(args)`; a method called on a receiver, `e.m(args)`; an
associated function or a method called through its type, `T.f(args)` and
`T.m(e, args)`, a type parameter's included (8.1); a function value called,
a parameter, a local, or a field of a function type, `g(args)` and
`e.f(args)`; a block parameter called (5.15); and each of these with a
block argument. Wherever a rule speaks of a call, such as the operand of
`try` (9.3), an expression statement (6.9) or the operand of `spawn`
(11.2), it means each of these forms unless it names fewer.

**Every function signature is fully explicit.** Parameter types and the return
type are always written out. There is no return type inference. This is
required so that module interfaces can be extracted without examining function
bodies (see [10.3](10-modules.md#103-module-interfaces)).

A function returns a value. Its result type cannot be parameter-only
(`parameter-only-type`, 3.6), so no function returns access to something it
was given (see [7.6](07-memory.md#76-results)).

### Parameter passing modes

Each parameter has a passing mode, written before its type:

<!-- matrix:modes -->
| Mode | Syntax | Meaning | At the call site |
|---|---|---|---|
| read | `x: T` | the callee sees the argument's value as it was at the call | `f(v)` |
| mut | `x: mut T` | the callee's changes are the argument's new value when the call returns | `f(mut v)` |
| move | `x: move T` | the callee owns the value | `f(move v)` to transfer a place; `f(v)` for a copy or a fresh value (7.2) |
<!-- /matrix -->

These are meanings. How each argument is passed is fixed by
[7.3](07-memory.md#73-parameters-and-arguments): a place given to a read or
`mut` parameter is passed by reference and never copied, and arguments of
one call that overlap are copied if their value is plain and otherwise an
error (`overlapping-arguments`, see [7.3](07-memory.md#overlap)).

A read parameter is immutable in the callee. A `mut` parameter is mutable,
and its argument must be a mutable place (see
[7.3](07-memory.md#places)), such as a `var`, a `mut` or `move` parameter,
or a field or element of one; a `let` binding or a read parameter there is
`mut-of-immutable`, and so is an argument that is not a place at all, such
as `f(mut 3)` or `f(mut g())`. A `move` parameter is a mutable binding in the
callee, which owns the value: `fn f(xs: move List[i32]) { xs.push(1); }` is
valid.

A parameter of a parameter-only type (3.6) takes the read mode, except that
a `dyn I` parameter may be `mut`, `d: mut dyn I`, which lets the callee call
the `mut self` methods of the value it is given. Any other `mut` or `move`
on a parameter-only type, such as `s: mut []u8`, `f: move fn()` or
`d: move dyn I`, is `parameter-only-type`. A slice is never rebound: the
callee narrows it by passing a slice of it on, `sum(xs[1..])`.

An argument is also written `mut e` when the parameter's type grants
mutable access, such as `buf: []mut u8` or `g: [rank 2]mut f32`: `read(mut buf)`.
Its argument is then a mutable place, or a slice or view of a mutable
place or of such a parameter, written with the marker, `mut a[i..j]` (see
[5.7](05-expressions.md#57-indexing-and-slicing)), or a parameter of the
enclosing function whose type grants mutable access, which is passed on.
The marker is required for these parameters and for `mut` parameters, and
is an error on any other argument (`unexpected-mut-marker`); an argument
with a missing or an unexpected marker is still checked against its parameter's type as its expected
type, so `take(mut .Red)` for `fn take(c: Color)` and `ho(mut null)` for
`fn ho(x: ?i32)` have only that error.

Requiring `mut` at the call site makes every place where a callee may modify a
caller's variable visible when reading the caller. The marker is not written for
method receivers (see 4.3).

A parameter of a block type `do(...)` (see
[5.15](05-expressions.md#515-block-arguments)) must be the last parameter,
so a function has at most one, and none together with an argument pack;
either is `block-parameter-not-last`, reported at the block parameter. A call gives it a block written after the
call, `m.with(k) do (v) { ... };`, or passes on a block parameter of the
enclosing function by naming it as the last argument.

### Argument packs

The last parameter of a function may be an *argument pack*, written
`name: ..dyn I` for an interface `I`:

```c
pub fn print(fmt: str, args: ..dyn Format) { ... }

io.print("{} of {}\n", done, total);
io.print("done\n");
```

A call passes any number of trailing arguments, each of a type that conforms
to `I`. The compiler places them in a `[]dyn I` slice on the caller's stack,
which the callee receives as `args`. A pack never allocates, and is
parameter-only like any slice.

A function passes its own pack on with a *spread* argument `..e`, written as
the last argument, where `e` is a `[]dyn I` and the parameter is a pack
`..dyn I`, or a pack of an interface that `I` includes (8.1). The callee
receives the same elements, and no further arguments are added to them:

```c
fn log(level: u8, text: str, args: ..dyn Format) {
    if (level >= MIN_LEVEL) { io.print(text, ..args); }
}
```

A spread fills the pack by itself: it is the only argument after those for
the parameters before the pack. A spread anywhere else is an error
(`invalid-spread`): before another argument, after other arguments of the
pack (`io.print(text, 1, ..args)`), or in a call to a function whose last
parameter is not a pack.

Argument packs are the only form of variable-length argument list. They are
not C-variadic; see [chapter 13](13-c-interop.md) for calling variadic C
functions.

## 4.3 Methods

A method is a function declared with a type name prefix. It must be declared in
the same module as the type.

```c
struct Counter { n: u64; }

fn Counter.get(self) u64 { return self.n; }            // read receiver
fn Counter.inc(mut self) { self.n += 1; }              // mutable receiver
fn Counter.finish(move self) u64 { return self.n; }    // consuming receiver
fn Counter.new() Counter { return Counter{ n = 0 }; }  // no receiver: associated function
```

Calls use `.`: `c.inc()`, `Counter.new()`. The receiver is an argument
like any other (7.3). When it is `mut self`, it must be a mutable place, as
the argument of a `mut` parameter must (4.2), but no call-site marker is
written. A value that is not a place, such as the
result of a call or a struct literal, or a field or element of one, may
also be the receiver of a `mut self` method in the same statement, so such
methods can be chained: `Builder.new().add(x).finish()`, `C{ n = 3 }.inc()`,
`make_pair().left.inc()`. Assigning to a call result is an error (6.2).

A `self` receiver is immutable in the body, like a read parameter, and a
`mut self` or `move self` receiver is mutable (4.2).

`self` names the receiver, so it exists only in a method that declares one,
and in the function literals written in it. `self` in a free function, in
an associated function, which has no receiver, or outside every function
is an error (`self-outside-method`), as is a `self` parameter of a free
function, an `extern fn` (13.4) included. `Self` names the type that a method or
associated function belongs to, with the type parameters of its prefix, in
the signature and the body: in
`fn Pair[A, B].swap(self) Self`, `Self` is `Pair[A, B]`. In an interface
it names the conforming type (8.1). `Self` anywhere else, such as in a free
function or in a type declaration, is an error (`self-outside-method`).

A method can also be called through its type, with the receiver as the first
argument: `Counter.get(c)`, `Counter.inc(mut c)`. The receiver is then passed
in the mode of its `self`, with `mut` written for `mut self` as for a `mut`
parameter. This is how a method is passed as a function value:
`sort.sort_by[Counter](mut xs, Counter.cmp)`. A function reached through a
type parameter, `U.mk` for a constraint's associated function or method
(8.1), is the exception: it is
called and never named as values (`must-be-called`). An associated
function is called only through its type; `c.new()` is an error
(`unknown-member`), and so is `T.f(args)` for a type `T` that has no
associated function or method `f`. A call of an associated function through
a value has no type. Its receiver and every supplied value argument are
still checked, but the arguments have no expected parameter types from the
associated function. A function literal there therefore has no expected
function type.

Methods may be declared for any struct, enum, union or distinct type declared
in the same module. The type is named by its own declaration's name, never
through an alias, even of a type of the same module (`foreign-method`). A type
has at most one method family of each name (8.2), and no method or associated
function with the name of one of its fields or variants (`duplicate-declaration`,
reported at the method), so `E.V(x)` and `.V(x)` always name one thing.

So `e.f(args)` names either a method or a field. When `f` is a field of a
function type, the call calls the function the field holds, as
`b.on_click(1)` does for `struct Button { on_click: shared fn(i32); }`.

Methods of a generic type are declared with the type's parameters:
`fn List[T].push(mut self, v: move T)`. A constant parameter is written with
its type, `fn Buf[N: i64].cap(self) i64`. A prefix with another number of
parameters than the type has is `type-argument-count`. A constant parameter
written without its type or with another type (`fn Buf[N].cap` or
`fn Buf[N: u32].cap` for `struct Buf[N: i64]`), or a constant parameter
where the type has a type parameter (`fn Pair[A, N: i64].first` for
`struct Pair[A, B]`), is `type-mismatch`. The constraints the type
declares on its parameters hold in every method without being written again.
A method cannot add constraints of its own to them: a prefix that writes a
constraint, as in `fn List[T: Eq].contains(self, x: T) bool`, is an error
(`constrained-method`). An operation that needs more of a type's parameters
than the type requires is a generic free function of the type's module,
`fn contains[T: Eq](xs: List[T], x: T) bool`, or the type declares the
constraint on its own parameter.

A method may have type parameters of its own, written after its name, and
its type arguments can be written or inferred at a call (8.2). They may carry
constraints, `fn List[T].index_of[U: Eq](self, ...)`: `constrained-method`
is only about constraints written on the type's parameters in the prefix.

```c
fn List[T].map[U](self, f: fn(T) U) List[U] { ... }

fn lengths(names: List[str]) List[i64] {
    return names.map[i64](fn(s) => s.len());
}
```

Generic methods are compiled per instantiation like generic functions. An
interface method has no type parameters of its own (8.1), so a generic
method never satisfies one.

The rule that methods live in the type's module is what makes interface
conformance a local check (see [8.3](08-generics.md#83-conformance)).

## 4.4 Type declarations

Informally (the exact grammar is in [Appendix A](A-grammar.md#a2-modules-and-declarations)):

```
struct Name[TypeParams]?(: Interfaces)? { field: Type; ... }
enum   Name[TypeParams]?(: IntType (, Interfaces)? | : Interfaces)? { Variant ...; ... }
union  Name { field: Type; ... }
type   Name[TypeParams]? = Type;
type   Name[TypeParams]? = distinct Type;
interface Name[TypeParams]? (: Interfaces)? { fn ...; ... }
```

Declarations at module scope may appear in any order and may refer to each
other. A type *contains* `U` by value when it is `U`, or when one of its
fields, a variant's payload field or value, an element of an array or
tuple, or the `T` of an optional `?T` contains `U` by value; a `Box`, a
`List`, a `shared T` or any other indirection does not.

An enum may contain itself. A payload field of an enum `E`, or a value
variant's value, whose type contains `E` by value is *indirect*: it is
stored on the heap, and the variant holds a pointer to it. Nothing else
about it differs: it is written, built, read, matched, moved and assigned
like any other field, and it is destroyed with its enum.

```c
enum Expr {
    Num(i64);
    Neg(Expr);                             // indirect
    Add { l: Expr; r: Expr; }              // l and r are indirect
    Call { name: str; args: List[Expr]; }  // a List already is an indirection
}

fn eval(e: Expr) i64 {
    return match (e) {
        Num(n) => n,
        Neg(x) => -eval(x),
        Add(a) => eval(a.l) + eval(a.r),
        Call(c) => c.args.len() as i64,
    };
}

let e = Expr.Add{ l = .Num(1), r = .Neg(.Num(2)) };   // allocates three nodes
```

Building a value of an indirect field allocates it, as `Box.new` does,
so an enum with an indirect field is owned (3.1), and a `clone` method
written for it copies the whole tree.
For a generic enum, which fields are indirect is decided for each
instance: in `struct S { o: Opt[S]; }`, the `Some(T)` of `Opt[S]` is
indirect, and that of `Opt[i32]` is not. Destroying a value destroys its indirect
fields as [7.8](07-memory.md#counted-objects) destroys a chain of counted
objects, in the same order and without overflowing the stack at any depth.

A struct cannot contain itself by value, except through an indirect field
of an enum (`recursive-struct`). Other recursion goes through a `Box`, a
`List` or another collection. A graph whose nodes refer to each other is
written with integer handles into a collection that owns the nodes.

The fields of a struct or union, and the variants of an enum, have distinct
names (`duplicate-declaration`). A name used as a type must name one: a type
declaration, a type parameter, a predeclared or built-in type, or a type of
an imported module; any other name, such as a function or a constant, is an
error (`not-a-type`).

### Field defaults

```c
struct Config {
    threads: u32 = 4;
    verbose: bool = false;
    name: str;
}
let c = Config{ name = "x" };   // threads = 4, verbose = false
```

A field default is a constant expression (see
[5.9](05-expressions.md#59-constant-expressions)), or a call whose arguments
are constant expressions, such as `List[str].new()` or `.new()` (see
[5.8](05-expressions.md#58-literals-of-composite-types)). The function called is
named: a function, or an associated function or method reached through a
type. A call of any other expression, such as `(fn() => 3)()`, is not a
field default (`non-constant-initializer`). A call is evaluated each
time the default is used. A struct literal must provide every field that has
no default, and each field at most once (`duplicate-field`, at the second).
A field of a union has no default (3.9).

## 4.5 Visibility

Declarations are private to their module unless marked `pub`. Struct fields
are private unless marked `pub`:

```c
pub struct Point { pub x: f32; pub y: f32; hidden: u32; }
```

A struct with private fields can be constructed only inside its module.

A `pub` declaration may name private types: a `pub` function may take or
return a value of a private type, and a `pub` struct may have a `pub` field
of one. An importer can then hold, pass and return such values, and use
their `pub` fields and methods, but cannot name the type, so it cannot
write it in a declaration or construct it.

The payload fields of an enum's variants take no `pub`: they are visible
wherever the enum is. Writing `pub` on a payload field is an error
(`pub-on-payload-field`), in a `pub` enum and a private one alike. An importer of a `pub` enum may construct its variants
and read their fields, and the fields, with their types and defaults, are
part of the enum's check interface (10.3).

## 4.6 Module-level variables

```c
let VERSION: str = "1.0";                // immutable, constant initializer
once let TABLE: shared Crc = share(Crc.build());   // computed on first use
var counter: u64 = 0;                    // mutable: plain only, accessed in unsafe
task_local var scratch: [4096]u8;        // one per task, plain only
```

- A module-level `let` must have an explicit type and a constant initializer.
  There are no static constructors and no initialization order problems. A
  module-level `let` is not a named constant, and cannot appear in the
  initializer of a `const` (see 5.9).
- A `once let` is computed when it is first read, rather than when the
  program starts. Its initializer may be any expression. Its type must be
  written (`module-let-needs-type`), and must be plain or counted (3.1): a
  plain type, `str`, `shared T`, `shared dyn I`, `shared fn`, or a tuple,
  optional, array, struct or enum built only of them, such as `(str, i64)`
  or `?shared Table`. An owned type is an error (`once-let-type`), such as
  `List[i64]` or `Box[T]`, whose `drop` would have to run at exit. If several tasks read it at once, one runs the initializer and
  the others wait for it. A panic in the initializer terminates the process (9.10). A read while the
  initializer runs panics with `once-cycle` instead of deadlocking when it
  is in the task running the initializer, directly or through other `once
  let`s, or in a task nested in that task through scopes entered by the
  initializer (which the initializer would wait for); a read in any other
  task waits, also in a task that the reading task spawned before it began
  the initializer. Nothing runs at startup or at import, so the order of
  initialization is the order of first use. Pure and hermetic code may read
  a `once let` only when its initializer is hermetic code, checked at the
  declaration by the rules of
  [14.1](14-contracts.md#141-pure-and-hermetic-functions); the initializer has
  no parameters, so it changes nothing outside itself. Whether such code may read it is part of
  its check interface (10.3), so an importer is checked without its
  initializer.
- A module-level `var` must be of a plain type (`module-var-not-plain`;
  one of another type gets that error only, and none about its
  initializer or zero value), and every access to it requires `unsafe`, because any task may access it.
- `task_local var` declares storage of a plain type with a separate instance in
  each task, allocated when the task first uses it. Access is safe.
- A module-level `var` or `task_local var` given as an argument is copied,
  for a `mut` parameter in and back, since the callee could also name it
  directly (see [7.3](07-memory.md#module-level-variables)). It is never
  lent to a task: given by a `spawn` to a read parameter it is copied, and
  to a `mut` parameter it is an error (`task-lend-escapes`, see
  [11.2](11-concurrency.md#112-scopes-and-spawn)).
- The initializer of a module-level `var` or a `task_local var` is a
  constant expression (`non-constant-initializer`). Each task's instance of
  a `task_local var` starts as a copy of it.

No module-level binding, and no `const`, may have a parameter-only type
(`parameter-only-type`, see [3.6](03-types.md#36-parameter-only-types)).

Mutable application state belongs to a controlling task. Shared data is deeply
immutable (see [chapter 11](11-concurrency.md)).

A module-level `var` or `task_local var` without an initializer holds its
type's zero value, so its type must have one (`no-zero-value`, see
[4.1](#initialization)).

## 4.7 Attributes

Attributes modify declarations. They are written before the declaration:

```c
@export("bhop_add") fn add(a: i32, b: i32) i32 { ... }
@packed struct Header { tag: u8; len: u32; }
@align(64) struct CacheLine { data: [64]u8; }
@inline fn fast(x: f32) f32 { ... }
```

The attributes in the table below are defined by this specification, and
their names are reserved. Any other name after `@` on a function is a
decorator (4.8); on any other declaration it is an error.

| Attribute | Applies to | Meaning |
|---|---|---|
| `@when(condition)` | module-level declarations and imports | selects the declaration before loading imports or checking its body |
| `@export("name")` | functions | export with C linkage and the given symbol name |
| `@packed` | structs | alignment 1 and no padding, between fields or after the last |
| `@align(n)` | structs, fields | minimum alignment `n` |
| `@inline`, `@inline(always)` | functions | makes the function's body available for inlining into other modules; a change to the body regenerates the code of the modules that call it. `@inline` is a hint; `@inline(always)` guarantees inlining at every direct call site (and devirtualizes/inlines `do`-blocks passed through it), failing with `inline-always-unsatisfied` if a direct call cannot be inlined (e.g. recursion or `@target_feature` mismatch). `@inline(always)` cannot be combined with `@noinline`, `@naked`, or `@track_caller` |
| `@optimize(...)` | functions | best-effort native optimization preferences; never changes program semantics |
| `@expect_codegen(...)` | functions | checks native codegen metrics after emission; does not influence optimization |
| `@noinline` | functions | asks that the function not be inlined. A hint: it never changes what the program does |
| `@target_feature(.F, ...)` | functions | requires the listed `std/target.CpuFeature` CPU features; never inlined into callers lacking them; calling without them requires `unsafe` |
| `@track_caller` | functions | a panic in the function is reported at the function's call (below) |
| `@deprecated`, `@deprecated("msg")` | any | warn on use |
| `@extensible` | `pub` enums | later versions may add variants, so a `match` on the enum outside its module must have a `_` arm (6.6) |
| `@key("name")` | fields, enum variants | name used by `Encode` and `Decode` (8.8) |
| `@alias("name", ...)` | fields, enum variants | further names accepted by `Decode` (8.8) |
| `@positional` | fields | for formats with positional values, such as command lines, read the field by position rather than by name; other formats ignore it |
| `@skip` | fields with a default | not encoded; always decoded as the default (8.8) |
| `@tag("name")` | enums | encode the variant name as a field of the record (8.8) |
| `@bytes` | `List[u8]` fields | encode as bytes rather than a sequence of integers (8.8) |

`@optimize` and `@expect_codegen` take a nonempty comma-separated list of
distinct options. Only these attributes accept `name = value` arguments;
values must be non-byte integer literals representable as `u32`. An empty
list, invalid value, unknown or repeated option, or conflicting combination
is `invalid-attribute-argument`. Neither attribute changes which expressions
are evaluated or permits eliding required safety checks.

`@optimize` accepts the following preferences, not guarantees:

- `prefer_branches` discourages replacing branches with conditional selects;
  `prefer_selects` favors that transformation when safe. They conflict.
- `no_unroll` discourages loop unrolling and conflicts with `unroll = N`,
  which requests a factor of 2, 4 or 8 for eligible loops.
- `no_vectorize` discourages automatic loop vectorization, not explicit SIMD.
- `specialize` favors inlining a helper at calls with constant arguments to
  fold away unused paths. It does not override `@noinline`.

Except for `specialize`, which is consulted at call sites, these controls
and checks apply to separately emitted bodies, not copies inlined into callers.

`@expect_codegen` checks the same static metrics as native `--stats`, even
when the report is not requested. `no_spills`, `no_calls`, `no_bounds_checks`
and `no_branches` require zero spilled virtual registers, call operations,
bounds-check sites and conditional branches, respectively. `has_select`
requires at least one conditional select. `max_stack` and `max_code_size`
set inclusive byte limits on the stack frame and emitted function code.
`max_spills` and `max_bounds_checks` set inclusive limits on spilled virtual
registers and bounds-check sites. Each conflicts with its corresponding
`no_` option, which is equivalent to a limit of zero. Each failed check produces a
`codegen-expectation` warning. Adding `strict` promotes failures to errors;
`strict` alone is `invalid-attribute-argument`. Checks run only for emitted
bodies on backends providing these metrics (native ARM64 and x86-64).
`bhopc check` and the bootstrap compiler validate the attributes without
evaluating expectations.

An attribute appears at most once on a declaration (`duplicate-attribute`).
The attributes `@key`, `@alias`, `@positional`, `@skip`, `@tag` and `@bytes`
change nothing the compiler does: they are read by the generator that writes
`Encode` and `Decode` methods as source (8.8), `tools/derive`, which alone
checks their use and their arguments. The compiler accepts them, as the
grammar writes them, on fields, enum variants and enums, checks only that
each appears once, and checks nothing else about them. The arguments of `@align` and
`@deprecated` are checked (`invalid-attribute-argument`):

- `@align(n)` takes one constant expression of type `i64` whose value is a
  power of two, at least 1. On a struct it raises the alignment, including
  that of a `@packed` struct, and the size is rounded up to a multiple of it.
  On a field of a `@packed` struct, the field is placed at a multiple of
  `n`, and the struct's alignment is the largest such `n`, as with GCC's and
  Clang's `aligned` on a field of a packed struct.
- `@deprecated` takes no argument, or one string literal.
- `@target_feature(.F1, ...)` takes one or more `std/target.CpuFeature`
  variant names (such as `.Avx2`, `.Fma`, `.X86Sha`, `.ArmSha256`, `.ArmDotProd`).
  A function marked `@target_feature` is never inlined into a caller whose own
  `@target_feature` set is not a superset of the callee's, preventing
  architecture-specific instructions from being hoisted above a runtime
  `target.has(...)` guard. Calling it from a caller that does not declare all
  of its features requires `unsafe` (`unsafe-required`), asserting that the
  running CPU provides them.

### Conditional declarations

`@when` is a reserved compiler attribute, not a decorator. It takes exactly one
boolean selection condition and appears at most once on a module-level declaration
or import. At positions that admit attribute syntax, applying it to fields, enum
variants, parameters, or other non-module declarations is `misplaced-attribute`.
The grammar does not admit attribute prefixes on local bindings or statements;
such prefixes are `syntax-error`, not conditional local execution. Duplicates
are `duplicate-attribute`.

```c
@when(target.OS == .Linux)
import "pkg/platform/linux" as platform;

@when(target.POINTER_BITS == 64 && target.ENDIAN == .Little)
const HAS_WIDE_LITTLE_ENDIAN = true;
```

Inside the condition only, `target` is a compiler-provided namespace, available
before imports and unaffected by user bindings. Its facts match `std/target` (10.7):
`OS` has cases `.Linux`, `.Macos`, `.Windows`, `.Freebsd`; `ARCH` has `.X86_64`,
`.Aarch64`, `.Riscv64`, `.Wasm64`; `ENDIAN` has `.Little`, `.Big`; and `POINTER_BITS` is `u32`.
Facts describe the compilation target, not the host running the compiler. Existing
platform-suffixed file selection still applies before declarations are considered.

Conditions admit these facts, boolean and numeric integer literals (decimal or
radix forms, not byte or character literals), contextual enum cases,
parentheses, `!`, `&&`, `||`, `==`, and `!=`, with ordinary operator precedence.
Equality operands must have compatible types; integer literals used with
`POINTER_BITS` must fit `u32`, and contextual enum cases must exist in the fact's
enum. Conditions cannot call functions, reference imported or user constants, use
strings as target values, or probe the environment or filesystem. Invalid names,
operators, types, cases, or argument shapes are `invalid-attribute-argument`.
Package predicates use the declaring package's definitions (4.1). `@defined("KEY")`
tests presence, including an empty value. `@define` and `@version` require a
comparison and take a literal key and optional literal fallback. Missing values
without a fallback are `missing-define`. Comparisons admit `==`, `!=`, `<`,
`<=`, `>` and `>=` in either operand order:

- `@define` against a string literal or another `@define` compares decoded
  strings lexicographically, without case folding or numeric inference.
- `@define` against an integer literal (optionally negated) parses the definition
  as signed decimal. Both operands must fit `i64`.
- `@version` against a string literal or another `@version` compares by SemVer
  2.0.0 precedence. `major.minor` is shorthand for `major.minor.0`. Core fields
  are numeric. A prerelease sorts below the corresponding release. Prerelease
  identifiers compare in order: numeric before nonnumeric, numerically for two
  numeric identifiers and by ASCII otherwise, with a shorter equal prefix first.
  Build metadata is validated but ignored even for equality. No `v` prefix,
  empty identifiers or leading zeros in numeric core or numeric prerelease
  components are allowed. Invalid conversions are `invalid-attribute-argument`.

The compiler validates the entire condition before evaluation: an invalid name in
`false && target.OS == .Linxu` is still an error, not an excluded declaration.

The compiler first parses the complete declaration, then validates and evaluates
its selection condition, then registers, resolves, and checks only selected
imports/declarations and their other annotations. Attribute order does not change
this sequence. An inactive declaration must have valid syntax, but its names and
types are not checked; an inactive import is not loaded and an inactive embedded
constant does not read its file. Selected duplicate names remain normal errors;
there is no priority between alternatives. All imports, including inactive ones,
precede non-import declarations in their source file. Selection is not token
splicing, and a single-target check makes no claim about excluded code.

A `@packed` struct has the layout of GCC's and Clang's
`__attribute__((packed))`: `@packed struct { tag: u8; len: u32; }` is 5 bytes
with alignment 1. It is a C layout for plain data, so the type of each of
its fields must be plain (3.1): a field of a counted or owned type, such as
`str`, `List[u8]`, `shared T` or a struct holding one, is an error at the
field (`packed-field-type`), and so is a field whose type is a type
parameter not constrained by `Plain` (8.5). Code that destroys or copies a
counted or owned value takes references to it, which a packed place cannot
give (below).

A field of a `@packed` struct may sit at any address, so a place inside
one, the field or a place reached from it through fields and array
elements, need not be aligned for its type. No reference to such a place
is ever made when its type's alignment exceeds 1, unless an `@align(n)`
on the field, with `n` at least that alignment, places it. Each use that
needs a reference to it is an error (`packed-field-reference`), reported at
the use: a slice or view of it (`sum(r.arr[..])`), a `mut` argument or
`mut self` receiver (`bump(mut r.len)`, `take(mut r.n)`,
`r.counter.inc()`), `match (mut r.v)`, `if let (p = mut r.v)` and
`for (mut x in r.arr)`. Reading and
assigning the place is valid (`let n = r.len;`, `r.len += 1;`,
`r.arr[1] = 5;`). Every other use reads it by value, from a copy at an
aligned address: an operand of an operator (`p.c * p.c` for a `c64` field,
`p.v + p.v` for a vector field, a matrix product, a comparison), a read
argument or `self` receiver (`sq(p.c)`, `r.v.sum()` for
`fn V2.sum(self) f64`), where a place given to a read parameter is copied,
as it is on an overlap of 7.3, the operand of a `match` or `if let`, whose
bindings are parts of that copy, not places of the struct, and
`for (x in r.arr)`, which copies each element into `x` (6.5). A place whose
type has alignment 1, such as a `u8` or a `[4]u8`, may be used in every
way.

```c
@packed struct Wire { tag: u8; len: u32; data: [2]u16; }

fn bump8(n: mut u8) { n += 1; }
fn bump32(n: mut u32) { n += 1; }

fn wire(w: mut Wire) u32 {
    w.len += 1;                                  // ok: read and written by value
    var sum: u32 = 0;
    for (x in w.data) { sum += x as u32; }       // ok: each element is copied
    bump8(mut w.tag);                            // ok: alignment 1
    bump32(mut w.len);                           // error: packed-field-reference
    return w.len + sum;
}
```

`@track_caller` changes only where a panic is reported. A panic in the
body of a function marked with it, by `panic`, a trap or a failed
`assert`, is reported at the call of the function instead of where it
happens in the body, as if the call had failed (9.10); when that call is
itself in the body of a `@track_caller` function, at that function's call
in turn, and so on to the first call outside such a body. A panic in a
function the body calls that is not marked is reported where it happens.
A function literal or a block argument written in the body is not part of
it: a block runs code of the caller (5.15), and a literal is a function of
its own. The panic's kind, message and stack trace are unchanged. The
standard library marks the functions that panic on a bad argument, such
as `seq.zip`, so that the call in the program is reported:

```c
@track_caller
fn at(xs: []i64, i: i64) i64 {
    return xs[i];                        // index-out-of-bounds, at the call of at
}
```

`@deprecated` warns at every use that names the declaration, in any module,
except inside the deprecated declaration itself. A deprecated field is
named by each access `v.f` and by each struct literal that sets it, and a
deprecated enum variant by each expression or pattern that names it
(`E.V`, `.V`, `V(p)`). A method declaration
`fn T.m` of a deprecated type `T` is part of that declaration; a use of
`T.m` elsewhere names `T` and warns. Accessing a member of a value whose
type is deprecated is not a use of the type.

```c
@deprecated("use parse_u32") pub fn atoi(s: str) i32 { ... }
@align(16) @packed struct Rec { tag: u8; len: u32; }   // size 16, alignment 16
@align(3) struct Bad { x: u8; }                        // error: not a power of two
```

## 4.8 Decorators

A decorator wraps a function's body in a call to another function. It is
written like an attribute, naming an ordinary function:

```c
@retry(3)
fn upload(f: File, url: str) void ! IoError {
    ...
}
```

is equivalent to

```c
fn upload(f: File, url: str) void ! IoError {
    return retry[void, IoError](3, fn() void ! IoError {
        ...
    });
}
```

where `retry` is an ordinary function that calls its last argument until it
succeeds, at most `n` times:

```c
pub fn retry[T, E](n: u32, body: fn() T ! E) T ! E {
    for (attempt in 1..n) {
        let v = body() catch continue;
        return v;
    }
    return body();                  // the last attempt's error is returned
}
```

The decorated function keeps its own signature. A decorator changes only the
function's body: callers, the module interface and conformance are
unaffected, and nothing runs when the module is loaded or imported.

### The two forms

The decorator `@d(a1, ..., an)` on a function with parameters `p1, ..., pk`
and return type `R` is a call to the function `d`. Its last parameter must
have a parameter-only function type, `fn`, `pure fn` or `hermetic fn` (see
[3.7](03-types.md#37-function-types)), and that type decides the form. A decorator that names something
other than a function, a function with no parameters, or a function whose
last parameter has another type, such as `u32`, `shared fn() R` or a block
type `do()`, is an error at the decorator (`invalid-decorator`).

1. **Wrapping the body.** If that type is `fn() R`, `pure fn() R` or `hermetic fn() R`, the call is
   `d(a1, ..., an, body)`, where `body` is the function's body as a function
   literal. The body uses the parameters as any function literal given as
   an argument uses the variables of the function around it: they are
   arguments of the call to `d` (see
   [7.5](07-memory.md#75-blocks-and-function-literals)).
2. **Forwarding the parameters.** Otherwise, that type must be
   `fn(T1, ..., Tk) R`, `pure fn(T1, ..., Tk) R` or `hermetic fn(T1, ..., Tk) R`, with the parameter types and modes of the decorated
   function (for example `fn(mut Request, mut Response) void ! Error`). The call is `d(a1, ..., an, p1, ..., pk, body)`, where
   each parameter is passed with its mode (read, `mut`, or moved),
   written `mut p` wherever 4.2 requires the marker, also for a parameter
   whose type grants mutable access (`s: []mut u8`), and
   `body` receives them back as its own parameters. Within `body`, the names
   `p1, ..., pk` (including `self`) refer to `body`'s parameters.

For a function without parameters, the two forms coincide.

The decorator's name is looked up at module level, so a parameter of that
name does not hide it. The decorator's arguments are evaluated each time the
function is called, inside the function, so they may refer to its
parameters. In form 2, a parameter that is forwarded mutably or moved cannot
also be used in a decorator argument.

```c
pub fn deadline[T, E](d: Duration, body: fn() T ! E) T ! E {   // form 1
    task_scope (timeout = d) { return body(); }
}

pub fn require_admin(req: mut Request, res: mut Response,         // form 2
                     next: fn(mut Request, mut Response) void ! Error)
                     void ! Error {
    if (!is_admin(req)) { fail http.Error.forbidden(); }
    return next(mut req, mut res);
}

@deadline(2 * time.SECOND)
fn fetch_profile(id: u64) Profile ! Error { ... }

@require_admin
fn delete_user(req: mut Request, res: mut Response) void ! Error { ... }
```

### Rules

- A decorator is type-checked as the call it denotes. Errors are reported at
  the decorator. The decorated function's written signature gives a
  function type: `fn() R` in form 1 and `fn(T1, ..., Tk) R` in form 2,
  with the function's own `pure` or `hermetic`, so `pure fn() R` for a
  pure function in form 1. A decorator names no type arguments: those of
  `d` are fixed by matching the type of its last parameter against that
  function type, as `T` and `E` of `deadline` are `Profile` and `Error`
  above. With them put in, the last parameter's type must equal that
  function type, in the number, types and modes of its parameters, its
  result type and its `pure` or `hermetic`, and `d`'s result type must
  equal `R`. A type parameter of `d` that the matching does not fix, and
  any difference, is `invalid-decorator`, reported once, whether or not
  `d` is generic: `deadline`, whose `body` is a `fn() T ! E`, decorates
  only functions that are neither `pure` nor `hermetic`.
- Several decorators apply in order from the outermost: the first one written
  is called first, and receives a body that calls the next.
- `return`, `fail`, `try` and `defer` in the body apply to the literal. The
  decorator receives the body's result and returns its own, which is the
  function's result.
- A form 1 body cannot move a parameter it uses, because the literal may be
  called more than once; use form 2 to pass a `move` parameter through.
- The function's other properties apply to the decorator call: in a `pure`
  or `hermetic` function the decorator must be `pure` or `hermetic`
  (`impure-call`), as any function such code calls; its last parameter has
  the function's `pure` or `hermetic`, by the rule above, such as
  `body: hermetic fn() R` for a hermetic function, and the body is a
  literal of that kind, checked as hermetic code (5.11, 14.1). On a kernel function the
  decorator must be a kernel function, which is then specialized for the body
  it wraps (see [12.2](12-kernels.md#closures-in-kernel-code)).
- Decorators apply to functions and methods with bodies. They cannot be
  applied to types, fields, or functions declared in interfaces; the
  grammar has no attributes inside an interface, so one there is a
  `syntax-error`.
- A decorator names a function declared at module level, in the module or,
  through an import, in another (`@retry`, `@time.deadline`). An
  associated function or a method of a type, such as `@Box.deco`, is
  `invalid-decorator`, and only that, whether or not the type is generic.

Decorators have no state of their own. A decorator that needs state, such as
a cache, takes it as an argument: `@cached(mut profiles)`.

This section is informative: the body is a function literal given to a `fn`
parameter, so it never allocates, and an implementation can inline it into
the decorator.
Stack traces name it after the decorated function.
