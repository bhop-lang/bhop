# 7. Memory model and ownership

This chapter defines how values are copied, moved, passed, shared and
destroyed. An owning value is responsible for its own storage. A scoped
reference (7.10) gives temporary access to that storage without
owning it. Shared ownership uses immutable counted handles (3.5). Mutable
application state belongs to a controlling task (chapter 11).

Parameters have the meaning of values: a callee sees its arguments' values
as they were at the call, and its changes to a `mut` parameter are the
argument's new value when the call returns. The spec also fixes the cost:
an argument that is a place is passed by reference, not copied, and a
result is built where the caller keeps it (7.3, 7.6). What makes passing by
reference indistinguishable from passing by value is that the places a call
is given never overlap where one of them is changed; where they would, the
compiler copies a plain value or reports an error (7.3).

There are no run-time checks of access. Safety comes from rules checked
within one function:

- a value is used only while it is initialized: moves are tracked (7.2);
- the places a call is given do not overlap where one of them is changed
  (7.3);
- a value of a parameter-only type (3.6) exists only as a parameter, so it
  never outlives the call that made it;
- an explicit local lexical reference is valid only within its block (7.10).

## 7.1 Copies

A value of plain type is copied bitwise on assignment, on being passed to a
`move` parameter, and on being returned. A value of a counted type (3.1) is
copied by copying its handles and retaining their objects (7.8). Other
values are never implicitly copied; `.clone()` copies them when the type
declares it.

## 7.2 Moves

