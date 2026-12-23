# 14. Purity and assertions

Two declarations confine what a function's call can read and change, and
`assert` states a fact that debug builds check at run time.

## 14.1 Pure and hermetic functions

```c
pure fn sorted[T: Ord](xs: []T) bool {
    for (i in 1..xs.len()) {
        if (xs[i - 1].cmp(xs[i]) == .Greater) { return false; }
    }
    return true;
}

hermetic fn bump(n: mut u32) bool {
    n += 1;
    return n > 1;
}
```

The two declarations:

- a `hermetic fn` reads only its inputs, and writes only its `mut` inputs:
  its arguments and receiver given as `mut`, and what they hold;
- a `pure fn` reads only its inputs, and writes nothing;
- a call of a pure function is moreover *memoizable* when its inputs cannot
  change: equal inputs then give equal results.

Its *inputs* are its arguments and receiver and what they hold, read at
the call, what is reached through their handles, and constants and
immutable module-level values. Each level narrows the one before. `pure`
and `hermetic` are part of the function's signature and checked locally;
memoizability is decided from the types at each call and never written. A
function declares at most one of `pure` and `hermetic`; writing both, or
either twice, is an error at the second (`syntax-error`), as it is in a
function type (A.3).

**The body.** The body of a hermetic or pure function, and every other piece
of code these rules check (*hermetic code*):

