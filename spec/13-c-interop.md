# 13. Unsafe code and C interoperability

## 13.1 Unsafe

The following operations are allowed only in an `unsafe` block or an
`unsafe fn`:

- dereferencing a raw pointer (`*p`, or `p.field` through a raw pointer);
- pointer arithmetic and comparison other than `==`/`!=` (below);
- taking the address of a place with the built-in `ptr_of`: `ptr_of(x)`
  has type `*const T` and `ptr_of(mut x)`, for a mutable place, has type
  `*T` (`ptr_of(mut x)` of a place that is not mutable is
  `mut-of-immutable`, as for a `mut` argument, 4.2); `xs.ptr()` and
  `xs.ptr_mut()` point to the first element of a slice, an array or a
  `List`, and `s.ptr()` to the bytes of a `cstr` (below);
- making a slice of raw memory with `raw_slice` or `raw_slice_mut`, and a
  `cstr` of a raw pointer with `cstr.from_ptr` (below), and reading through
  a `cstr`;
- reading a field of an untagged `union`, including by compound assignment;
- calling an `unsafe fn`, an ordinary `extern fn` (13.4), an `extern fn`
  value, or an `extern kernel fn` outside kernel code (12.5);
- accessing a module-level `var`;
- `bitcast[T](x)`, reinterpreting the bits of a plain value as another plain
  type of the same size;
- converting between raw pointers and integers (`ptr_to_int(p) usize`,
  `int_to_ptr[T](n) *T`), between raw pointer types (`ptr_cast[U](p)`), and
  between raw pointers and `shared` handles (see 13.6);
- volatile memory accesses (`volatile_load(p)` and `volatile_store(p, v)`, below);
- unchecked operations such as `xs.get_unchecked(i)` and
  `builtin.from_utf8_unchecked(b)` (3.5). The latter requires valid UTF-8
  across the complete input slice; std membership does not waive `unsafe`.

```c
unsafe fn copy_bytes(dst: *u8, src: *const u8, n: usize) { ... }
```

Some bytes of a value hold none of its parts: padding, and the storage of an
enum's other variants, of an absent optional's value, and of an error union's
other member. Their bits are unspecified wherever unsafe code reads them, by
`bitcast`, through a raw pointer or as raw memory. They need not be zero, and
two equal values may differ in them. Reading them is not an error and does
not trap; it gives some bits.

### Raw pointer operations

For `p` of type `*T` or `*const T` and `n` of type `usize`, `p + n` and
`p - n` are pointers of the type of `p`, `n` elements of `T` after or
before it: the address moves by `n * sizeof(T)`. For two pointers `p` and
`q` of the same type, `p - q` is the number of elements of `T` from `q` to
`p`, an `isize`; its value is unspecified unless both point into the same
object or one past its end. `<`, `<=`, `>` and `>=` compare two pointers
of the same type by address. These operations need `unsafe`. They do not
apply to an optional pointer, which is unwrapped first
(`invalid-operand-type`). A pointer to `c_void` (13.2), whose target has no
size, can be ordered but takes no arithmetic, and is neither dereferenced
nor used to reach a field (`invalid-operand-type`). An `n` of another type
than `usize`, and `p - q` or an ordering of pointers of different types,
are `type-mismatch`. `==` and `!=` compare two pointers of the same type by
address, and need no `unsafe` (5.4).

```c
unsafe {
    let third = first + 2;            // two elements after `first`
    let gap = third - first;          // 2, an isize
    let before = first < third;       // true
}
```

