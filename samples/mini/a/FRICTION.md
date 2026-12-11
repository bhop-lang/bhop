# mini (a): friction log

Ranked by how much each one hurt. Each entry gives its class.

## 1. Interpreter frames overflow the main stack at about 400 calls (compiler)

```
fn Interp.eval(self, e: Expr, env: Map[str, Value]) Value ! Diag {
    match (e.kind) { ... seven arms ... }
}
```

bhopc's C gives `Interp.eval` a frame of 0x1458 bytes (5.2 KB, from
`objdump`). The parser's functions are 2 to 5.6 KB each, and
`Checker.infer` 2.5 KB. One mini call nests three `eval`s, so
`fn d(n: int) int = if n == 0 then 0 else 1 + d(n - 1); print d(500);`
panics with `stack-overflow` on the 8 MB main thread. The brief asks for
a few thousand calls. Frames look like the sum of every arm's temporaries,
not their maximum.

Workaround in `main.bhop`: run the program on a task with a 1 GiB stack.
Wanted: `run(prog) catch (d) { ... };`.

```
scope {
    let task = spawn (stack = 1 << 30) run(prog);
    task.join() catch (d) { return report(path, "runtime error", d); };
}
```

The cheatsheet doesn't mention `spawn (stack = n)`; it is in spec 11.1
(docs).

**Fixed** in bhopc: the temporaries of each arm are declared in a C block of their own, so gcc gives the arms one stack area. With gcc, `Interp.eval`'s frame went from 5,552 to 1,312 bytes; with clang, from 712 to 664. `run(prog)` now runs on the main thread, which holds about 2,100 nested mini calls with gcc and 4,100 with clang. 280 bytes of each frame are the by-value parameters `self`, `e` and `env`.

## 2. A table lookup on `self` blocks every `mut self` call after it (language)

```
let sig = self.fns.get(c.name) ?? return self.unknown_call(c);
if (c.args.len() != sig.params.len()) {
    self.error(...);                         // borrow-conflict: self is borrowed
    ...
for (i, a in c.args) { self.expect(a, sig.params[i]); }   // borrow-conflict
return sig.ret;
```

The checker holds the function table and the diagnostics in one struct,
the obvious shape. Reading a signature from `self.fns` and then reporting
into `self.diags`, or recursing with `mut self`, conflicts, because a
method call borrows all of `self`. I clone the signature
(`(...).clone()`, with `Sig: Clone`). Other ways out are worse: thread
`diags: mut List[Diag]` through every call, or store signatures in a
`List` and index it again on every use. Wanted: some way to say that
`error` touches only `self.diags`, or a borrow of `self.fns` that a
`mut self` call doesn't conflict with when the callee can't reach it.
Every compiler pass written as methods on a context struct will hit this.

## 3. `.Variant` inside a tuple under an expected optional (compiler)

```
fn punct(c: u8, next: u8) ?(Tok, usize) {
    match (c) {
        b'(' => return (.LParen, 1);         // missing-expected-type
```

With `(E, usize)` as the result type, `return (.A, 1);` compiles. With
`?(E, usize)` it is `missing-expected-type`. Spec 8.2 says an expected
tuple type gives each element its type, and spec 5.8 says `.Variant`
looks through `?T`. Workaround: `Tok.LParen` and so on, 17 times. Repro:

```
enum E { A; B; }
fn opt(x: u8) ?(E, usize) {
    if (x == 0) { return null; }
    return (.B, 2);                          // error[missing-expected-type]
}
```

**Fixed** in bhopc: `return (.LParen, 1);` compiles, and `punct` uses it.

## 4. A `&usize` is not copied out where an index is expected (compiler)

```
let f = &self.fns[self.index.get(c.name)!];  // index-not-usize: found `&usize`
```

`m.get(k)! + 1` copies the `&usize` (spec 7.3: "an operand"), but
`xs[m.get(k)!]` doesn't. Workaround: `let i: usize = self.index.get(c.name)!;`.
Repro:

```
var m: Map[str, usize] = .new();
_ = m.insert("a", 1);
let xs = [_]{ 10, 20 };
io.print("{}\n", xs[m.get("a")!]);           // error[index-not-usize]
```

**Fixed** in bhopc: an index is copied out of a `&usize`, and `eval` indexes directly.

## 5. No checked arithmetic and no `i64` limits (std)

```
// Arithmetic in i128 cannot overflow; the result is then range-checked.
let a = l.int() as i128;
...
if (n < -9223372036854775808 || n > 9223372036854775807) { fail ...; }
```

An interpreter must detect overflow without trapping. docs/std.md lists
`std/math` with `checked_add` and the other checked operations, but
`lib/std` has no `math` module. There is also no named `i64` maximum or
minimum, so the limits are spelled as literals. Wanted:
`math.checked_mul(a, b) ?? fail overflow(pos)` and `i64.MAX`.

## 6. Box children need `Box.new` and `.get()` everywhere (language/std)

```
Binary { op: BinOp; pos: Pos; lhs: Box[Expr]; rhs: Box[Expr]; }
...
lhs = Box.new(lhs), rhs = Box.new(rhs),               // parser
self.expect(b.lhs.get(), .Int);                       // checker
let l = try self.eval(b.lhs.get(), env);              // evaluator
```

The tree is plainly owned, which reads well. But there are 14 `.get()`
calls across the two passes, and a `Box.new` for each child. A `Box`
is never dereferenced implicitly (std 3), unlike `&T`, so
`self.eval(b.lhs, env)` is a type error. Wanted: a `Box[T]` that
converts to a borrowed `T` parameter, as `List[T]` converts to `[]T`.

## 7. One-value variants need a struct with a named field (language)

```
enum Value: Eq { Int { v: i64; } Bool { v: bool; } }
return .Int{ v = n.value };
Int(n) => return n.v;
fn Value.int(self) i64 { match (self) { Int(n) => return n.v; Bool => panic(...); } }
```

Runtime values, and the `Int { value: i64; }` token, want a one-value
variant. Each one needs a field name, `{ v = ... }` at construction, and
`.v` after the match. Wanted: `Int(i64)`, built as `.Int(n)`, with
`Int(n)` binding the `i64`.

## 8. `try` has to lead the statement, so pushing a parse result takes two lines (language)

```
Fn => {
    let f = try p.fn_decl();
    prog.fns.push(f);
}
```

I wanted `prog.fns.push(try p.fn_decl());`, which the cheatsheet rules
out. The allowed form, `try prog.fns.push(p.fn_decl());`, reads as if
`push` could fail, so I used a `let`. This came up for every parse result
stored into a list.

## 9. `IoError` prints as a struct dump (std)

```
let src = fs.read_to_str(path) catch (e) {
    io.eprint("mini: {}: {}\n", path, e);
```

This prints
`mini: nofile.mini: IoError{ kind = NotFound, op = Open, path = nofile.mini, os_code = 2, detail = null }`.
That meets the brief, which takes whatever the error prints, but it is
not a message for a user. Wanted: `mini: nofile.mini: no such file or
directory`, from a hand-written `IoError.format`. Also, the derived form
prints the `str` field unquoted (`path = nofile.mini`), which is not the
"prints like a literal" form the cheatsheet promises.

## 10. `Map` has no `contains` (std)

```
if (c.vals.get(l.name) != null || c.fns.get(l.name) != null) {
```

There are seven `get(k) != null` (or `== null`) tests. `List` has `contains`, but `Map`
has no `contains`/`contains_key`.