- does not perform I/O, or call a function that is neither pure nor
  hermetic, including closures whose type is neither a `pure` nor a
  `hermetic` closure type (see [3.7](03-types.md#37-function-types))
  (`impure-call`). So a local or parameter of type `shared fn(A) R` or
  `fn(A) R` is not called in hermetic code; one of type
  `shared pure fn(A) R` or `shared hermetic fn(A) R` is. Hermetic code changes
  nothing that another task can see;
- does not read or write a module-level `var` or `task_local var`
  (`impure-operation`, at each access, since an access is not a call);
- does not read a `once let` whose initializer is not hermetic code (see
  [4.6](04-declarations.md#46-module-level-variables)), since its first read
  runs the initializer (`impure-operation`);
- does not use `unsafe`, `scope` or `spawn` (`impure-operation`; each is
  reported once, where it appears, so a `scope` holding a `spawn` gives two
  errors, one at each). Structured parallel algorithms use ordinary task
  functions (11.6), not a hermetic parallel-loop construct;
- in a function literal, does not modify a variable of the enclosing
  function that the literal uses: assigning to it, also by compound
  assignment, or passing it as a `mut` argument or to a `mut self` receiver
  is an error at that use (`impure-operation`).

It may allocate, use local mutable variables, and read anything its
arguments hold or reach through handles. It may call `panic` and use
`assert`, since ending the program is allowed, as a trap is. `kprint`
performs I/O (`impure-call`).

A block argument ([5.15](05-expressions.md#515-block-arguments)) is part
of the body that writes it, and is hermetic code when that body is: it may
change the enclosing function's locals, as the body may. Calling a block
parameter is allowed in hermetic code. The block runs code of the caller,
which the caller's own rules check, so a call of a pure or hermetic
function with a block argument changes no more than its block does.

**The signature.** A pure function has no `mut` parameter or receiver, and
no parameter of a mutable slice or view type, such as `[]mut T`
(`impure-operation`, at the parameter or receiver). With the body rules,
this leaves a pure function nothing to change but its own locals and what
it was given by `move`, so pure code may call hermetic functions: `push` on
a list the function made is pure code.

```c
pure fn squares(n: i64) List[i64] {
    var out_v = List[i64].new();
    for (i in 1..n + 1) { out_v.push(i * i); }   // push is hermetic
    return out_v;
}
```

**Memoizable calls.** A call of a pure function is *memoizable* when it has
no block argument and no argument's type, nor the result type, reaches a
raw pointer or a function type (`fn`, `shared fn` or `extern fn`): its
result is then a function of the argument values, so a call with values
equal to an earlier call's may be replaced by that call's result, and a
call whose result is unused may be left out. Memoizability is decided per
call, at the instance's types: `pure fn find[T: Eq](xs: []T, x: T)` is
memoizable at `T = i32` and not at `T = *u8`. It is never written.

**Literals.** A function literal states its kind as a function does:
`pure fn(x) => x * 2`, `hermetic fn(n) { n += 1; }` (5.11). The body of a
literal written `pure` or `hermetic` is hermetic code, and a `pure` one has
the signature of a pure function (above); its type has the word, so it
may be called from pure and hermetic code and given where a `pure` or
`hermetic` closure type is expected (3.7). A literal written without
either word is neither, and is never of such a type (`type-mismatch`).
A literal in a pure or hermetic function is hermetic code as part of that
function's body, whatever it is written with; calling it there is still a
call of a value of its type, so a literal written without the word is
`impure-call` when called from pure or hermetic code. Hermetic code in a literal
may read the variables it uses, and modify its own locals and its `mut`
and `move` parameters.

**Interfaces.** A method in an interface may be declared `pure` or
`hermetic`. Every conforming method of a `pure` one must be pure; of a
`hermetic` one, pure or hermetic. Pure and hermetic code may call a method
of a type parameter's constraint, or of a `dyn I` value, only if the
interface declares it `pure` or `hermetic`. The methods of the predeclared
`Eq`, `Ord`, `Len`, `Clone` and `Contains[T]` interfaces are pure, and that
of `Hash` hermetic (see [8.5](08-generics.md#85-predeclared-interfaces)),
so `eq`, `cmp`, `len`, `clone`, `contains` and `hash` through a type
parameter bounded by them may be used in pure and hermetic code, as may
every operator on built-in types.

**Standard methods.** Some read-only methods of the standard library are
pure, such as `List.len` and `str.len`
([std 3](../docs/std.md#3-prelude-types)), the methods of `Range` other
than `next` (5.13), and every member of `Error` but `format` (9.5).
Every `clone` through which a type conforms to `Clone`
is pure, the built-in one included (8.5). Some methods that
change only their receiver are hermetic, such as `List.push`. Of the
built-in functions of 5.10, `share` and `unshare` are pure, and `take`,
`replace` and `swap` are hermetic.

Pure functions may be called in an `assert` (14.2), and hermetic ones may
not. Pure and hermetic functions may be called from kernel code when also
kernel functions (12). Pure and hermetic functions are not
required to terminate.

## 14.2 Assertions

```c
fn mid(xs: []i64, lo: usize, hi: usize) i64 {
    let m = lo + (hi - lo) / 2;
    assert(m < xs.len());
    return xs[m];
}
```

`assert(e)` is checked at run time in debug builds: a failure panics with
`assert-failed`, reported at the `assert`. A release build type-checks it
and removes it. Since `e` is evaluated in some builds and not in others,
evaluating it must not change what the program does. The expression of an
`assert`:

- has type `bool` (`contract-not-bool`);
- calls only `pure` functions, not `hermetic` ones (`impure-call`);
- has no side effects: no argument in it is written `mut e`, it calls no
  `mut self` method, and it has no `move e`, which would end `e` in the
  builds that check it
  ([5.14](05-expressions.md#514-move-expressions)) (`contract-side-effect`).
  A written `move e` reports `contract-side-effect` even if an error leaves
  `e` without a type. A use of a variable in an assertion never moves it;
- cannot leave the `assert`: `try`, a `return`, `fail`, `break` or
  `continue` after `??` or `catch`, and a block argument (5.15), are not
  allowed in it (`contract-leaves-clause`).

```c
hermetic fn bump(n: mut u32) bool { n += 1; return n > 1; }

fn step(n: mut u32) {
    assert(n > 0);
    assert(bump(mut n));   // error: impure-call, contract-side-effect
    n -= 1;
}
```
