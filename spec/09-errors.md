# 9. Error handling

BunnyHopper distinguishes two kinds of failure:

- **Errors** are expected outcomes that a caller should handle, such as a file
  not existing. They are returned through a dedicated error channel in the
  function's signature: `T ! E`.
- **Panics** are bugs, such as an out-of-range index or a failed assertion. They
  stop the program (see 9.10).

There are no throwing or unwinding exceptions. Errors are ordinary values,
control flow stays local to the function (`fail`, `try`, and `catch` are
explicit expression-level jumps like `return`, never hidden stack unwinding),
and every expression in which an error can propagate is marked with `try`.

## 9.1 Error union types

`T ! E` is the type of a value that is either a success value of type `T` or an
error of type `E`. It is called an *error union*.

```c
fn parse_u32(s: str) u32 ! ParseError { ... }
fn write_all(f: mut File, data: []u8) void ! IoError { ... }
fn load(path: str) Config ! Error { ... }
```

- `E` is written as a named type: a declared type, a predeclared one such
  as `Error`, or an alias, so a tuple or function type is used as an error
  type through an alias (A.3). An error union is not an error type: an `E`
  that is or names one, as with `type NE = u8 ! bool;` in `i32 ! NE`, is an
  error (`error-union-error-type`). An error union can cross a worker boundary
  only when both its value and error alternatives have task-free data (11.2).
- `!` binds more loosely than any other type operator: `?T ! E` is
  `(?T) ! E`.
- The error type is always written out. It is never inferred, so a function's
  possible errors are part of its module interface.

Error unions are usually returned from functions, but they are first-class
types and can be stored, for example as a task result (`Task[u32 ! IoError]`)
or in a list of outcomes.

Implementations return the success value and the error through separate
registers or a hidden out-parameter, so the success path costs no more than an
ordinary return. The size of the error type must not make the success path
dearer either. So an implementation may store an error that is not plain
(3.1) out of line, and failing may then allocate. Like converting to `Error`
(9.5), this happens only on the error path. A plain error stays inline:
copying it copies bits.

## 9.2 Returning and failing

In a function returning `T ! E`:

- `return v;` returns success with `v` of type `T`; in a function returning
  `void ! E`, `return;` does, as reaching the end of the body does (6.7).
  `return u;` where `u` is itself of type `T ! E` returns `u` as it is,
  success or error; this is how a function returns the result of a call it
  delegates to, as decorators do (4.8). The error is passed on unchanged,
  without recording a trace entry for this function. `return try u;`
  instead unwraps `u` (9.3): an error is passed on with this location added
  to its trace. Its error type must be `E`.
- `fail e;` returns the error `e`, of type `E`. Errors do not convert
  implicitly. Construct a value of `E` explicitly at an error-type
  boundary; for `T ! Error`, write `Error.from` (9.5).

```c
enum ParseError: Format { Empty; BadDigit { at: usize; } Overflow; }

fn parse_u32(s: str) u32 ! ParseError {
    if (s.len() == 0) { fail .Empty; }
    var n: u32 = 0;
    for (i, ch in s.as_bytes()) {
        if (ch < b'0' || ch > b'9') { fail .BadDigit{ at = i }; }
        n = try_mul_add(n, 10, (ch - b'0') as u32) ?? fail .Overflow;
    }
    return n;
}
```

`fail` can be used only in a function whose return type is an error union.

## 9.3 Propagating errors

The statement `try for` propagates the error result of the selected traversal method (6.5).
Its operand and body remain separate contexts for expression-level `try`.

`try e` evaluates `e` and propagates the errors that arise in it. Each error
union in `e` that is used as a value of another type is *unwrapped*: if it
holds a value, that value is used; if it holds an error, the enclosing
function returns that error immediately, running `errdefer` and `defer`
statements and destroying values as usual, and nothing more of `e` is
evaluated.

```c
fn load_config(path: str) Config ! IoError {
    var file = try fs.open(path, .{ read = true });
    return Config.read_from(mut file);   // Config ! IoError, returned as it is
}
```

