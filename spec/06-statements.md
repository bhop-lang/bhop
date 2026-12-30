# 6. Statements

## 6.1 Blocks

A block is a sequence of statements in braces. Every block introduces a scope.
Control flow bodies must always be blocks; braces cannot be omitted, so there is
no dangling `else`.

## 6.2 Assignment

```c
x = 5;
p.x += 1.0;
xs[i] = v;
```

Assignment is a statement and has no value. The left side must be a mutable
place ([7.3](07-memory.md#places)):

- a `var` binding;
- a `mut` or `move` parameter, including `mut self` and `move self`;
- a block parameter that its block type declares `mut` or `move` (5.15);
- a binding of `match (mut e)` or `if let (p = mut e)`, and a loop
  variable written `mut`, as in `for (mut x in e)` (6.5, 6.6);
- a field of a mutable place, an element `a[i]` of a mutable place of a
  built-in sequence (see [5.7](05-expressions.md#57-indexing-and-slicing)),
  and `*b` of a mutable place holding a `Box[T]` (5.10);
- an element of a `[]mut T` slice, or `v[i, j]` of a mutable N-dimensional
  view (see [3.6](03-types.md#n-dimensional-views)), whatever the mode of
  the parameter that holds it;
- the value inside a mutable place of an optional type, `o!` (5.5).

Assigning or compound-assigning to a call result, or to a field or element
of one, is a compile-time error (`assign-to-call-result`), since the
change would be discarded at the end of the statement. A call result may
be the receiver of a `mut self` method in the same statement (see
[4.3](04-declarations.md#43-methods)).

`let` bindings, read parameters and `self` are not mutable places, nor is
anything reached from them except the elements of a mutable slice or view
(`assign-to-immutable`). Neither is an element of a view expression,
also one made from a mutable place or a mutable slice or view, since a
view expression is read-only (3.6): for `s: []mut f32`, `s[1..][0] = x`
and `s.reshape(2, 3)[i, j] = x` are `assign-to-immutable`, and
`put(mut s[1..][0], x)` writes the element (5.7). Nothing reached through a `shared T` or
`shared dyn I` is a mutable place, whatever binding holds the handle, since
the object is immutable ([7.7](07-memory.md#77-sharing)): with
`var s: shared P`, `s = share(q);` replaces the handle, but `(*s).x = 2`
is `assign-to-immutable` and `(*s).bump()` with a `mut self` receiver is
`mut-of-immutable` (`s.x` and `s.bump()` are `unknown-member`: nothing
reaches through a handle, 3.5). The same holds for a `mut` parameter of a
`shared` type. There is no safe interior-mutation exception (chapter 11).

The right side is evaluated first, then the left place is fixed (its
index expressions evaluated and the place located), then the value is
stored (5.1). Nothing is located before the right side runs, so a call in
it may change or move the left place: `xs[i] = f(mut xs);` locates `xs[i]`
in the list `f` left, and `x = bump(move x);` gives `x` a new value after
moving the old one into `bump`. A compound assignment `p op= e` evaluates
`e`, then fixes `p`, reads it, and stores the result.

Assigning to a place that holds an owned or counted value replaces the
old value: the old value is moved out of the place, the new value is
stored, and the old value is destroyed (see
[7.8](07-memory.md#78-destruction)). The old value is the one the place
holds when it is fixed, after the right side ran; if the right side moved
it (`x = bump(move x);`), the place holds none and nothing is destroyed. So a `drop` run by the assignment, or
a release that it causes, sees the place already holding the new value.

## 6.3 If

```c
if (x < 0) {
    neg();
} else if (x == 0) {
    zero();
} else {
    pos();
}
```

The condition must be in parentheses and must have type `bool`.

The parentheses keep struct literals unambiguous in conditions: in
`if (p == Vec2{ x = 0, y = 0 }) {`, the `{` after `)` always starts the body.

## 6.4 If let

```c
if let (v = maybe_value) {
    use(v);
} else {
    none();
}

if let (Circle(c) = shape) {
    io.print("radius {}\n", c.r);
}
```

`if let` tests a pattern (see 6.6) and binds its variables in the first block.
A plain identifier pattern against an optional matches a non-null value.

Its bindings stand for parts of the operand as a `match`'s do (6.6):
`if let (p = e)` over a place reads it, `if let (p = mut e)` makes the
bindings mutable parts of `e`, and an operand that is `move e` or a value
that is not a place belongs to the `if let`, whose bindings own their
parts. Only `mut` makes a binding mutable. It is in every respect a
`match` with two arms, `p => first block` and `_ => else block`, so
`if let (p = move e)` moves `e` on both paths, and its `else` block cannot
use `e`:

```c
if let (Circle(c) = mut shape) { c.r *= 2.0; }   // scales shape in place
if let (v = move opt) { keep(v); }                // keep(v: move List[u8]): moves opt
```

Its `_` arm is unreachable when the pattern is total (6.6), as `_` is, and
a binding against a type that is not optional, and `(x, _)` against a
tuple. With an `else`, that
arm is the `else` block, and is an error (`unreachable-arm`), reported at
`else`. Without one, nothing is reported: `if let (v = 5) { use(v); }` is
accepted.

## 6.5 Loops

```c
while (cond) { ... }

for (x in xs) { ... }            // an array, slice or List: each element
for (i in 0..n) { ... }          // half-open integer range
for (i in 0..=n) { ... }         // closed integer range
for (i in (0..n).rev()) { ... }  // n-1 down to 0 (see 5.13)
for (i, x in xs) { ... }         // i counts iterations from 0
for (mut x in xs) { x += 1; }    // each element as a mutable place
for (&x in xs) { ... }           // each element as a scoped read reference &T
for (x in move xs) { out_v.push(x); }  // consumes xs: each x is owned (below)
for (k, v in m) { ... }          // a declared type: m.each() do (k, v) { ... }
for (k, mut v in m) { ... }      // m.each_mut() do (k, mut v) { ... }
for (k, &v in m) { ... }         // m.each_ref() do (k, v) { ... } (v: &V)
```

There is no three-clause C `for`, and no `do`/`while` loop.

`for (x in e)` takes its elements from `e` as follows:

1. If `e` is a range (see [5.13](05-expressions.md#513-ranges)), any
   expression of type `Range[T]`, the loop iterates a copy of its value,
   and `x` is each value in it, in order. `e` itself is not advanced, so a
   `let` range can be iterated, and a range keeps its values after the
   loop: after `var r = 0..3;`, two loops over `r` each see 0, 1 and 2, and
   `r.len()` is still 3. Only `next` advances a range (5.13).
2. If `e` is a built-in sequence, an array, a slice or a `List`, or a value
   that converts to a slice (3.10), `x` is each element in order, by index.
   `for (mut x in e)` makes each element a mutable place, and requires `e`
   to be a mutable place or a mutable slice or view, such as a `[]mut T`
   parameter, whose elements are mutable whatever its mode (6.2)
   (`mut-of-immutable` otherwise), unless the loop
   consumes `e` ([Consuming loops](#consuming-loops)). The loop's `mut`
   applies to a view expression `e` as `mut e` does (3.6), so
   `for (mut x in xs[1..])` is valid when `xs` is a mutable place.
3. If `e` is of a declared type, or of a type `dyn I` whose interface `I`
   declares the method used, the loop is a call of one of its methods
   with the body as a block argument (5.15): `for (x in e) { body }` is
   `e.each() do (x) { body }`, `for (mut x in e)` calls `e.each_mut()`,
   `for (&x in e)` calls `e.each_ref()` (whose block parameter must have type
   `&T` where `&` is written), and
   `for (x in move e)` calls `e.each_move()`. The form that is written
   chooses the method, and nothing else does; each is an ordinary method,
   which the type declares with a block parameter as its last parameter,
   such as `fn Bag.each(self, body: do(i64))`. The loop's names are the
   block's parameters, in order, so `for (k, v in m)` gives a block of two
   parameters, and `for (k, mut v in m)` calls `each_mut`, whose block type
   must make the parameters written `mut` mutable, such as
   `do(K, mut V)`. A name that is a tuple binding, `for ((a, b) in e)`,
   takes a block parameter of a tuple type apart as a `let` does. The
   loop's body is the block in every respect: `break` stops the call,
   `continue` ends the run, and `return`, `fail`, `try` and labelled jumps
   leave as 5.15 says, so they mean what they mean in any loop.

If the selected method returns an error union, a plain loop reports
`unused-result`. Write `try for (x in e) { body }` to propagate the
traversal error by the rules of 9.3. The trace entry points to the loop
header. The traversal's success type must be `void` or `never`
(`unused-result` otherwise). Applying `try for` to an infallible
traversal gives `try-without-error`.

The operand and body handle their own errors. An ordinary `break` stops
iteration and the caller still handles the method's result. A pending
nonlocal exit from the body takes precedence as in 5.15. A label precedes
`try`.

Any other operand, a `str` included, is `not-iterable`, and so is a
declared type without the method that the written form calls, or one whose
method's last parameter is not a block type with as many parameters as the
loop has names, with `mut` parameters where names are written `mut`. A
`str` is iterated through `s.as_bytes()`, a view expression that gives its
bytes as a `[]u8` (3.6), or through `s.chars()`, which gives a value of
the library type `Chars`, whose `each` method passes each `char` to the
block (rule 3, [std 3](../docs/std.md)). A parameter of a
block that its block type declares `mut` but whose name is not written
`mut` is read-only in the body.

`for (i, x in e)` over a range or a built-in sequence also binds `i`, of
type `usize`, to the number of iterations completed before this one: for
`for (i, x in 3..6)` that is `(0, 3)`, `(1, 4)` and `(2, 5)`. Over a
declared type, the two names are the two parameters of the block (rule 3).

Loop variables are immutable: assigning to `x` or `i`, or passing it as a
`mut` argument, is an error (`assign-to-immutable`,
`mut-of-immutable`), unless the element is written `mut x`. Over a
mutable sequence, `mut x` is the element itself, a mutable place; in a
loop that consumes its operand, it is an owned, mutable value. Whether `x`
owns its element and whether it is mutable are independent: an owned `x`
not written `mut` is read-only, like a `let`, though it can still be moved
out.

Over a place, a loop treats the operand as an argument of a call and the
body as a block given to that call
([7.4](07-memory.md#74-bindings-of-match-if-let-and-for)): `for (x in e)`
reads `e`, `for (mut x in e)` gives it as a `mut` argument, and the
places of variables that the body names, each a variable or a part of one,
are arguments of that call under
[7.3](07-memory.md#overlap). Each loop variable stands for its element, of
the element's type, and is passed without a copy. So a body may not change
the sequence it loops over: `for (x in xs) { xs.push(x); }` is
`overlapping-arguments`, since `xs` is a `List`, while over an array of a
plain type, `for (x in a) { a[0] = x; }` is valid: the array is copied when
the loop begins (7.4), and the loop runs over the copy, so each `x` is the
element as it was when the loop began. The element of an array
inside a `@packed` struct need not be aligned, so `for (x in r.arr)` copies
each element into `x`, and `for (mut x in r.arr)` over an element type
whose alignment exceeds 1 is `packed-field-reference` (4.7). A loop over a
sequence reached through a handle, such as `for (x in *s)` over an `s:
shared List[T]`, reads the object: its operand is a read-only place
through the handle (7.7), and each element is a read operand, bound
read-only, so `for (mut x in *s)` is `mut-of-immutable`. The handle itself
is not a sequence: `for (x in s)` is `not-iterable`, and so is a loop over
a `Box[T]` itself; `for (x in *b)` reads the boxed sequence, with `b`'s
mutability.

When the elements are tuples, the loop variable may be a tuple binding, as in
`let` (see [3.3](03-types.md#tuples)): `for ((name, n) in xs)`, or
`for (i, (name, n) in xs)` with a count. Each name stands for its part of
the element, at any depth of nesting, so a loop over a
`List[(str, List[u8])]` copies and moves nothing. Marking any name `mut`
selects the mutable form, as `for (mut x in e)` does: over a
`List[(str, u32)]`, `for ((name, mut n) in xs)` may update each count.

A count is written before the element, so `for (k, v in xs)` over a
sequence binds a count `k` and an element `v`; the parts of a tuple
element are `for ((k, v) in xs)`.

### Consuming loops

```c
var names = List[str].new();
for (f in move files) {          // files: List[File], a local: the loop owns it
    names.push(f.name);          // str: copied
    archive.add(f);              // add(f: move File) moves f out
}
```

A loop over a built-in sequence *consumes* its operand when the operand is
a value that is not a place: `move e` (5.14), or a temporary (5.1), such as
a call result. A loop over a place never moves it, whatever its body does:
its variable stands for the element, so a value of a plain or counted type
can be copied out of it (7.1), but moving the variable, or a part of it of
another type, out is `move-out-of-place`, reported at the move:
`for (f in files) { archive.add(f); }` is an error, and
`for (f in move files)` consumes `files`. `move x` of the variable is the
same error whatever its type, a plain one included (5.14): over a
`[3]i64`, `for (n in a) { dst.push(move n); }` is an error, while
`dst.push(n)` copies.

An operand that is a part of a temporary, as in `for (x in tmp().items)`,
moves that part out of the temporary, which 7.2 allows only when no type
on the way, the temporary's own included, has a `drop` method; otherwise
it is `move-out-of-place`.

A consuming loop over an array or a `List` moves `e` into the loop, which
owns it from then on, and on each turn moves the next element out of it
into `x`, by index. `x`, or each name of a tuple binding, is then an owned
local of the body, like a `let`, or like a `var` when it is written `mut`:
it and its parts can be moved out (7.2), since a move is not a mutation,
but unless it is written `mut`, assigning it or a part of it is
`assign-to-immutable`, and passing it as a `mut` argument
`mut-of-immutable`. A part bound to `_` is destroyed when the names
are bound, as in a `let`; whatever else of it the body does not move is
destroyed at the end of its turn, as a local of the body is. When the loop
ends before its last turn, by `break`, by `return`, by a `break` or
`continue` of an enclosing loop, or by an error leaving the function, the
elements that were not handed over are destroyed after the turn's locals,
from the last index to the first ([7.8](07-memory.md#78-destruction)).
After the last turn nothing is left, and the empty collection is released.

The operand of `move e` must be a place that can be moved from (7.2): a
local, or a part of an owned local that 7.2 lets be moved out. Anything
else, such as a read or `mut` parameter, is `move-out-of-place`, reported
at `e` (5.14). After the loop, `e` is moved: using it again before
assigning it is `use-after-move`. Inside the body, `e` is already moved, so
the body cannot use it either. `mut` combines with a value operand:
`for (mut x in move e)` consumes `e` and binds each element as an owned,
mutable `x`, so `e` need not be a mutable place.

Over a declared type, `for (x in move e)` calls `e.each_move()` on the
place `e`, which is moved into the call (rule 3); what the elements are
then is up to the method, whose block type gives `move` parameters when it
hands them over. As for a built-in sequence, `e` is moved from then on, so
using it in the body is `use-after-move`. A temporary operand of a declared type is the receiver of
the method that the written form chooses, and lives until the end of the
loop.

### Break and continue

```c
outer: for (row in grid) {
    for (cell in row) {
        if (cell == target) { break outer; }
        if (cell == 0) { continue; }
    }
}
```

A loop may have a label. `break` and `continue` apply to the innermost loop, or
to the labeled loop. A `break` or `continue` outside any loop, or naming a
label that no enclosing loop has, is an error. A `break` or `continue`
without a label in a loop's header, the condition of a `while` or the
operand of a `for`, is an error (`jump-in-loop-header`), since a reader
cannot tell which loop it leaves: `while (next() ?? break) { ... }` inside
another loop is written with the label of the loop it means. It is the
only error reported for such a jump, even with no loop around the header.
A header is outside its own loop: the loop's label is not visible in it,
so a labeled jump there names an enclosing loop, and `l: while (x ?? break
l)` is `undefined-label`. A label may not be the label
of an enclosing loop of the same function (`duplicate-label`), so a label
always names one loop; loops that are not nested may share a label. A
function literal is a function of its own, so its loops may reuse the
labels of the loops around it, and a `break` or `continue` in it never
names them. A block (5.15), the body of a `for` over a declared type
included, is not a function of its own: `break` and `continue` without a
label in it apply to the block, stopping the call or ending the run, and a
labelled one may name a loop around the call. Labeled `break` and `defer`
together replace the legitimate uses of `goto`.

## 6.6 Match

```c
match (shape) {
    Circle(c) => { draw_circle(c.center, c.r); },
    Rect(r) => draw_rect(r.min, r.max),
    Empty => {},
}

match (code) {
    0 => ok(),
    1, 2, 3 => warn(),
    4..=9 => error(),
    _ => unknown(),
}

match (div_rem(n, 10)) {
    (0, r) => digit(r),
    (q, 0) if (q < 10) => round(q),
    (q, r) => other(q, r),
}
```

A `match` must be exhaustive. Arms are tried in order.

An arm is `patterns => body,`. The body is an expression, a jump
(`return`, `fail`, `break` or `continue`, written without its `;`), or a
block `{ ... }`, which may end in an expression after its statements. A
statement that is neither an expression nor a jump, such as an assignment
or a loop, is written in a block: `A => { x = 1; },`. Every arm ends with
a comma. The comma may be left out after a block body and after the last
arm, and a program is written with it in both places.

A `match` statement, and a `match` expression
([5.12](05-expressions.md#match-expressions)), are written the same way.
A statement that begins with `match` is a `match` statement (6.9). In a
`match` statement no arm gives a value: an expression body, and the
expression a block body ends in, is an expression statement (6.9)
without its `;`, so it is one of the expressions 6.9 lists
(`invalid-expression-statement` otherwise, at the expression) and a value that is
neither `void` nor `never` is `unused-result`. The bodies need not have
one type. Outside its module, a `match` on an enum declared
`@extensible` (see [4.7](04-declarations.md#47-attributes)) must have a `_`
arm, even if it lists every variant. In any module, a `_` arm of a `match` on
an `@extensible` enum is never an unreachable arm.

Patterns:

| Pattern | Matches |
|---|---|
| `_` | anything |
| `name` | anything, binding it to `name` |
| literal, `a..=b` | a constant value or inclusive range (below) |
| `Variant`, `.Variant`, `E.Variant` | a unit variant |
| `Variant(name)`, `.Variant(name)`, `E.Variant(name)` | a payload variant, binding the payload struct, of type `E.Variant` (3.3) |
| `Variant(p)`, `.Variant(p)`, `E.Variant(p)` | a value variant whose value matches the pattern `p`: `Int(n)`, `Int(0)`, `Pair((a, _))` |
| `null` | an empty optional |
| `ok(p)`, `err(p)` | the value or error of an error union, matching `p` (see [9.4](09-errors.md#94-handling-catch-and-match)) |
| `(p1, p2, ...)` | a tuple whose elements match `p1`, `p2`, ... |
| `p1, p2` | either pattern (no bindings allowed: `binding-in-alternative`) |

The operand decides what the bindings of every arm stand for
([7.4](07-memory.md#74-bindings-of-match-if-let-and-for)):

- `match (e)` over a place treats `e` as a read argument of a call and the
  chosen arm as a block given to it. Each binding stands for its part of
  the matched value, of that part's type, read-only, and is passed without
  a copy; `let` or `var` initialized from it copies a plain value, as in
  `Circle(c) => { var d = c; d.r *= 2.0; }`. The places of variables that
  the arm names, each a variable or a part of one, are arguments of that
  call under [7.3](07-memory.md#overlap), so an arm that changes `e`, or a
  place overlapping a binding, is `overlapping-arguments` when the value is
  not plain or counted (7.4). Moving a binding out is `move-out-of-place`;
  the arm may move a variable of the enclosing function, under the flow
  analysis of 7.2 (7.4).
- `match (mut e)` gives `e` as a `mut` argument: `e` must be a mutable
  place or a value that is not a place (`mut-of-immutable`), and
  each binding is its part as a mutable place, like a `mut` parameter:
  assigning it, or a field of it, or passing it as a `mut` argument,
  changes the matched value. The bindings of a tuple pattern stand for
  their elements, and a binding against an optional or inside `ok(p)` or
  `err(p)` for its payload.
- `match (move e)`, and a `match` whose operand is any other value that is
  not a place, such as a call result, owns that value, which lives until
  the end of the `match` (5.1). Each binding owns its part, like a `let`:
  it and its parts can be moved out (7.2), as in
  `Call(c) => { let args = c.args; ... }`, since a move is not a mutation,
  but assigning it or a part of it is `assign-to-immutable`, and passing it
  as a `mut` argument `mut-of-immutable`. `match (mut move e)` makes
  the owned bindings mutable, like a `var`.

Only the operand decides: an arm never makes a `match` move. The value
that a `match` owns belongs to it: whatever the chosen arm does not take,
such as the whole value under `_`, a payload matched as `Full(_)`, or the
fields of a binding that the arm did not move out, is destroyed at the end
of the `match` ([7.8](07-memory.md#78-destruction)). A value of a type with
a `drop` method cannot be taken apart, since `drop` must see the whole
value: an arm that moves a binding out of one is `move-out-of-place`, at
the move. `match (move e)` moves `e` whatever the arms do, so after it, and
inside its arms, a use of `e` before it is assigned again is
`use-after-move`. The operand of `move` must be a place that can be moved
from (5.14).

```c
fn negate(e: mut Expr) {
    match (mut e) {
        Num(n) => { n.v = -n.v; },                      // writes e in place
        Call(c) => { for (mut a in c.args) { negate(mut a); } },
        _ => {},
    }
}

fn fold(e: move Expr) Expr {
    match (move e) {                               // owns e: arms may move parts out
        Call(c) => return simplify(c.f, c.args),  // simplify(f: str, args: move List[Expr]) Expr
        other => return other,                     // the rest, unchanged
    }
}

fn rename(e: move Expr) Expr {
    match (mut move e) {                           // owned, mutable bindings
        Call(c) => { c.f = "g"; return c; },       // changes the owned payload, then moves it
        other => return other,
    }
}
```

A literal or range pattern is a constant expression of the operand's type
(5.9). On a type that supports ranges, a range pattern `a..=b` needs
`a <= b`; an empty one, such as
`5..=1`, is an error (`empty-range-pattern`). String literal patterns match
by string equality (5.4); string range patterns are rejected. Against `str`,
a range pattern is `type-mismatch`, reported at the whole pattern, including
when the string is nested in an optional or another pattern.
Against an integer, `char` or floating-point type, or a distinct type
whose underlying type ultimately is one of those, each range bound is
checked as a constant expression of the matched type. A bound of a
different type is `type-mismatch` at that bound; independently erroneous
bounds are both reported. Thus string bounds each report a mismatch in
these contexts, rather than the whole-pattern error used against `str`.
Against any other type that does not support ranges, including arrays,
structs, references and function types, a range pattern reports one
`type-mismatch` at the whole pattern. Its bounds are not checked separately
and it does not also report `empty-range-pattern`. This rule applies to the
matched inner type when a pattern is nested in an optional or constructor.
Integer and `char` patterns
compare by value. Floating-point literals and ranges may be patterns for
an operand of any float type, typed or not, and compare with the IEEE 754
`==` and `<=` (5.4): `0.0` matches `-0.0` and `0.0`, `1.0..=3.0` matches
the values from 1.0 to 3.0, and no pattern other than `_` or a binding
matches a NaN. So float patterns never make a `match` exhaustive (below),
and a `match` on a float needs a `_` arm or a binding.

For a range on a type parameter, the bounds must fit every type admitted
by its constraints (8.4). The range must also be nonempty for every admitted
type: if rounding its bounds to any admitted floating-point type makes it
empty, report `empty-range-pattern` at the whole pattern. For example,
`1.00000001..=1.0` under `T: Float` is rejected because it is empty at `f64`
precision, even though the bounds round to the same value at `f32` precision.

Patterns do not destructure nested fields. A binding names the whole payload,
and fields are accessed with `.`. A payload variant may also be matched
without a binding, as `Circle` or `Circle(_)`; any other pattern inside a
payload variant's parentheses does not match the payload struct
(`type-mismatch`). A value variant may likewise be matched without a
pattern, as `Int`, which matches every value of the variant, as `Int(_)`
does. A unit variant has no payload, so a pattern in parentheses after
one, as in `Empty(e)`, is an error (`type-mismatch`). A name followed by
a pattern in parentheses is never a binding: one that is not a variant
of the matched enum, nor `ok` or `err` against an error union, names
nothing (`undefined-name`), as `Foo(x)` does against a `Shape` or an
`i32`. Tuple patterns do nest, and their elements may be any
pattern except an alternative list. At each depth, a tuple pattern must have
the same number of elements as the tuple it matches (`tuple-pattern-arity`).
This applies to `match` and `if let`, whether or not the pattern binds names.

Against an error union, selecting the success or error case requires `ok(p)`
or `err(p)`. Patterns do not perform the success injection of expressions
(3.10): a bare literal, range, `null`, or tuple pattern against an error union
is `type-mismatch`, at that pattern, even if it could match the success type.
This applies at every nesting depth. `_` and a name binding still match the
whole union; bare `ok` and `err` are names, not constructor patterns.

The pattern `p` of `ok(p)` and `err(p)` may likewise be any pattern except an
alternative list, and exhaustiveness is computed through it: `ok(0)`,
`ok(n)`, `err(.Empty)` and `err(e)` together cover an error union whose error
type has a variant `Empty`.

An arm may have a *guard*, `if (cond)` after its patterns. The arm is chosen
only if its patterns match and `cond`, evaluated with the arm's bindings, is
true; otherwise matching continues with the next arm. Like the condition of
an `if` (6.3), `cond` must have type `bool` (`condition-not-bool`). For exhaustiveness, an
arm with a guard covers no values, so a `match` whose last arms all have
guards needs an arm without one. `true` and `false` together cover `bool`,
and integer or `char` values and ranges that together cover every value of
the type are exhaustive without `_`.

The matched value is read-only from the start of matching until an arm is
chosen, including during every guard. A guard cannot change it, through
its bindings or through another path, and inside a guard every binding is
read-only, in every form of `match`: the bindings of `match (mut e)` become
mutable, and those of `match (move e)` owned, only once the guard has
succeeded and the arm is chosen.

A bare identifier is a unit variant if the matched enum has a variant of that
name, and a binding otherwise. Against an optional of an enum, `?E` or
`? ?E`, the matched enum is `E`, looked for through the optionals, so
`Red` against a `? ?Color` is the variant `Color.Red`, matching a value
that holds it. A binding in a `match` arm or `if let` pattern
that is never used is an error (`_` discards a value), and so is an
unreachable arm (see [Checking exhaustiveness](#checking-exhaustiveness)).
The same holds
for the error binding of `catch (e)` and `errdefer (e)`, which can be left
out (9.4, 9.6). The rule covers only these bindings: an unused local, `let`
destructuring name, `for` variable or parameter, the parameter of a
block argument (5.15) included, is not an error. Together
these catch a misspelled variant that becomes a binding, with or without a
guard. An arm with alternative patterns `p1, p2` that binds a name is
`binding-in-alternative`, reported once, at its first name. No name in
such an arm is also `unused-binding`, and the arm still sees each as a
binding of the matched value. Writing `.Variant`
always names a variant.

Against an optional, as in `if let`, an identifier matches a non-null value
and binds it with type `T`; `null` matches the empty optional. Any other
pattern except `_` matches a non-null value whose inside matches it, so
`if let ((k, v) = pairs.pop())` destructures an optional tuple. So
`match (opt) { null => ..., v => ..., }` is exhaustive, and so is
`null` together with a tuple pattern whose elements match anything.

### Checking exhaustiveness

Exhaustiveness is decided by the procedure below, whose work is counted and
limited, so that every compiler accepts the same matches.

Each pattern is first put in *normal form*, by the type it is matched
against:

- `_` is the *wildcard*, and so is a binding, except against an optional
  type;
- against `?T`, `null` is the constructor *null*, and any other pattern `p`
  except `_` is the constructor *some* with one sub-pattern: `p` in normal
  form against `T`, where a binding becomes the wildcard;
- against an error union, `ok(p)` and `err(p)` are the constructors *ok* and
  *err*, each with the sub-pattern `p`;
- against a tuple type, a tuple pattern is the type's one constructor, with
  one sub-pattern per element;
- against an enum, a unit or payload variant, with or without a payload
  binding, is a constructor with no sub-patterns, and a value variant is a
  constructor with one sub-pattern: the `p` of `V(p)` in normal form
  against the variant's type, and the wildcard for `V`;
- against `bool`, `true` and `false` are constructors with no sub-patterns;
- against an integer type, `char` or a floating-point type, a literal `v`
  is the *interval* `v..=v`, and a range `a..=b` the interval of the values
  from `a` to `b`;
- against any other type, a literal is a constructor with no sub-patterns.

Each alternative of an arm without a guard is a *row* of one pattern; an
arm with a guard gives no row. The rows, in the order of the arms, form a
matrix `P`. The `match` is exhaustive when `U(P)` is false, where `U` is
defined on a matrix whose rows all have `n` patterns (the *columns*):

1. If `n` is 0, `U(P)` is true when `P` has no rows, and false otherwise.
2. Otherwise, let `S` be the set of constructors that head a row of `P` (the
   first pattern of the row, when it is not the wildcard). `S` is
   *complete* when it holds every variant of an enum (never, outside its
   module, of an `@extensible` enum, 4.7), both `bool` values, *null* and
   *some*, *ok* and *err*, the constructor of a tuple type, or, for an
   integer type or `char`, intervals that together hold every value of the
   type. For any other type, `S` is never complete.
3. If `S` is complete, `U(P)` is true when `U(spec(c, P))` is true for some
   constructor `c` of `C`. `C` is `S`, except for an integer type or `char`,
   where `C` is the fewest intervals that divide the type's values so that
   each interval of `S` is a union of some of them. Every `U(spec(c, P))`
   is evaluated, whatever the others give.
4. Otherwise, `U(P)` is `U(default(P))`.

`spec(c, P)` keeps, in order, each row whose first pattern is `c`, or for an
interval `c` an interval that holds `c`, replacing that pattern by its
sub-patterns; and each row whose first pattern is the wildcard, replacing it
by one wildcard per sub-pattern of `c`. It drops the other rows.
`default(P)` keeps the rows whose first pattern is the wildcard, without
that pattern.

Each evaluation of `U` on a matrix of `r` rows is `r + 1` steps of *work*.
When the work of a `match` exceeds 1,000,000 steps, the `match` is an error
(`match-too-complex`), reported on the line of `match`, and its
exhaustiveness is not reported. Splitting a `match` into nested ones, or
replacing arms that list many combinations by one `_` arm, reduces the
work.

An arm is *unreachable*, an error, when one earlier arm without a guard
covers it: each alternative of the arm is covered by an alternative of that
one earlier arm. A pattern is *total*, and matches every value, when in
normal form it is the wildcard, or a constructor or interval that alone is
a complete set (step 2 above) and whose sub-patterns are all total: `(x,
_)` against a tuple type, the variant of an enum of one variant, or
`0..=255` against `u8`. A pattern `p` covers `q` when, in normal form, `p`
is total, or both have the same constructor (for intervals, `q`'s interval
lies within `p`'s) and each sub-pattern of `p` covers the matching
sub-pattern of `q`. Intervals are compared by the constant values of their
bounds, for integer, `char` and float ranges alike. So an arm after `_` is
unreachable, and so is one after a binding against a type that is not
optional, after `(x, _)` against a tuple, or `3` after `1..=5`, or
`0.5..=1.0` after `0.0..=2.0`; but a `null` arm after a binding against
`?T` is not, since the binding matches only non-null values. Nor is a `_`
after several arms that together name every variant, or any arm covered
only by several earlier arms together.

A `match` with a pattern in error, such as a variant its enum does not have
(`unknown-member`), a pattern of another type (`type-mismatch`) or a name in
an arm with alternative patterns (`binding-in-alternative`), is not checked
for exhaustiveness or unreachable arms: only the pattern's error is
reported.

## 6.7 Return

`return expr;` returns from the enclosing function. `return;` returns from a
`void` function, and returns success from a `void ! E` function (9.2).

In a function whose result type is not `void` or `void ! E`, the end of the
body must not be reachable.
It is unreachable after `return`, `fail`, `break`, `continue`, a statement
that calls a function whose result type is `never` (3.2) anywhere it
always evaluates the call: as the statement itself, as the initializer of a
`let`, or nested in an expression of it, as in `log(fail_now());`, but not
inside a function literal, on the right of `??`, in a `catch` handler, or in
a branch of an `if` or `match` expression; and after a `while (true)` loop with no
`break` out of it (the condition written as the literal `true`, possibly
in parentheses: `while ((true))`); after a block, a plain `{ ... }` or an
`unsafe { ... }`, whose end is unreachable; after an `if` or an `if let`
with an `else` whose every branch ends unreachably; and after a `match`
whose every arm does. Parentheses around an expression change nothing
here. A jump inside a block argument (5.15) ends only that run of
the block, so it makes nothing after the call unreachable. A reachable end is an error, reported at the function's closing
brace.

## 6.8 Defer

```c
fn copy(src: str, dst: str) void ! IoError {
    let a = unsafe { c.fopen(...) };
    defer unsafe { _ = c.fclose(a); }
    ...
}
```

`defer` schedules a statement to run when the enclosing block exits, by any
path. The block's deferred statements and the destruction of its locals
happen in one reverse order (see [7.8](07-memory.md#78-destruction)): with
`let a = ...; defer d; let b = ...;`, the block exits by destroying `b`,
running `d`, then destroying `a`. So a deferred statement sees exactly the
locals declared before it. For the move analysis (7.2), a deferred statement
runs at every exit of the block, so a use in it of a local that was moved
after the `defer` is an error (`use-after-move`), reported at that use. A
deferred statement may itself move a local declared before it, implicitly
or with `move` ([5.14](05-expressions.md#514-move-expressions)), as in
`defer pool.give_back(move conn);`: the local is moved at each exit at
which the statement runs, and is not destroyed there. Definite assignment
(4.1) uses the same flow analysis, so a local that a deferred statement
reads must be assigned at each exit at which it runs, not at the `defer`:
`var n: i32; defer log(n); n = count();` is valid when every exit of the
block after the `defer` comes after the assignment. In the same way, a
deferred statement is inside its block for the rules of 7.3: what it uses
is used at every exit at which it runs.

A deferred statement cannot leave the deferring block in any way: it cannot contain
`return`, `break`, `continue`, `fail` or `try` that would leave it, including
`return` and `fail` used as expressions after `??` and `catch`, except inside
a function literal; a `break` or `continue` of a loop or of a block argument
(5.15) inside the statement does not leave it. Errors in cleanup are handled inside the statement, with
`catch` or `_ =`: `defer w.flush() catch (e) log.warn("flush: {}", e);`.
The same applies to `errdefer`.

Each deferred statement and the destruction of each local is compiled once
per block, not once per exit: the exits of a block share its cleanup code,
so that code grows with the size of the block, not with the number of exits
times the number of locals. This paragraph is informative.

Owned types with `drop` usually make `defer` unnecessary; `defer` is for
one-off cleanup. `errdefer` runs only when the function returns an error (as
defined in
[9.6](09-errors.md#96-cleanup-on-errors-errdefer)).

## 6.9 Expression statements

An expression statement is a call, an optional chain whose last operation
is a call (5.5), a `spawn` (11.2), any expression after `try` (9.3), or any
expression followed by `catch` or `??` with a handler: `f();`,
`s.start?.show();`, `xs.each() do (x) { ... };`, `try ch.send(job);`, `try r;`, `o ?? return;`. If its
type is neither `void` nor `never`, the value must be used or explicitly
discarded with `_ = f();`. Ignoring an error is therefore always visible. Other expressions, including `if` and `match` expressions,
are not statements; their statement forms are used instead. The body of
an arm of a `match` statement (6.6) or a `select` (11.5) is held to the
same rule.

A statement that begins with `unsafe` is an `unsafe` block statement (6.10),
and one that begins with `match` is a `match` statement (6.6). An expression
statement, or the final expression of a block with a value, that begins with
an `unsafe` or `match` expression must be parenthesized.

## 6.10 Unsafe blocks

`unsafe { ... }` permits the operations listed in
[13.1](13-c-interop.md#131-unsafe). An `unsafe` block used as an expression ends
in an expression, after any statements, and has that expression's value:

```c
let p = unsafe { c.malloc(64) };
let n = unsafe { counter += 1; counter };
```

Only this block and the block body of a `match` arm (6.6) have a value;
`if` and other blocks are statements, and the `if` expression
`if (c) a else b` and the `match` expression (see
[5.12](05-expressions.md#512-conditional-expressions)) cover choosing
between values.

## 6.11 Select

`select { ... }` waits for one of several operations, such as receiving from a
channel, to complete. It is defined in
[11.5](11-concurrency.md#115-select).