Without `move`, consuming a place copies it (7.1); if the type is owned (or a
type parameter not constrained by `Plain`), it is not copied implicitly and
must be moved explicitly with `move e`
([5.14](05-expressions.md#514-move-expressions)) (`missing-move-marker`).
`move e` ends the place `e` and gives its value, whatever its type: it moves
an owned value, hands a counted value's handles over, and copies a plain one.
Fresh temporaries (such as `List[i32].new()` or a function call result) have
no source binding to end and move without `move`. Method receivers of
`move self` methods, `once fn` callees, and `shared fn` captures also move
without a written `move` marker (mirroring `mut self` receivers). After a move,
the source binding is uninitialized and cannot be read until assigned again
(`use-after-move`):

```c
var a = List[i32].new();
let b = move a;         // a is moved into b
a.push(1);              // error: a was moved
a = List[i32].new();    // ok: a is initialized again
a.push(1);              // ok
```

The compiler tracks moves within each function using flow analysis, along
the paths of its control flow. If a value is moved on some paths but not
others, it is treated as moved after the paths join. Code that no path
reaches, such as statements after a `return`, has no move errors. The
analysis is local to the function and needs no information from other
modules.

### Moving out of places

A value can be moved out of a local binding, as a whole, or out of a *part*
of an *owned local*: a field of a struct or an element of a tuple, at any
depth through fields and tuple elements, as long as neither the local's
type nor the type of any struct on the way has a `drop` method (7.8). The
owned locals are `let` and `var` locals, `move` parameters, `move self`
receivers, block parameters that their block type declares `move` (5.15),
and the bindings of a `match`, `if let` or `for` over a value
they own (7.4), which are mutable only when written `mut`, as a `var` is.
Moving a part out needs no mutable local, since a move is not a mutation.
After a part is moved out, the local is *partially moved*: that part, and
anything within it, cannot be used until it is assigned again, which a
mutable local allows; the local as a whole cannot be read, passed, moved,
captured or matched; and its other parts can be used as before. When its
scope ends, only the parts left in it are destroyed, in the order of 7.8.
As for whole moves, a part moved on some paths but not others is treated as
moved after the paths join.

```c
fn split(d: move Doc) List[Block] {
    let title = d.title;          // str: copied
    let blocks = d.blocks;        // List: moved out; d is partially moved
    log(title);
    return blocks;                // d's other fields are destroyed here
}
```

A value cannot be moved out of an element of an array, a `List` or another
collection, out of a part of a value whose type has a `drop` method, out of
a read or `mut` parameter, out of a binding that refers to a part of a place
(7.4), out of a block parameter not declared `move`, or out of anything
reached through a handle
or a `Box` (`*s`, `*b` and their parts), because that would leave the place uninitialized
(`move-out-of-place`). An optional chain and an asserting unwrap reach the
payload in place (5.5), so this holds through them too. Instead use:

```c
let items = take(mut obj.items);         // moves out, leaves the zero value
let old = replace(mut obj.items, other); // moves out, puts other in
swap(mut a.left, mut a.right);           // exchanges two places
```

`take`, `replace` and `swap` are predeclared functions, which a module may
hide like other predeclared names
([4.1](04-declarations.md#scopes-and-shadowing)):

```c
fn take[T](x: mut T) T { ... }                  // returns x, leaving its zero value
fn replace[T](x: mut T, v: move T) T { ... }    // returns x, leaving v in its place
fn swap[T](a: mut T, b: mut T) { ... }          // exchanges a and b
```

They take any mutable place (6.2). Like `share` and `unshare` (7.7), they
are built in: their type argument is the type of their first argument and
is not written (5.10). `take` requires a type with a zero value
(`no-zero-value`, see [4.1](04-declarations.md#initialization)). No zero
value is known for a type parameter, whatever its constraints, so `take` of
a place whose type has a zero value only if a type parameter has one, such
as `T`, `[2]T` or `(T, i32)`, is an error in the generic definition itself,
reported at the call (`no-zero-value`), before any instantiation; use
`replace` there. `?T` and `List[T]` have zero values whatever `T` is. The
two places given to `swap` must not overlap (7.3): two elements of one
`List` are exchanged by the list's own `swap(i, j)`.

### Last-use moves

A counted value (3.1) that is copied out of an owned local (above), as a
whole, at its *last use* is moved instead, avoiding a retain and release
pair. Every implementation does this, so that performance is predictable. A
copy is any of the ways of moving in 7.2 applied to such a value: assigning
or binding it, putting it in a literal, passing it to a `move` parameter,
returning it, or capturing it in a `shared fn` literal. Passing it to a read
or `mut` parameter is not a copy.

A copy of a local `x` is its last use when no path from the point just after
the copy reaches a use of `x` without first passing an assignment to `x`.
The uses of `x` are:

- a read, pass, copy or move of `x` or of a part of it, or an assignment to
  a part of it, also in a later iteration of an enclosing loop;
- an argument of the same call that is fixed before the copy and overlaps
  `x` (7.3), which the call uses until it returns;
- a deferred statement (6.8) that names `x`, at each exit from its block;
- an outstanding lexical loan (7.10) of `x` or any part of it, through the
  end of the loan. A permitted copy during that loan must not transfer the
  original owner's storage, even if later accesses use only a reference.

Destroying `x` at the end of its scope is not a use. Inside an expression,
"after" follows the evaluation order of 5.1, so in `f(x, x)` with two
`move` parameters the second argument is the last use, and with a read
first parameter neither is. This is a liveness fact over the function's
control flow, computed by the same flow analysis as moves.

`move x` (5.14) makes any use of such a value a move, last or not, and ends
`x` there, so that a later use is `use-after-move`. It also moves a part of
an owned local, which a last use never does.

On a path through a last use, `x` is moved, and the end of its scope
releases nothing. The only visible effect is the one a move would have: an
object may be destroyed when the destination is released, before `x`'s
scope ends, and `unshare` (7.7) may find the handle to be the last one.

## 7.3 Parameters and arguments

A parameter has one of three modes (4.2):

| Mode | Written | Meaning |
|---|---|---|
| read | `x: T`, `self` | the callee sees the argument's value as it was at the call |
| mut | `x: mut T`, `mut self` | the callee's changes are the argument's new value when the call returns |
| move | `x: move T`, `move self` | the callee owns the value |

These are meanings, not mechanisms. The spec also guarantees the mechanism,
because programs depend on its cost:

- An argument that is a place (below) given to a read parameter is passed
  by reference and never copied, unless 7.3 "Overlap" makes it a copy.
- A place given to a `mut` parameter is changed in place, unless "Overlap"
  makes it a copy.
- A result is built directly in the caller's destination (7.6).

A by-reference parameter therefore never overlaps another parameter of the
same call that the callee may change, nor anything the callee can reach in
another way, and a backend may rely on that.

### Places

A *place* is:

- a local, a parameter or a block parameter;
- a field of a place, or an element of a tuple place (`p.x`, `t.0`);
- an element of a place that is a built-in sequence: an array, a `List`, a
  slice or a view (`a[i]`, `m[i, j]`), with any index expressions;
- `*b` of a place `b` holding a `Box[T]`;
- `*s` of a place `s` holding a `shared T` or `shared dyn I`, and its
  fields and elements (`(*s).x`), which are read-only places;
- `*r` of a place `r` holding a scoped reference `&T` or `&mut T` (7.10),
  and its fields and elements (`(*r).x`), which are read-only for `&T` and
  mutable for `&mut T`;
- the payload or binding that a `match`, `if let` or `for` refers to (7.4).

A place's *path* is its root followed by the field and tuple-element names
on the way, with one mark "some element" for each indexing and one mark
"behind" for each `*`; a place reached
through a binding of 7.4 has the path of the part it refers to. Two places
*overlap* when the path of one is a prefix of the path of the other. So
`p.a` and `p.b` do not overlap, `p` and `p.a.x` do, and `xs[i]` and `xs[j]`
do, whatever `i` and `j` are: all elements of one sequence count as one
place. A slice or view written as an argument (3.6) is the place of its
elements, `xs[some element]`. Paths continue through `*b` of a box and
`*h` of a handle: for `h: shared T`, `(*h).items` has the path
`h, behind, items` and overlaps `h`. A place reached through a handle is
read-only, so it conflicts (below) only with a `mut` or `move` operand
that overlaps it, such as the handle's own place: `f(mut h, (*h).items)`
conflicts, since `f` may replace `h`.

An expression that is not a place, such as a call, a literal or an
arithmetic expression, is a *value*.

### Fixing arguments

A call evaluates its receiver and its arguments from left to right (5.1).
An argument that is a value is evaluated into a temporary. An argument that
is a place is *fixed*: its index expressions are evaluated, and the place
is located, but it is not read. Then the call is made, and the callee reads
and changes the fixed places.

The places a call uses are its *operands*: the places given as its
receiver and arguments, each with its parameter's mode, and, for a function
literal or a block given to the call (7.5), every place of the enclosing
function's variables that the literal or block names: a variable, or a
part of one with its path, so that a block that uses only `p.a` has the
operand `p.a`, not `p`, and one that uses `xs[i]` has `xs[some element]`.
Each is a read operand when the literal or block only reads it and a
`mut` operand when it assigns it, changes it through a `mut` argument or a
`mut self` method, or moves it. In argument order these operands stand
where the literal is written, and those of a block after every argument,
so a literal written after a `move` operand that names the moved binding
is `use-after-move`, as any later operand is (below).

### Overlap

Two operands of one call *conflict* when they overlap and at least one of
them is `mut` or `move`. The places that one block or function literal names count as
operands of the call it is given to, not as operands of each other: a
block may read `xs.len()` and write `xs[0]`, in order, as any code may.

A call nested in an argument of another call is made, and is over, before
the enclosing call is made, and its result refers to nothing (7.6). So its
read operands never conflict with the enclosing call's: `xs.push(xs.len() as i64)`
is valid. Its `mut` and `move` operands conflict with every operand of the
enclosing call that is fixed before it and overlaps them: in
`f(mut xs[i], g(mut xs))`, `g` could move the elements of `xs` that
`xs[i]` has located. Such a conflict is always `overlapping-arguments`,
reported at the nested call's operand, whatever the types: copying cannot
resolve it, since the place a copy would be written back to may be gone.
It is reported once: in `h(xs, eat(xs))` with `eat(v: move List[i64])`,
the move is not also `use-after-move`.

An assignment evaluates its right side before it fixes its left place
(6.2), so its right side is not nested in it and no conflict arises
between them: `xs[i] = f(mut xs);` and `x = bump(move x);` are valid.

A conflict between two operands of the same call is resolved by copying
one of them (7.1), which is what implicit copying means and costs no more
than the copy. An operand *can be copied* when it is passed by reference,
holds a plain or counted value and is not a slice or view. The first of
these rules that applies decides:

- The read operand, if it can be copied, is copied when it is fixed:
  `fill(mut a[..], a[2])` for `a: [4]i64` copies `a[2]` and is valid.
- Otherwise the `mut` operand, if it can be copied, is copied into a
  temporary when it is fixed and copied back after the call. So
  `f(mut h, (*h).items)` for `h: shared T` copies `(*h).items` by the first
  rule when it can be copied, and otherwise copies the handle `h`, whose
  original then keeps the old object alive during the call. Of two conflicting `mut` operands, the one copied is
  the later one; so, among several, each that conflicts with an earlier
  one is copied. When the later one cannot be copied, the conflict is not
  resolved by copying the earlier one: it is the error below.
- A place that a block or function literal given to the call names is
  never the copied operand, since the block or literal uses it in place
  when it runs (7.5); only the other operand of the conflict may be
  copied. So `f(mut x) do () { x = 7; }` is `overlapping-arguments`
  whatever the type of `x`: the place the block writes is the later `mut`
  operand, which cannot be copied.
- Otherwise it is an error (`overlapping-arguments`), reported at the
  later operand. The program is written so that the operands do not
  overlap: by cloning one, by moving a value out with `take` and putting it
  back, or with a method that does both changes, such as a `List`'s
  `swap(i, j)`.

A copied `mut` operand never overlaps a later `mut` operand passed by
reference: that is `overlapping-arguments`. So `f(mut xs[0], mut xs)` with
plain elements is an error, since writing the copy of `xs[0]` back after
the call would give another result than changing `xs` in place, while a
copied `mut` operand that overlaps only earlier operands is valid. The
copies are written back after the call in argument order, so a later one
overwrites an earlier one. Each copy-back locates its place again with
the index values computed when it was fixed: the callee may have resized a
sequence, and an index that is then out of range traps
(`index-out-of-bounds`, 5.7).

```c
// fn add_like(xs: mut List[Doc], d: Doc) reads d and changes xs
fn demo(p: mut Pair, xs: mut List[Doc], ns: mut List[i64]) {
    move_to(mut p.left, p.right);       // disjoint fields: no conflict
    ns.push(ns[0]);                      // ns[0] is a plain i64: copied
    add_like(mut xs, xs[0]);             // error: overlapping-arguments
    xs.push(xs[0].clone());              // ok: the clone is a value
    combine(mut ns[0..2], ns[2..4]);     // error: slices are never copied
}
```

An argument for a `move` parameter written without `move`, whose value is
plain or counted, is a copy (7.1), and counts as a read operand:
`change_eat(mut n, n)` is valid. Moving an owned element out, as
`xs.push(xs[0])` would for owned elements, is `move-out-of-place` (7.2);
as a `move` operand it also overlaps the receiver, a `mut` operand, which
is `overlapping-arguments` (below), and both are reported, being two
rules (docs/diagnostics.md).
Any other `move` operand, an owned value or a written `move e` of any
type (which ends its place, 5.14), ends its place (7.2), and conflicts
with every operand that overlaps it; no copy resolves that conflict, since
the place is ended. The one exception is an operand
after it in argument order that names the moved binding or a part of it:
the binding is already moved there, so that is `use-after-move` (7.2), and
only that is reported. `f(move x, move x)` and `f(move x, x.name)` are
`use-after-move`; `f(x.name, move x)` is `overlapping-arguments`.

### Module-level variables

A module-level `var` and a `task_local var` hold plain values (4.6). Given
to a read or `mut` parameter, such a variable is copied into a temporary
when the call is made, after every argument is evaluated, and for `mut`
copied back after the call, since the callee, and a call nested in another
argument, could also name it directly: in `k(g, h())`, where `h` assigns
`g`, `k` sees the value `h` left. As the operand of a `match`, an `if let`
or a `for` (7.4), such a variable is copied when the statement begins, the
bindings refer to the copy, and a `mut` operand (`for (mut x in g)`) is
copied back when the statement ends, however it ends. A `once let` is read-only and counted or
plain, and is passed by reference.

## 7.4 Bindings of `match`, `if let` and `for`

A `match`, an `if let` or a `for` over a place binds names to parts of it
without copying them. Its operand is treated as an operand of a call whose
block is the arm or loop body:

- `match (e)`, `if let (p = e)` and `for (x in e)` make the place `e` a read
  operand. A binding is the part's value as it was when the arm or
  iteration began, and refers to that part.
- `match (mut e)`, `if let (p = mut e)` and `for (mut x in e)` make it a
  `mut` operand. A binding is a mutable place, and the body changes the
  part in place.
- `match (move e)`, `if let (p = move e)` and `for (x in move e)` move `e`.
  The bindings own their parts, as locals do, so an arm or body may move
  them out (6.6); only the operand decides this, never an arm. `e` is
  moved when the statement begins, so a use of it in an arm or the body
  is `use-after-move`, and not also `overlapping-arguments`.
  `match (mut move e)`, `if let (p = mut move e)` and
  `for (mut x in move e)` make those bindings mutable, as a `var` is.

The places of the enclosing function's variables that the arm or body
names, each a variable or a part of one with its path, are operands of the
same "call", read or `mut` as for a block (7.3). So an arm that writes the
place it matches, or a loop body that pushes to the list it loops over, is
a conflict: when
the matched operand holds a plain or counted value and is not a slice or
view, it is copied when the statement begins, and the bindings are parts
of the copy, so a loop runs over the operand's value as it was when the
loop began; otherwise it is `overlapping-arguments`. A copied `mut`
operand is copied back to its place when the statement ends, however it
ends, by `return`, `break`, `fail` or `try` included, as a copied `mut`
argument is copied back after its call (7.3).

An arm or body is a block only for this rule, except the body of a `for`
over a value of a declared type, which is a block argument (6.5).
Everything else in it, moves
included, follows the flow analysis of the enclosing function: an arm may
move a variable of the enclosing function, and a loop body that moves one
is `use-after-move` on the next iteration. Only a block argument (5.15)
and a function literal (5.11) cannot move a variable they use
(`move-out-of-place`).

```c
fn bump_all(xs: mut List[Counter]) {
    for (mut c in xs) { c.n += 1; }           // in place
}

fn grow(xs: mut List[i64]) {
    for (x in xs) { xs.push(x); }             // error: overlapping-arguments
}
```

An operand that is a value is a temporary that the bindings own, as with
`move`.

A binding is a place, so passing it on passes the part by reference. A
binding cannot be moved out of when it refers to a part of a place
(`move-out-of-place`); an owning `match` moves the operand instead.

## 7.5 Blocks and function literals

A block (5.15) and a function literal given to a `fn` parameter (5.11) run
during the call they are given to, and may use the enclosing function's
variables. The places of those variables that the block or literal names,
each a variable or a part of one with its path, are operands of that call
(7.3), so the callee, the block and the other arguments never see a place
change under them.

```c
fn tally(m: mut Map[str, u64], words: []str) {
    for (w in words) {
        m.upsert(w, 0) do (mut n) { n += 1; };      // one lookup, changed in place
    }
    var total: u64 = 0;
    m.each() do (k, n) { total += n; };        // total is a mut operand
    m.with("the") do (n) {
        m.remove("a");                          // error: m is the receiver of with
    };
}
```

A block parameter is a place, given by the callee under 7.3 like any
argument: `do(T)` receives it as a read parameter would, `do(mut T)` as a
`mut` one, and `do(move T)` owns it. So a collection passes an element to
a block without copying it, and the block may change it in place when the
block type says `mut`.

A block and a `fn` value cannot be stored or returned (3.6), so neither
outlives the call. A `shared fn` literal (5.11) copies or moves what it
uses when it is made, and refers to nothing of the enclosing function
afterwards.

## 7.6 Results

A function returning a storable type returns a value that refers to nothing
the function was given: a result is a new value, made by copying, cloning or
moving. A function returning a scoped type may return references derived from
its borrowed parameters under the boundary rules of 7.10. In either case, the
result is built directly in the place where the caller puts it: the
destination of a binding or assignment, the temporary of an argument, or
the caller's own result.

Reading an element of a collection out by name is therefore a copy (plain)
or a written clone or move (owned). To work on an element without copying
it, a collection passes it down to a block: `m.with(k) do (v) { ... }`
reads it in place, and `m.upsert(k, v0) do (mut v) { ... }` changes it in place
(see the standard library, [std 3](../docs/std.md)). Indexing a built-in
sequence is a place (7.3), so `f(xs[i])` and `f(mut xs[i].count)` need no
block.

## 7.7 Sharing

`share(v)` moves `v` into a new immutable object on the heap and gives a
handle to it, a `shared T` (3.5). Handles are copied by retaining; the
object is destroyed when its last handle is released (7.8). Reference
counts are atomic, so a handle may be copied to any task. Formation requires
`T: Send`, checked structurally (`shared-value-not-sendable` at `v`): immutable
sharing cannot conceal task or scope authority. An unconstrained generic `T`
does not prove this requirement (11.2).

`unshare` is the predeclared, built-in function
`fn unshare[T](s: move shared T) T`, whose type argument is not written
(5.10). It gives a `T`: when `s` is the last
handle, the object's value is moved out and the object freed; otherwise the
value is cloned, which requires `T: Clone` (`constraint-not-satisfied`),
and `s` is released. Together, `share` and `unshare` give copy-on-write: a
large value kept in a `shared T` is copied only when it is changed while
another handle exists.

```c
fn append(doc: move shared Doc, line: str) shared Doc {
    var d = unshare(doc);             // moved out when doc was the last handle
    d.lines.push(line);
    return share(d);
}
```

Nothing reached through a handle can be written by safe code, including nested
fields and collection elements. No public synchronization type supplies an
interior-mutation exception (chapter 11). Unsafe/C FFI is an explicit trust boundary.

## 7.8 Destruction

When a binding goes out of scope, its value is destroyed, unless it was
moved. To destroy it earlier, move it into a discard: `_ = move file;`
destroys the value at the end of that statement, as a temporary (5.1,
5.14), and `file` is moved from then on, so the end of its scope destroys
nothing. Values are destroyed in reverse order of declaration, which is
also the order in which a block's deferred statements run, interleaved
with its locals (see [6.8](06-statements.md#68-defer)). A struct's fields
are destroyed in reverse order of declaration after its own `drop` method
(if any) runs. Every aggregate follows the same rule, last first:

- the elements of an array and of a tuple are destroyed in reverse order;
- an enum's `drop` (if any) runs first, then its payload's fields in reverse
  order;
- a `List` and a `Deque` destroy their elements from the last index to the
  first (for a `Deque`, from the back to the front), a `Set` its elements
  from the last inserted to the first, and a `Map` its entries from the
  last inserted to the first, for each entry the value and then the key;
  `truncate` and `clear` destroy the removed elements in the same order;
- in `pkg/collections`, a `SortedMap` destroys its entries (the value, then the key) and a
  `SortedSet` its elements from the greatest to the least, and a
  `PriorityQueue` its elements from the last index of its array to the
  first, as `clear` does;
- a `Box` destroys its value;
- a distinct type is destroyed as its underlying type.

### Drop methods

```c
struct File { fd: i32; }
fn File.drop(mut self) {
    unsafe { _ = c.close(self.fd); }
}
```

A type with a `drop` method is moved rather than copied (see
[3.1](03-types.md#31-type-kinds)). `drop` is called exactly once for each
value, and it cannot be called directly, nor named as a function value
(`T.drop`) (`drop-called-directly`). Only structs, and enums that are not
C-style, may declare `drop`, and only as exactly `fn T.drop(mut self)`: no
other parameters, no result and no type parameters of its own. Any other
`drop` is an error (`drop-not-allowed`), including one on a union, a
C-style enum or a distinct type; a distinct type of an owned type is
destroyed as its underlying type.

### Counted objects

A counted object, the object behind a `shared T`, `shared dyn I` or
`shared fn`, or the buffer of a `str`, is destroyed when its last handle is
released. Destruction is prompt: the object is destroyed by the release
that ends its last handle, in the task that releases it.

When releasing a field, an element or an entry destroys the object it
refers to, that object is destroyed completely before the next field,
element or entry, as if destruction were recursive. With
`struct Obj { a: R; child: ?shared Obj; b: R; }`, destroying an `Obj`
destroys `b`, then the whole child object if this was its last handle, then
`a`. Destroying a long chain of objects, a `Box` chain or the indirect
fields of an enum (4.4) must not overflow the stack, so implementations
keep this order without using the call stack, with a stack of pending
objects on the heap or by reversing pointers through the dying objects.

## 7.9 Implementation notes

This section is informative.

- A read or `mut` operand is passed as a pointer to its place. The checks
  of 7.3 make that pointer exclusive for a `mut` parameter and unchanged
  for a read one for the whole call, so the callee may keep values read
  through it in registers, as a C compiler may with `restrict`.
- A result is returned through a pointer to the destination, as C ABIs do
  for large structs; a plain result that fits in registers is returned in
  them.
- A block is passed as a function pointer and a pointer to the enclosing
  frame. A block that exits other than by falling off its end or
  `continue` writes the exit to the frame and returns `false`; the call
  that was given the block reads it when the callee returns (5.15).
- Each counted object has a header with an atomic count and a type
  descriptor for its destruction. Plain and owned values have no header.

## 7.10 Scoped references and reference-bearing structs

A *scoped reference* (`&T` for shared read access, `&mut T` for exclusive
mutable access) gives temporary, non-owning access to a place for the
remainder of the enclosing lexical block. A struct (or other composite type)
that transitively contains a scoped reference has the **scoped** kind (3.1).
There are no lifetime parameters, lifetime bounds or lifetime variance.

Soundness rests on one structural invariant:

- **Declaration-order outlives.** Every local binding and parameter has a
  stack order fixed at its declaration, and destruction is strictly reverse
  declaration order (7.8). Because a scoped binding is initialized at its
  declaration, can never be reassigned in whole or in its reference fields,
  can never be stored in heap or outer storage, and can only be returned from
  a function using that function's borrowed inputs, every reference held by a
  live scoped value always points to storage declared strictly earlier than
  the binding that holds it.

### Creating and using references

`&x` creates a shared read reference of type `&T`; `&mut x` creates an
exclusive mutable reference of type `&mut T`.

- **Eligible referents.** `x` must name a local binding or parameter
  (including `self` / `mut self`), or a place reached from one by field,
  tuple-element, index, unwrap, `Box`, `shared` or reference projections
  (`lexical-reference-use` otherwise). Temporary expressions cannot be borrowed
  directly. `&mut x` requires a mutable place (`mut-of-immutable` otherwise).
  A path through a `shared` payload or read reference is read-only.
- **Projected loans.** A loan reserves the selected path, using the prefix
  overlap rule of 7.3. An unwrap selects the payload. For example, borrowing
  `(*b).left.x` permits access to `(*b).left.y`, but prevents replacing `b`
  or `(*b).left`. Different indices do not establish disjointness. Borrowing
  through a shared handle protects that handle, not other handles to the same
  object, and does not itself increment the reference count.
- **Lexical duration.** A loan begins at the `&` / `&mut` expression. A
  binding retains its loans until execution leaves its enclosing lexical
  block, even after its last use. A reference passed only as a call operand
  is fixed through the call (7.3); a scoped result can extend that reservation
  as described below.
- **Alternative results.** A scoped `if` or `match` result retains the union
  of the loans of its value-producing branches. Alternatives do not borrow
  simultaneously: two arms may each yield `&mut x`. No result may retain a
  loan of a pattern binding or a local declared inside its arm
  (`lexical-reference-use`).
- **Borrow conflicts.** While an exclusive (`&mut`) loan of a place is active,
  any other access overlapping that place—read, write, move, destruction or a
  second borrow—is `lexical-borrow-conflict`. While a read (`&`) loan is
  active, mutation, move, destruction or an exclusive borrow of an overlapping
  place is `lexical-borrow-conflict`; additional reads and read borrows are
  allowed.
- **Reborrowing.** `&mut *r` or `&*r` reborrows through an existing reference
  `r` (or reference field `s.f`). The reborrow can select a further
  projection but cannot increase permission. An exclusive child suspends
  overlapping accesses through the parent; a read child prevents overlapping
  writes. On exit only the child's reservation ends. The parent continues
  to protect its original source throughout.
- **Dereference is a place.** `*r` and `*s.f` are places under 7.3 whose path
  begins at `r` / `s.f`. Calling `f(mut *r, mut *r)` or
  `f(mut *s.dst, mut *s.dst)` is therefore rejected as `overlapping-arguments`.
  A value cannot be moved out through `*r` (`move-out-of-place`, 7.2).
- **Restricted contexts.** A lexical loan cannot be created inside a
  `defer`/`errdefer` statement, a block that contains a `defer`/`errdefer`, a
  `shared fn` literal, or a task `scope`, nor may a `defer`, `errdefer` or
  task `scope` be introduced while a lexical loan is active
  (`lexical-reference-use`). No runtime access check is required.

### Reference-bearing (scoped) structs

A struct may declare fields of type `&T`, `&mut T`, or another scoped type,
with no field default (`lexical-reference-signature`). No lifetime parameter
is written on the struct. Scoped structs may declare methods and conform to
interfaces for static dispatch, but cannot define `drop`, cannot be erased to
`dyn I`, and are not `Send`.

```c
struct Writer {
    output: &mut StringBuilder;
    first: bool;
}

fn begin(output: &mut StringBuilder) Writer {
    return Writer{ output = output, first = true };
}

fn Writer.write(mut self, value: str) {
    if (!self.first) {
        (*self.output).push(",");
    }
    (*self.output).push(value);
    self.first = false;
}
```

Scoped values obey five rules that preserve declaration-order outlives and
exclusivity:

1. **Initialization at declaration.** Every local binding (`let` or `var`) of
   a scoped type must be initialized at its declaration statement; deferred
   initialization (`var w: Writer;`) is `lexical-reference-use`.
2. **No whole-value or reference-field reassignment.** Once initialized, a
   scoped binding cannot be reassigned as a whole (`w = other`), nor can any
   reference field or scoped sub-field be assigned (`w.output = other`), nor
   may a scoped place be passed to `swap`, `replace` or `take`
   (`lexical-reference-use`). Ordinary non-reference fields on a `var` binding
   or `mut` parameter remain mutable (`self.first = false;`).
3. **Transitive kind and no escaping storage.** Any struct, tuple, enum,
   array, optional or error union containing a scoped type is itself scoped
   and inherits all of these rules. Scoped types cannot be stored in heap or
   escaping storage (`List`, `Map`, `Box`, `shared`, module-level bindings,
   `const`, `shared fn` captures or `spawn`; `lexical-reference-use`).
4. **No implicit copies of exclusive references.** A scoped type is never
   implicitly copied by assignment or by 7.3's overlap copy-resolution. A
   reference field cannot be extracted by value out of a `mut` or read
   parameter; inside methods it is dereferenced (`*self.output`) or
   reborrowed (`&mut *self.output`).
5. **Downward flow.** A scoped value may be passed downward to callees by
   read (`w: Writer`), by `mut` (`w: mut Writer`, allowing mutation of
   non-reference fields and dereferencing of reference fields without
   reassigning `w` or its reference fields), or moved downward into a later
   binding in the same or an inner block or into a `move` parameter. A
   whole-struct move, whether explicit or implicit, transfers the original
   loans rather than borrowing the moved-from binding.

### Returning scoped values

A function or method may return a scoped type (`&T`, `&mut T`, or a scoped
struct/composite) without lifetime annotations, subject to three explicit
boundary rules:

1. **No escaping locals or call-scoped parameters.** Every reference stored in
   a returned scoped value must be derived from a scoped parameter of the
   function (`&T`, `&mut T`, or a scoped struct/composite) or from a `self` /
   `mut self` method receiver—never from a function-local variable, a `move`
   parameter, or an ordinary non-receiver call-scoped read or `mut` parameter
   (`lexical-reference-signature`). A non-receiver scoped parameter lends
   its referents, not its own storage. For example, given `p: &T`, returning
   `p` or `&*p` is allowed, but returning `&p` is not. Likewise, a scoped
   struct parameter `w` permits `&*w.out` through a reference field, not
   `&w.out` or `&w.count` into the parameter itself. A borrowed receiver
   can also lend its own storage. Returning a reference to module-level
   read-only (`const` / `let` / `once let`) data is allowed for `&T`.
2. **No borrowing from temporaries at the call site.** At any call whose
   result type is scoped, every `&` / `&mut` argument must name a place (a
   local, parameter, field projection or reborrow)—never a temporary
   expression such as `begin(&mut make_buf())` (`lexical-reference-use`). The
   caller must bind the value to a local first:
   `var buf = make_buf(); var w = begin(&mut buf);`.
3. **Conservative input provenance.** Without lifetime parameters, the caller
   treats a returned scoped value as borrowing *every* scoped / reference
   argument of the call until the caller's enclosing lexical block ends,
   preserving each argument's access mode: `&T` arguments incur read loans,
   and `&mut T` arguments incur exclusive loans. A borrowed receiver is also
   reserved in its declared mode: `self` for reading, `mut self` exclusively,
   even if the returned reference is read-only. These reservations include
   inputs not selected by the callee. Ordinary non-receiver, non-scoped
   arguments (such as `sep: str` or `offset: i64`) cannot feed the return and
   incur no lexical loan.

A function whose result type is scoped cannot be called in a context where the
result is discarded or stored outside a local binding initialized directly by
the call (or returned directly by an enclosing function obeying rule 1), nor
used as a first-class function value (`lexical-reference-use`). A call that
supplies the value of a `match` arm directly, including as the final
expression of a block arm, inherits the binding or return context of the
`match`.

### Scoped generic parameters

To pass a scoped struct into a statically dispatched generic function or
interface method without post-monomorphization checks, the generic declaration
marks the type parameter `scoped` (8.2, 8.4):

```c
interface RecordWriter {
    fn field_int(mut self, value: i64) void ! EncodeError;
}

interface RecordLayout[T] {
    fn visit_writer[scoped W: RecordWriter](value: T, writer: mut W) void ! EncodeError;
}
```

A `scoped` type parameter is checked once at its generic definition: it may
appear only as the whole type of a read or `mut` parameter, never as a result,
local, field, element or argument to a non-`scoped` type parameter, and values
of it cannot be assigned, moved, swapped, replaced or taken (8.4). Both
storable and scoped types may instantiate a `scoped` type parameter; ordinary
(non-`scoped`) type parameters accept only storable types.