`xs.ptr()` is a `*const T`, for a slice `[]T` or `[]mut T`, an array
`[N]T` and a `List[T]` alike, whatever place holds `xs`. `xs.ptr_mut()` is
a `*T`, of a `[]mut T`, or of an array or a `List` that is a mutable
place, such as a `var` binding or a `mut` parameter: one that would
convert to `[]mut T` as a `mut` argument
([3.10](03-types.md#310-type-identity-and-conversion) rule 2). Of a `[]T`,
or of a place that is not mutable, such as a `let` array, it is
`mut-of-immutable`, as for a `mut` argument (4.2). The type of either
never depends on the place. For a `cstr` `s`, `s.ptr()` is the
`*const c_char` that `s` holds; a `cstr` has no `ptr_mut`. `ptr_cast[U](p)` keeps the constness of `p`: it gives a
`*U` for a `*T` and a `*const U` for a `*const T`. `ptr_to_int` takes
either.

The pointer that `ptr_of`, `ptr()` or `ptr_mut()` gives points into the memory of the
place or slice. It is valid while that memory holds the value: not after
the value is moved or destroyed, not after a `List` reallocates its
elements, which any change of its length may do, and, for a parameter,
which may be the caller's place or a copy of it (7.3), not after its call
returns. Nothing checks this.

A raw pointer `*T` converts implicitly to `*const T`, to `*c_void` and to
`*const c_void`, and a `*const T` to `*const c_void`, also under `?`
(3.10 rule 8). The other directions need `ptr_cast`.

### Volatile accesses

Memory-mapped hardware registers and similar non-ordinary storage need loads
and stores that the optimizer neither removes, merges, splits, nor hoists out
of a loop. Two built-ins in `unsafe` perform a single volatile access through
a raw pointer:

- `volatile_load(p)` reads a value of type `T` from `p` of type `*T` or
  `*const T`.
- `volatile_store(p, v)` writes `v` of type `T` through `p` of type `*T`.

`T` (or its underlying type, for a `distinct` type) must be an integer type up
to 64 bits (`i8`–`i64`, `isize`, `u8`–`u64`, `usize`), `bool`, `char`, `f32`,
`f64`, or a raw pointer (`*U` or `*const U`). Any other pointee type, a
`volatile_store` through `*const T`, a wrong argument count, or a value `v`
not assignable to `T` is `type-mismatch`. Both require `unsafe`
(`unsafe-required`).

Each executed call performs exactly one access of the width of `T`, in program
order with respect to other volatile accesses. Like C's `volatile`, it is
neither atomic nor a memory fence, and ordinary memory accesses may still be
reordered around it.

```c
fn wait_ready(status: *const u32) u32 {
    var spins: u32 = 0;
    unsafe {
        while (volatile_load(status) == 0) {
            spins +%= 1;
        }
    }
    return spins;
}
```

### Raw memory as slices and strings

Memory that C hands out is valid until some C event: SQLite's column text
until the statement steps, resets or is finalized. Such memory is given to
BunnyHopper code as a slice with two built-in view expressions:
`raw_slice(p, n)` is a `[]T` of the `n` values of `T` at `p`, a
`*const T`, and `raw_slice_mut(p, n)`, written as a `mut` argument, is a
`[]mut T` of the `n` values at `p`, a `*T`; written without `mut`, as for
a `[]mut T` parameter, it is `missing-mut-marker` (4.2). These are view expressions
of [3.6](03-types.md#36-parameter-only-types), written only where 3.6
allows one: as an argument for a slice parameter, as the receiver of a
slice method, as the operand of a `for`, or as the operand of another view
expression (`parameter-only-type` elsewhere). The slice lives only during that call,
so the memory needs to stay valid only until the call returns.

`p` may also be optional, `?*const T` or `?*T`, since C often returns null
for an empty buffer: a null `p` with an `n` of 0 gives an empty slice, and
with any other `n` panics with `invalid-argument`. `raw_slice_mut` takes
only a `*T` or `?*T`; a `*const T` is `type-mismatch`. A `*T` converts to
the `*const T` that `raw_slice` takes (above). `T` must have a size: a
`c_void` target is `invalid-operand-type`. `n` is an `i64` (a negative `n` panics with `invalid-argument`).

```c
type sqlite3_stmt = distinct c_void;

extern fn sqlite3_column_text(stmt: *sqlite3_stmt, i: c_int) ?*const u8;
extern fn sqlite3_column_bytes(stmt: *sqlite3_stmt, i: c_int) c_int;

struct Statement { raw: *sqlite3_stmt; }   // with a drop that finalizes it

fn Statement.step(mut self) bool ! DbError { ... }

// SQL NULL is null. The bytes stay valid until step, reset or finalize,
// none of which can happen during the call to from_utf8.
fn Statement.column_str(self, i: i32) ?str ! Utf8Error {
    unsafe {
        let p = sqlite3_column_text(self.raw, i) ?? return null;
        let n = sqlite3_column_bytes(self.raw, i) as i64;
        return try str.from_utf8(raw_slice(p, n));   // a validated copy
    }
}
```

The compiler checks nothing of the memory. The programmer promises that `p`
points to `n` consecutive initialized values of `T` within one object, at
most `isize` bytes in all, and that during the call the memory stays valid
and is written by nothing (`raw_slice`), or is reached by nothing but the
slice (`raw_slice_mut`): no other argument of the call, place or slice,
reaches it, as 7.3 guarantees for the places a call is given.

`cstr.from_ptr(p)` makes a `cstr` of a `*const i8` or a `*const u8`, one of
which is `*const c_char` (13.2), and the other C's `signed char` or
`unsigned char`, as in SQLite's text functions. A `*T` converts to the
`*const T` it takes. It checks neither the bytes nor a terminating NUL.
Whatever reads through the `cstr` relies on them: a C function that takes
a plain `const char *` reads up to the NUL, while one that also takes a
length, as `sqlite3_bind_text` (13.4), needs only that many bytes. A
`cstr` is a plain value (3.8), so the compiler does not
check that the bytes stay valid while it is read; reading through it
needs `unsafe` for that reason. `s.len()` counts the bytes before the NUL, and
`s.to_str()` copies them into a validated `str` (docs/std.md). For the other
direction, `CString` copies a `str` into an owned NUL-terminated buffer.

`unsafe` marks code whose safety the compiler cannot check. The programmer is
responsible for ensuring that it does not cause undefined behavior. Undefined
behavior in an `unsafe` region can affect the whole program.

## 13.2 Type correspondence

| BunnyHopper | C |
|---|---|
| `i8` ... `i64`, `u8` ... `u64` | `int8_t` ... `uint64_t` |
| `isize`, `usize` | `intptr_t`, `size_t` |
| `f32`, `f64` | `float`, `double` |
| `bool` | `_Bool` |
| `*T`, `*const T`, `?*T` | `T *`, `const T *`, nullable `T *` |
| `?*c_void`, `?*const c_void` | `void *`, `const void *` |
| `extern fn(A) R`, `?extern fn(A) R` | `R (*)(A)` |
| struct with only C-compatible fields | struct with the same fields |
| C-style enum `enum E: u32 {...}` | `uint32_t` / C enum |
| `union` | union |
| `[N]T` as a struct field | `T[N]` |
| `cstr`, `?cstr` | `const char *` (NUL-terminated), nullable `const char *` |

C's own scalar types are predeclared (4.1), as aliases (4.4) of the BunnyHopper
types with the same size and signedness on the target, since the target's
ABI defines them, not a header. So an
`i32` passes directly where a C function takes an `int`, and a `c_int`
converts to other integer types like any `i32`. On LP64 targets (Linux and
macOS on x86-64 and AArch64), they are:

<!-- matrix:c-aliases -->
| C | BunnyHopper alias | LP64 type |
|---|---|---|
| `char` | `c_char` | `i8` or `u8`, with the signedness of the target's `char` |
| `signed char`, `unsigned char` | `c_schar`, `c_uchar` | `i8`, `u8` |
| `short`, `unsigned short` | `c_short`, `c_ushort` | `i16`, `u16` |
| `int`, `unsigned int` | `c_int`, `c_uint` | `i32`, `u32` |
| `long`, `unsigned long` | `c_long`, `c_ulong` | `i64`, `u64` |
| `long long`, `unsigned long long` | `c_longlong`, `c_ulonglong` | `i64`, `u64` |
| `size_t`, `ssize_t` | `c_size_t`, `c_ssize_t` | `usize`, `isize` |
| `float`, `double` | `c_float`, `c_double` | `f32`, `f64` |
<!-- /matrix -->

On other data models the sizes differ: on LLP64 (Windows), `c_long` and
`c_ulong` are `i32` and `u32`.

`c_void`, like the scalar aliases, is predeclared. It is opaque: no value of it exists and it has no size,
so it is only ever the target of a pointer. Pointers to it are written in
BunnyHopper as in C, and receive any other pointer without a conversion (13.1),
but they cannot be dereferenced or used in pointer arithmetic. `c_void`
used as the type of a value, of a local, a field, a parameter, a result or
an element, as the argument of `sizeof`, or constructed, is an error
(`opaque-type-value`).

A distinct type of `c_void` (4.4), `type handle = distinct c_void;`, is
opaque in the same way, and is how a C struct that BunnyHopper uses only
through pointers is declared (13.4): pointers to it are ordinary raw
pointers, using it as the type of a value is `opaque-type-value`, and,
as for any other target, a pointer to it converts to a pointer to `c_void`
but not back without `ptr_cast`.

A type is *C-compatible* if it is one of the above. The result of a function
may also be `void`, written or left out, which is C's `void`; `void` as the
type of a parameter is not C-compatible. Only C-compatible types may
appear in the signatures of exported functions, of `extern fn` types and of
`extern fn` declarations, and as the variadic arguments of a call (13.4). A
signature or argument with another type is an error (`not-c-compatible`),
reported at the type or the argument. An error union is not C-compatible
([9.9](09-errors.md#99-restrictions)).

## 13.3 Calling convention and layout

All structs use C layout (see [3.3](03-types.md#structs)). Functions marked
`@export` or declared `extern` use the platform's C calling convention. Other
functions use the BunnyHopper calling convention. The language does not specify
it, but an implementation fixes it for each target, so that code compiled by
different backends and at different optimization levels can be linked
together.

## 13.4 Declaring C functions

```c
extern fn printf(format: cstr, ..) c_int;
extern fn strlen(s: cstr) c_size_t;

fn hello() {
    unsafe { _ = printf(c"%d\n", 42 as c_int); }
}
```

A C function is declared by hand, with `extern fn`, a name, its parameters
and its result, and no body. The name is the C symbol, which the linker
resolves. Calling the function needs `unsafe`. Its parameters and result
are C-compatible types (13.2): another type is `not-c-compatible`,
reported at the type. Its parameters take no mode: `mut` or `move` on one
is `invalid-extern`, reported at the declaration, and a `self` parameter
is `self-outside-method` (4.3). An `extern fn` may be
`pub`, and other modules then call it through the module's name, as any
function.

The declaration is a promise that the compiler does not check: it reads no
C header. A declaration whose parameters, result or variadic `..` differ
from the C definition's, under the correspondence of 13.2, makes a call of
it undefined behavior. Whether a pointer may be null is part of the
promise: a pointer that C may give as null is declared `?*T`, and one that
C requires to be non-null is declared `*T`. Declarations of one symbol in
several modules each make the same promise, and are not compared.

An [`extern kernel fn`](12-kernels.md#external-kernel-helpers) declaration
uses this ABI on the CPU, with the narrower signature and direct-call rules
of 12.5. The host implementation is a link dependency only when referenced
by host code. Device implementations are separate from the C link.

The rest of a C interface is written in BunnyHopper too:

- a struct as a BunnyHopper struct with the same fields in the same order,
  which then has C's layout (13.3); a struct whose definition BunnyHopper does
  not need, used only through pointers, as a distinct type of `c_void`
  (13.2): `type sqlite3 = distinct c_void;`;
- a C enum as a C-style enum with C's underlying type, when C gives
  BunnyHopper only the enumerators it declares; otherwise, since C code may
  hold any value of the underlying type, as that integer type, with the
  enumerators as `const` values;
- an object-like macro as a `const` of its value, written with its C type
  (`const SQLITE_ROW: c_int = 100;`).

Some C declarations cannot be written this way: function-like macros,
`static inline` functions, global variables, bitfields, and types without
a BunnyHopper equivalent, such as `long double`, `_Complex` and variable-length
arrays. A module reaches them through a small C file of its own, with an
ordinary C function for each use, which the package manifest names to be
compiled with the module. A C function whose name is a BunnyHopper reserved
word (2.5) is reached the same way.

The C standard library and the math library (libc and libm) are always
linked. Other libraries, and C source files to compile with a module, are
named in the package manifest.

### Variadic functions

A declaration whose last parameter is `..` declares a C variadic function.
C passes a variadic argument after its default argument promotions, and
BunnyHopper does not promote: each variadic argument must be C-compatible and
of a type that promotion leaves alone, an integer type of 32 bits or more
(`i32`, `u32`, `i64`, `u64`, `isize`, `usize` and their C aliases), `f64`,
or a pointer-like C-compatible value: `*T`, `*const T`, `extern fn`, their
optionals, `cstr` or `?cstr`. Any other argument is `not-c-compatible`,
reported at the argument: an `f32`, `bool`, `i8`, `u8`, `i16` or `u16` (or a
C alias of one), and an untyped constant, which has no type to pass; write
`42 as c_int`. BunnyHopper functions cannot be C-variadic; argument packs (see
[4.2](04-declarations.md#argument-packs)) are a different mechanism.

### Sentinel pointers

Some C interfaces compare a pointer or function pointer against a constant
address that is never dereferenced or called, such as `SIG_IGN`,
`MAP_FAILED` and SQLite's `SQLITE_TRANSIENT`,
`((sqlite3_destructor_type)-1)`. BunnyHopper makes such a value with `unsafe`
conversions: `int_to_ptr[c_void](usize.MAX)` for `MAP_FAILED`, which is
`((void *)-1)`, and `bitcast` of an `isize` for a function pointer:

```c
type sqlite3_stmt = distinct c_void;

extern fn sqlite3_bind_text(stmt: *sqlite3_stmt, i: c_int, text: cstr, n: c_int,
    destructor: ?extern fn(?*c_void)) c_int;

unsafe fn bind(stmt: *sqlite3_stmt, i: i32, text: str) i32 {
    // SQLITE_TRANSIENT: SQLite copies the bytes before it returns.
    let transient = bitcast[extern fn(?*c_void)](-1 as isize);
    return sqlite3_bind_text(stmt, i, cstr.from_ptr(text.as_bytes().ptr()), text.byte_len() as i32,
        transient);
}
```

Calling or dereferencing such a value is undefined behavior unless C placed
a function or an object at that address.

## 13.5 Exporting to C

```c
@export("geom_area")
pub fn area(r: f32) f32 { return 3.14159 * r * r; }
```

`@export` gives a function C linkage and the named symbol. Its signature must
use only C-compatible types (`not-c-compatible`, 13.2). As for `extern fn`
(13.4), parameters are passed by value. A `mut` or `move` parameter is
`invalid-extern`, reported at that parameter. To let the function modify a
caller's value, pass a mutable raw pointer (`*T`) by value.

A panic in an exported function terminates the
process (see [9.10](09-errors.md#910-panics)). A task that
blocks inside an exported function called from C stays on its OS thread (see
[11.1](11-concurrency.md#111-tasks)).

The compiler can generate a C header for a module's exported functions and
C-compatible types.

## 13.6 Passing shared objects to C

C code may hold on to BunnyHopper objects, for example as callback context. Raw
pointers do not keep objects alive, so the transfer is explicit, and is
made with `shared` handles (7.7), which any task may use:

```c
let p: *const Ctx = unsafe { shared_into_raw[Ctx](ctx) };  // C now holds a count
...
let c: shared Ctx = unsafe { shared_peek_raw[Ctx](p) }; // a new handle; C keeps its count
...
let last: shared Ctx = unsafe { shared_from_raw[Ctx](p) }; // takes back C's count
```

`shared_into_raw[T](s: move shared T) *const T` gives C the handle's count.
`shared_peek_raw[T](p: *const T) shared T` makes a new handle, retaining
the object, for callbacks that receive the same context many times, and
`shared_from_raw[T](p: *const T) shared T` takes C's count back, for the
last one or for the code that unregisters the callback. The programmer
promises that `p` came from `shared_into_raw` of a `shared T` and that its
count has not been taken back already.

Nothing reached through the handle can be changed (7.7). Callback context is
immutable; C code must not write the object. Mutable state on the C side and
its synchronization remain the explicit unsafe/FFI boundary, not safe shared
BunnyHopper application state.

### Calls from foreign threads

A call into an `@export` function from a thread that the runtime manages runs
in the calling task. A call from a thread the runtime did not create, such as
a thread a C library starts for its callbacks, first attaches that thread to
the runtime: the call runs as a new task in the root scope, and the thread
is detached when the call returns. Such a call can use immutable `shared` values.
There is no safe channel-based callback push API. A synchronous C adapter can
collect its own result and return it; any asynchronous foreign-side handoff
requires an explicitly unsafe adapter that upholds its own synchronization and
lifetime contract.

## 13.7 Inline assembly

An `asm` statement embeds short target-specific machine instructions directly
inside `unsafe` code:

```c
fn add_asm(a: u64, b: u64) u64 {
    var sum = a;
    unsafe {
        asm (
            "add {sum}, {b}",
            inout(reg) mut sum,
            in(reg) b,
            clobber("cc"),
        );
    }
    return sum;
}
```

The general form is:

```
asm [volatile] ( template_string [, clause, ...] );
```

### Clauses

| Clause | Meaning |
|---|---|
| `in(reg_spec) expr` | Read-only input operand |
| `out(reg_spec) mut place` | Write-only output (early-clobber: never aliases an input register) |
| `lateout(reg_spec) mut place` | Write-only output written after all inputs are read (may reuse an input register) |
| `inout(reg_spec) mut place` | Read-modify-write operand (same register for input and output) |
| `inout(reg_spec) expr => mut place` | Read `expr` into a register and write the result back to `place` |
| `const expr` | Compile-time integer constant interpolated directly as a literal |
| `clobber("...")` | Declared side effect (`"memory"`, `"cc"`) or clobbered register name |

### Interpolation and dialects

Placeholders in `template_string` use `{name}`. Literal braces are written `{{`
and `}}`. An operand whose expression or place is a simple identifier (`b`,
`mut sum`) automatically binds `{b}` or `{sum}`; any operand can also be named
explicitly with `name = clause` (for example `addr = in(reg) ptr_to_int(p)`).
Unmatched braces or references to undeclared operand names are errors
(`asm-operand-reference`).

Target assembly syntax is Intel syntax on x86-64 (destination-first, no `%`
prefix on registers) and standard AArch64 assembly syntax on ARM64.

### Register specifications

`reg_spec` is either a register class identifier or a quoted architectural
register name:

- `reg` — general-purpose integer register
- `freg` — floating-point register (`sN`/`dN` on AArch64, `xmmN` on x86-64)
- `"x0"`, `"w0"`, `"rax"`, `"eax"`, `"ax"`, `"al"`, `"dx"`, etc. — a specific
  architectural register (`asm-constraint` if unknown or incompatible with the
  target or operand bank)

### Safety and semantics

- `asm` requires an `unsafe` block or `unsafe fn` (`unsafe-required`).
- Inline `asm` is rejected in kernel code (`asm-in-kernel`), `pure` or
  `hermetic` code (`impure-operation`), and `assert`. This restriction does
  not prohibit direct calls to separately implemented `extern kernel fn`
  helpers (12.5).
- Every `out`, `lateout`, and `inout` target must be written with `mut` and
  name a mutable place (`assign-to-immutable`).
- Operands must have a supported scalar type: integers up to 64 bits
  (`i8`..`i64`, `u8`..`u64`, `isize`, `usize`), `bool`, `char`, raw pointers,
  `f32`, `f64`, or distinct types over those (`asm-operand-type`). `f32`/`f64`
  use `freg` or a floating-point register; integer/pointer scalars use `reg` or
  a general-purpose register.
- `asm volatile` cannot be removed, duplicated, or reordered past other
  `asm volatile`, `volatile_load`, or `volatile_store`. An `asm` statement with
  no outputs is implicitly `volatile`. `clobber("memory")` acts as a compiler
  memory barrier for ordinary loads and stores.
- Modifying undeclared registers or memory, leaving the stack pointer
  unbalanced, jumping out of the `asm` block, or producing an invalid
  representation for `bool`, `char`, or a non-null raw pointer is undefined
  behavior.

## 13.8 Assembly source files

For whole **host** assembly routines (boot stubs, trap handlers, context switches, or
hand-tuned SIMD kernels), `.S` (C-preprocessed) and `.s` (raw) assembly files
can be listed alongside `.c` files in `bhop.manifest` `src` entries and called
through `extern fn` (13.4) or call into `@export` functions (13.5).