`try` is a prefix keyword with the lowest precedence (see
[5.2](05-expressions.md#52-operator-precedence)): it covers the whole
expression to its right, so one `try` covers every call that can fail in a
chain, in the operands of an operator, and in the arguments of a call:

```c
fn validate(s: str) bool ! ParseError { ... }

fn sizes(path: str, a: str, b: str) usize ! ConfigError {   // ConfigError below
    let text = try fs.read_to_str(path).trim();   // the receiver of trim is unwrapped
    let n = try parse_u32(a) + parse_u32(b);       // either call may fail
    if (try validate(text)) { io.print("{}\n", n); }
    return text.len();
}
```

Within the operand of `try`, these error unions are unwrapped:

- the operand itself, by one layer (below): the result of `try e` is not
  an error union, unless the operand's type is a nested one;
- every other error union in it, used as a receiver (`.`, `?.`, indexing,
  a method call), as the operand of an operator (`??` included, and the
  handler expression of `catch`, so `try a() catch b()` unwraps `b()`), as a
  condition or an index, as an argument, a field or an element, or as the
  operand of `fail` used as an expression (9.4), except where its position
  takes an error union as it is: the left operand of `catch`, the operand
  of a `match` expression, and a value whose expected type (8.2) is an error
  union. The expected type wins in every position: an argument for a
  parameter of union type, a field or element of one, and the operand of
  `return`, whose expected type is the function's result type, keep the
  union. Such a value is passed on unchanged. The exception covers the
  position only, not what is inside it: in `try g(f()) catch d`, the
  left operand `g(f())` keeps its union, while the argument `f()` is
  unwrapped, and its error is propagated without reaching the handler;
  in `try keep(wrap(n()))` with a union parameter in `keep`, `n()` is
  unwrapped. With `x: ?u32` in a function
  returning `u32 ! E`, `try x ?? return f()` returns `f()` as it is, and so
  has nothing to unwrap (`try-without-error`): write `x ?? return f()`, or,
  to propagate an error from `f` and record the unwrap in its return trace,
  `x ?? return (try f())`.

An `if` or `match` expression in the operand is a value like any other:
when its type is an error union, it is unwrapped by the rule of its
position, so `try (if (c) f() else g())` unwraps whichever result the
condition chooses.

Which values are unwrapped is decided on the types known at the `try`
([8.2](08-generics.md#decisions-on-known-types)), and so is the check that
an unwrapped error has the function's error type.

In a generic function, which values are unwrapped is decided on the
definition, with types as they are written there, for every instance
alike. A value whose type is a type parameter is never an error union
there, whatever the type argument: in `fn tw[T](a: T) i32 ! E`,
`try cnt[T](a) + f(1)` unwraps only `f(1)`, also in `tw[R]` with
`type R = i32 ! E`.

The value of `try e` is not an error union (except for a nested union,
below), so its expected type `X`
gives `e` the expected type of that value: `X` itself when `X` is not an
error union, and its success type `U` when `X` is `U ! E`, since the
value then converts to `X` as a success (3.10). `e` is checked with that
expected type as any expression is (8.2), and the operand itself is
unwrapped whatever that type is. When `e` is not itself a union, the expected type is that of `e` as a whole: in
`return try a() + b();`, it is `U` for the sum, which then reaches the
unwrapped `a()` and `b()` only as the rules of their positions pass it on,
as it would for `return x + y;`.

Unwrapping removes one layer of an error union, the outer one: with
`type R = T ! E1`, unwrapping a value of type `R ! E2` gives an `R`, which
the same `try` does not unwrap again.

An error union is unwrapped where it is used, after it is evaluated and
before anything that follows it: in `try a(f()) + b()`, an error from `f`
returns before `a` and `b` are called. The operand of `try` does not reach
into the body of a function literal, which is a function of its own, nor
into a block, such as a `catch` handler block, an `unsafe` block or a block
argument ([5.15](05-expressions.md#515-block-arguments)), whose statements
use `try` themselves.

The enclosing function must return `U ! E2`, and each unwrapped error of
type `E1` must have the same type as `E2`. `try` propagates the error
without changing its type. At a boundary between error types, handle the
error with `catch` and construct the new error explicitly:

```c
enum ConfigError: Format {
    Io(IoError);
    Parse(ParseError);
    Missing { key: str; }
}

fn load_limit(path: str) u32 ! ConfigError {
    let text = fs.read_to_str(path) catch (e) fail ConfigError.Io(e);
    return parse_u32(text.trim()) catch (e) fail ConfigError.Parse(e);
}
```

An error enum is an ordinary enum: its variants declare data, not
conversions. An ordinary function may construct an error when the conversion
is repeated or needs more work; call it explicitly. Conversion to `Error`
also requires a written `Error.from` (9.5). A handler can add information:

```c
let n = parse_u32(s) catch (e) fail .BadNumber{ cause = e, text = s };
```

The rules for `try`:

- `try` can be used only in a function whose result type is an error union
  (`propagate-outside-error-union`), and not in a `defer` or `errdefer`
  statement (6.8, `exit-from-defer`) or the operand of `assert` (14.2,
  `contract-leaves-clause`). A `try` in a `defer`, an `errdefer` or the
  operand of `assert` reports only that place's error, not
  `propagate-outside-error-union` as well. An incompatible branch type in
  the operand does not suppress these placement errors.
- A `try` whose operand has nothing to unwrap is an error
  (`try-without-error`): `try opt` for an optional `opt` (see 9.7),
  `try n + 1` for an integer `n`, and `try f() catch 0`, where `f()` is the
  left operand of `catch`. So is a `try` inside the operand of another
  `try`, which already covers everything the inner one would:
  `try g(try f())` is written `try g(f())`. A `try` with this error has no
  type, so the expressions that use it report nothing more: `return try
  opt;` reports only `try-without-error`. The outer `try` of a nested
  pair uses the inner one, so it has no type and reports nothing either.
  A `try` with this error reports no other error of its own: not
  `propagate-outside-error-union` in a function without an error result,
  and not `exit-from-defer`.
- `try e` is a value, not a place (6.2): it cannot be assigned to or passed
  as a `mut` argument.
- Since `try` has the lowest precedence, it is never the operand of an
  operator: `a + try f()` is a syntax error, written `try a + f()`. After
  `return` or `fail` used as an expression and in a `catch` handler
  expression it is parenthesized: `x ?? return (try f())`.

The location of an unwrap is the last token of the unwrapped expression:
for a call, its closing parenthesis. Return traces record it (9.8), and
errors about one unwrap, such as an error type that differs from the function's error type
(`error-type-mismatch`), are reported there. Errors about a `try` as a
whole are reported at the `try`.

There is no postfix `?` for errors. A `?` after an expression begins an
optional chain (`a?.b`, `a?[i]`; see
[5.5](05-expressions.md#55-optional-values)); any other `?` after an
expression is an error that suggests `try` (`postfix-question`).

## 9.4 Handling: catch and match

`e catch (err) handler` evaluates `e`. If it holds a value, the result is that
value. If it holds an error, the error is bound to `err` and the handler runs.
The handler is either:

- an expression providing a replacement value, for an `e` of type
  `T ! E`. Its expected type is `T` (or `?T`, below), and it converts to `T` as a binding
  with that type would (3.10), or
- a block that does not complete normally for a non-`void` `T ! E`: its end
  must be unreachable, by the rule of [6.7](06-statements.md#67-return), so
  every path through it ends by `return`, `fail`, `break`, `continue`, or a
  call to a function returning `never`, such as `panic`
  (`catch-handler-completes`). When `T` is `void` (`void ! E`), a handler
  block may complete normally (discarding or handling the error and
  continuing with `void`).

```c
let port = parse_u32(text) catch (e) 8080;

let cfg = load_config(path) catch (e) {
    log.warn("using defaults: {}", e);
    return Config.default();
};
```

```c
let n = parse_u32(text) catch {
    if (retry) { continue; } else { return 0; }
};
```

The handler's expected type is the success type `T` unless the `catch`
expression itself has an optional expected type (8.2). When the expected
type of the `catch` is `?T`, or an error union `?T ! F` whose success
type is `?T` (3.10), the `catch` has type `?T`: its success value
converts to `?T` (rule 1 of 3.10), and the handler's expected type is
`?T`, as each branch of an `if` expression gets the `if`'s expected type
(5.12). So `catch null` turns any error into `null`:

```c
fn decimal(s: str) ?u64 {
    return parse_int[u64](s.as_bytes(), 10) catch null;
}

fn port(text: str) u16 {
    let p: ?u16 = parse_int[u16](text.as_bytes(), 10) catch null;
    return p ?? 8080;
}
```

Without an optional expected type nothing changes: in `let v = f() catch null;`
and `g(f() catch null)` for a parameter of type `T`, the handler is
checked against `T`, and `null` is a `type-mismatch`.

An owned `e` is used by value, so a local binding is moved, as by an
unwrap of `try` and by `??` (see [7.2](07-memory.md#72-moves)).

The binding is optional when the error is not used: `parse_u32(text) catch 8080`.
A binding that the handler never uses is an error (`unused-binding`).
A `(` directly after `catch` always begins the binding, so a handler without a
binding cannot begin with a parenthesized expression.

The left operand of `catch` must be an error union
(`catch-not-error-union`); an optional is handled with `??` (9.7). After this error the handler is
still checked, with the operand's type as its expected type: in
`find(n) catch "none"`, for a `find` returning `?i32`, the handler is a
`type-mismatch` as well. The error binding has no type, and neither has
the `catch`, so the expressions that use them report nothing more.

`return`, `fail`, `break` and `continue` can be used as expressions of type
`never` in the handler of a `catch`, on the right-hand side of `??`, as
the value of a match-expression arm, and as a branch of an `if`
expression (5.12), which may itself be the handler of a `catch`:

```c
let data = fs.read(p) catch (e) if (e.kind == .NotFound) List[u8].new() else fail .Io{ path = p, err = e };
```

They are expressions only in these places, and only as a whole: as an
argument (`f(return 0)`), an operand of another operator (`1 + fail .Empty`) or the operand
of `try`, a jump is not a program. The operand of such a `return` or
`fail` is any expression, as in a statement, and extends as far as it can:
`x ?? return y ?? 0` returns `y ?? 0`, `x ?? return try f()` propagates
`f`'s error, and `parse(s) catch (e) fail e.context("parsing")` fails with
the context added.

To inspect a stored error union, use `match` with the `ok` and `err` patterns:

```c
match (task.join()) {
    ok(v) => { total += v; },
    err(e) => log.error("worker failed: {}", e),
}
```

Any pattern may appear inside `ok(...)` and `err(...)`, and exhaustiveness is
computed through it (6.6):

```c
match (parse_u32(text)) {
    ok(0) => io.print("zero\n"),
    ok(n) => io.print("{}\n", n),
    err(.Empty) => io.print("empty\n"),
    err(e) => io.print("bad: {}\n", e),
}
```

`catch` and `??` have the same precedence (see
[5.2](05-expressions.md#52-operator-precedence)).

## 9.5 The universal Error type

`Error` is a predeclared type that can hold any error. Libraries
usually return specific error types that callers can `match` on exhaustively.
Applications, which combine errors from many sources, can use `! Error` instead.

A value of type `E` converts to `Error` if `E` conforms to `Format + Send`.
The erased payload must not conceal controller authority (11.2). The
conversion requires a call to `Error.from`, as in `Error.from[E](e)` or
`Error.from(e)` with `E` inferred (8.2). Neither `try` nor `fail` makes the
conversion (9.3). There are no implicit conversions between error
types. A function returning
`! Error` passes on the errors of calls that return `! Error` with `try`,
and converts the others where it handles them:

```c
fn run(path: str) void ! Error {
    let cfg = load_config(path) catch (e) fail Error.from[IoError](e);
    let n = parse_u32(cfg.limit) catch (e) fail Error.from[ParseError](e).context("reading the limit");
    if (n < 10) { fail Error.from[AppError](.LimitTooLow{ n = n }); }
    try serve(cfg);                      // serve returns void ! Error
}
```

`Error` is a counted type (3.1): it is a handle to an immutable value, and
copying an `Error` retains it, as for a `shared dyn Format`. It
preserves the original value and offers these members, whose receivers
are all `self`:

| Member | Description |
|---|---|
| `e.format(f)` | formats the error |
| `e.holds[E]() bool` | whether the original error has type `E` |
| `e.downcast[E: Clone]() ?E` | a clone of the original error, if it has type `E` |
| `e.context(msg: str) Error` | a new `Error` that wraps `e` with a message describing what was being done |
| `e.cause() ?Error` | the error one layer down, for an error created by `context`; otherwise `null` |
| `e.trace() List[runtime.Location]` | the error return trace captured so far (see 9.8) |
| `Error.from[E: Format + Send](e: move E) Error` | converts `e` |

Every member but `format` is `pure` (14.1): an `Error` is immutable, and
the others only read it or make a new value, as pure code may;
`downcast[E]` makes its value with `E`'s `clone`, which is pure (8.5).

The *original error* is the value converted to `Error`. `context` adds a
layer around it, and `holds` and `downcast` look through every such layer:
for `e.context("loading")`, `holds[E]` tells whether the error `e` holds has
type `E`. They compare the type exactly: a distinct type is not its
underlying type, type arguments count, and an error explicitly wrapped
in an enum variant before conversion is the enum, whose payload is not
looked into. The `{}` form of an error made by `context` is the message,
`: ` and the `{}` form of the error it wraps, so the layers print
outermost first: `loading settings: Missing{ key = port }`. Any other
`Error` formats as its original error: its `format` calls the original
error's `format` with the same formatter, so a format specification given
to the `Error`, such as `{:>20}`, is the one the original error's `format`
receives.

`trace()` returns the locations of the error's return trace, in the order
`main` would print them (9.11): where the error was raised first. A
`runtime.Location` is
`struct Location: Eq, Format { pub file: str; pub line: u32; pub col: u32; }`
of `std/runtime`, which prints `file:line:col`. The list is empty when
traces are not recorded (9.8).

`Error.from` keeps the error's trace, and so does `context` (9.8):
`fs.read_to_str(path) catch (e) fail Error.from[IoError](e).context("reading config")`
continues the trace of `e`.

Converting a value to `Error` may allocate; this happens only on the error path.

## 9.6 Cleanup on errors: errdefer

```c
fn open_pair(a: str, b: str) Pair ! IoError {
    let fa = try open_raw(a);
    errdefer close_raw(fa);
    let fb = try open_raw(b);      // if this fails, fa is closed
    return Pair{ a = fa, b = fb };
}
```

`errdefer stmt;` schedules `stmt` like `defer` (see
[6.8](06-statements.md#68-defer)): it runs when its block exits, but only if
that exit is the function returning an error, by any path: `fail`, an
unwrap of `try`,
`return u` of an error union holding an error, or a `select` that is
cancelled (11.5). An `errdefer` whose block has already exited normally does
not run. `errdefer (e) stmt;` binds the
error being returned; as with `catch`, a `(` directly after `errdefer` always
begins the binding, and a binding that `stmt` never uses is an error
(`unused-binding`).

An `errdefer` in a function whose result type is not an error union could
never run, and is an error (`errdefer-outside-error-union`).

Owned types with `drop` handle most cleanup automatically. `errdefer` is for
partial initialization involving raw resources or external state.

## 9.7 Optional values

`try` does not apply to optional values: an optional is not an error, and
`try opt` is `try-without-error`. To propagate or handle `null`, use `??`
with a value or with a `never`-typed expression; to reach into an optional,
use an optional chain `a?.b`, and to assert that it is not null, `a!` (see
[5.5](05-expressions.md#55-optional-values)):

```c
let user = find_user(id) ?? return null;              // in a function returning ?User
let owner = find_user(id) ?? fail .NotFound{ id = id };   // returning User ! LookupError
let name = find_user(id)?.name ?? "nobody";           // a ?str, then a default
```

## 9.8 Error return traces

In debug builds, every error carries a *return trace*, the locations it has
passed through. `fail` raises a new error, whose trace starts with the
location of the `fail`. Each unwrap of `try` (9.3) that passes an error on,
to a caller or from `main` to the program's exit (9.11), adds its location
to that error's trace; an unwrap whose operand succeeds records nothing.
Storing an error union keeps its trace, so a later unwrap of it continues
the trace, whatever other
errors were raised in between. Converting to `Error` keeps the trace.

A `fail` whose value is the error bound by `catch (e)`, written as that name,
possibly in parentheses (`fail (e)`), passes that error on: it adds its
location to the error's trace. The name must still refer to that binding:
after an inner `let e` hides it, `fail e` raises a new error. The same
holds when the name is converted by `Error.from` or wrapped by calls
of `context` (9.5), which keep its trace: `fail e.context(msg)`,
`fail Error.from[E](e)` and `fail Error.from[E](e).context(msg)` pass `e`
on, wrapped. Any other `fail` in
a handler raises a new error with a new trace, even when the new error
holds the caught one:

```c
let n = parse_u32(text) catch (e) fail e;                    // continues e's trace
let k = load(path) catch (e) fail e.context("loading");      // e: Error; continues its trace
let m = parse_u32(text) catch (e) fail .Other{ cause = e };  // a new trace
```

When an error is formatted, logged, or returned from `main`, the trace shows
the path the error took through the program. Recording never allocates. An
implementation may keep traces in bounded storage; when it runs out, a trace
may lose its oldest locations, but the error itself and its newest locations
are kept.

Release builds do not record traces unless enabled.

## 9.9 Restrictions

- Kernel functions cannot return error unions. Failures in kernels trap (see
  [12.6](12-kernels.md#126-numeric-semantics-on-devices)).
- Error unions are not C-compatible. Exported functions report errors to C
  through return codes or out-parameters.
- An error union returned from a call must be used: by `try`, `catch`, `match`,
  storing it, or explicitly discarding it with `_ =`.

## 9.10 Panics

A panic occurs when:

- `panic(msg)` is called;
- an operation traps (integer overflow, out-of-range index, `a!` of null,
  failed `as` conversion, a block called again after it stopped, and so
  on);
- an `assert` fails (14.2).

A trap is always reported at the operation that failed. When a built-in
method or a standard library function rejects its arguments, such as
`reshape` with the wrong extents or a `List`'s `insert` past the end, the
operation that failed is the call in the program. The program may stop
earlier than that operation, but only when the operation is certain to be
reached and to fail, and no observable effect lies between the point where
the program stops and the failing operation. Observable effects are:

- calls to C and to the operating system, including I/O;
- writes through raw pointers in `unsafe` code;
- spawning or joining tasks and runtime identity allocation;
- `kprint`.

This allows a compiler, for example, to check a loop's whole index range once
before the loop starts. Because a panic does not unwind, no other effect of the
skipped operations can be observed.

A panic in any task terminates the whole process. The runtime reports the first
panic to reach it, with its message and stack trace on standard error, and exits
with status 101. Stack exhaustion follows the platform rules in 11.1. For a `parallel for`, it reports the first
trap recorded (11.6). The report is the last output of the process. A failed
`assert` is reported at the assertion (14.2).

`panic` is the predeclared function `fn panic(msg: str) never`. An argument of
another type is an error (`type-mismatch`); a message with values in it is
built with `fmt.str`: `panic(fmt.str("bad index {}", i))`.

A panic never unwinds the stack or runs pending `defer`, `errdefer`, or
`drop` code. A task cannot catch a panic, receive it from `join`, or turn
it into a scope error. Use error returns for failures a caller can handle.
Work that must survive a worker panic needs a separate process.

## 9.11 Errors from main

`main` may return `void ! E` or `i32 ! E` for any `E` that conforms to
`Format`.
If it returns an error, the program writes to standard error, after anything
it wrote before, the line `error: ` followed by the error's `{}` form (for
the `format` that `tools/derive` writes, see
[std 5.1](../docs/std.md#51-the-default-form): a unit
variant prints `error: Empty`, and a payload variant prints its cause as a
field), and then, in debug builds, one line `  at <file>:<line>:<col>` for
each unwrap of `try` and `fail` recorded in the error's return trace (9.8),
starting with the one where
the error was first raised. It writes nothing to standard output for the
error, and exits with status 1.
