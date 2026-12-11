# Disputes

Implementers list here any test, or any part of the test contract, that
seems to contradict the spec. Each entry cites the spec. Tests are never
changed to suit an implementation.

## Open

## Missing tests

Wrong answers that no conformance test caught. Each gives the rule and a
minimal program, for a test writer.

### A held call result over a non-pure `ref` path passed `mut` (7.6)

- Raised by: mutable value semantics round 8, part 2 (HB8, mutant N16).
  bhopc builds and runs the program below; with the `Watch.prev` chain of
  lower.c's `watched` cut, bhopc exits 2 ("not implemented yet: a borrow
  into a managed object that needs a run-time mark"), and no conformance
  test notices.
- Rule: a call whose second-class result borrows a `mut` argument that is
  a place through a `ref` reached by a computed index is valid, and the
  write through the result changes the object (7.5, 7.6).
- Program (valid, prints `9`):
  ```
  import "std/io";
  struct H { b: List[u8]; }
  fn pick(s: []mut u8) []mut u8 { return s; }
  pub fn main() {
      let rs = List.from([_]{ new(H{ b = List.from([_]u8{ 1, 2, 3 }) }), new(H{ b = List.from([_]u8{ 4, 5 }) }) });
      var i: usize = 0;
      let v = pick(mut rs[i + 1].b);
      v[0] = 9;
      io.print("{}\n", rs[1].b[0]);
  }
  ```

### Writes into a `List` element while a borrow of the list lives (7.3, 7.5)

- Raised by: mutable value semantics round 8, part 2 (HB6). Fixed in
  bhopc (bootstrap/DESIGN.md 4.33); d996adb accepted each program below
  and read freed memory under `--sanitize`. No conformance test covers
  them.
- Rule: assigning to an element of a list, or calling a `mut self` method
  on one, writes the list; while a slice or reference into the list, or
  into an element, is live, that is `borrow-conflict` (7.3).
- Programs, each `borrow-conflict` at the write (line 5):
  ```
  pub fn main() {
      var xs = List[u8].new();
      xs.push(1);
      let s = xs[..];
      xs[0] = 4;
      kprint("{}\n", s[0]);
  }
  ```
  and the same with `var xs = List[List[u8]].new();
  xs.push(List.from([_]u8{ 1, 2, 3 }));` and, at lines 4 and 5:
  `let s = xs[0][..]; xs[0].push(1);`, `let s = xs[0][..]; xs[0] =
  List.from([_]u8{ 4 });`, and `let s = &xs[0]; xs[0] =
  List.from([_]u8{ 4 });` (then `s.len()`).
- Valid counterparts: `l.push(l[0])` for `l: List[[]u8]`,
  `xs[i].push(xs[i][0])` for `xs: List[List[u8]]`, and
  `for (i in 0..3) { out.push(rs[i].x[..]); }` for `rs: List[ref HX]`
  (the last is `07-memory/borrow-through-ref-list-elements-loop.bhop`).

### Build cache: damaged entries (test-contract 7.1)

- Raised by: bootstrap milestone 7 review (finding 3). Fixed in bhopc:
  every entry now ends with a check of its kind, key and bytes. No
  scenario damages the cache, and the scenario format of `tests/build/`
  has no step for it.
- Rule: a run on a damaged cache gives the result of a build from scratch
  (test-contract 7.1): a damaged entry reads as a missing one.
- Scenario: build a program holding `fn h() i64 { return 424242; }`
  (called and printed by `main`) with a cache; in every file under
  `<cache>/code/`, replace the bytes `424242` with `524242`; edit `main`'s
  body and build again: must print `424242`, never `524242`.
  Likewise truncating any file under `<cache>/obj/` to 0 bytes, or
  changing `i64 {` to `i64 ;` in a file under `<cache>/stub/`, must not
  change the result.
- Not written (milestone 7 test round): the scenario format adds,
  replaces and deletes files only under `prog/`, and the cache is
  `<work>/cache`, beside it. The program itself runs in `<work>` and could
  reach `cache/`, but nothing a build test may use writes a file: `std/fs`
  (std.md section 6) is not implemented, and build tests use no C header
  imports (test-contract 7.2), the only other way to reach libc. A test
  needs either a step directive that edits files under the cache (a change
  to `tests/build/run.py` and test-contract 7.5) or, once `std/fs` exists,
  a program that rewrites every file under `cache/` (no knowledge of the
  cache's layout needed) and a next step that must still give the build
  from scratch. Until then, bhopc's checksum on every entry and the
  review's corruption fuzzer (250 trials, 0 wrong results) stand in.

## Resolved

### 03-types/payload-converts-to-enum.bhop, line 29: a variant literal where the payload type is expected

- Raised by: the implementer of payload-to-enum conversion (3.10 rule 9),
  before milestone 11.
- Spec: 3.3 says "In an expression, the literal `E.Variant{ ... }` is
  still a value of the enum `E` (5.8), not of the payload type", and no
  rule of 3.10 converts an `E` to an `E.Variant`.
- Test: `let q: Expr.Pair = if (p.a > p.b) Expr.Pair{ a = p.b, b = p.a }
  else p;` expects the `if` branch `Expr.Pair{ ... }` to be an
  `Expr.Pair`. By 3.3 it is an `Expr`, so the branch is `type-mismatch`
  (bhopc: "expected `Expr.Pair`, found `Expr`"), and the test expects
  the program to build.
- Implemented: 3.3 as written; the test fails at line 29.
- Proposed: change the test (for example `let q: Expr = if (...)
  Expr.Pair{ ... } else p;`, which exercises rule 9 at the `else`
  branch), or, if the literal should take the payload type when that is
  expected, say so in 3.3 and 5.8.
- Resolved: the test stands. 3.3 now says the literal is a value of the
  payload type where that type is expected, also inside an optional,
  and of the enum otherwise.

### 13-c-interop/c-options-library/main.bhop, lines 4 to 6: a blank `//` inside `expect-stdout`

- Raised by: the implementer of the C options and raw memory (test-contract
  1 `<c-options>`, 3).
- Contract: test-contract 3, `// expect-stdout:`: "a bare `//` is an empty
  line; the block ends at the first line of any other form".
- Test: the block was `//   7 12` followed by a bare `//`, so it expected
  an empty line that the program never prints.
- Resolved: the test was wrong; the bare `//` is removed.

### std/time-timestamp-rfc3339.bhop, lines 22 and 23: where an out-of-range field is `Invalid`

- Raised by: the milestone 10 part B implementer (std.md 7).
- Spec: std.md 7 says `parse_rfc3339` fails with "`Invalid` at the byte
  offset of the first byte that cannot be accepted".
- Test: `"1999-02-29T00:00:00Z"` is `Invalid{ at = 8 }` and
  `"2026-10-28T25:00:00Z"` is `Invalid{ at = 11 }`: the first byte of the
  day and of the hour. Read byte by byte, `1999-02-2` and `2026-10-28T2`
  are still the start of a valid time (`1999-02-28`, `T23`), so the first
  byte that cannot be accepted is the second digit, at 9 and 12.
- Implemented: the test's reading, a field whose value is out of range
  is `Invalid` at its first byte (lib/std/time/timestamp.bhop), which is
  simpler for a caller to point at. Suggest std.md 7 say so: "or, for a
  field whose value is out of range, at its first byte".
- Resolved: the test stands. std.md 7 now says that a field whose value
  is out of range is `Invalid` at the field's first byte.

### 08-generics/untyped-constant-argument-last.bhop: `5` does not convert to `?T` in `p(5, mk())`

- Raised by: the bhopc implementer of the order of 8.2 rule 2 (untyped
  constants after the other arguments, formal/core-t.md §7.13 item 1).
- Spec: 8.2 rule 2 decides which arguments are matched structurally
  "before any argument is checked": an argument whose parameter type
  mentions a type parameter that neither an explicit type argument nor the
  expected type has fixed "gets no conversion but the slice match below
  and that of a named function or function literal to a closure type".
  And: "An argument that fixes a type parameter does not let an earlier or
  later one convert: with `fn g2[T](b: T, a: ?T) T`, `g2(v, v)` for
  `v: i32` is `type-mismatch`". In formal/core-t.md, the strict match of a
  constant is `α^int ≐ τ̂ᵢ`, which needs a numeric `τ̂ᵢ` (§2.2, §6.5).
- Test: `let r = p(5, mk());` with `fn p[A](a: move A, b: move A) A` and
  `fn mk[T]() ?T`. Nothing fixes `A` before the arguments (no expected
  type, no explicit argument), so both arguments are matched
  structurally. `mk()` makes `A` a `?T`; `5` then needs 3.10 rule 1 to
  become a `?T`, which a structurally matched argument does not get. The
  test expects `5 true`. formal/core-t.md's A rejects it too, earlier: its
  round 1 emits `A ≐ α^int` for `5` (§6.5 step 5, "An untyped numeric
  literal argument makes its type parameter known for this rule"), so
  `mk()`'s `?T` does not match. bhopc, which now follows that schedule
  (constants checked last, their classes emitted in round 1), reports
  `type-mismatch` at `mk()` (line 18), as A does.
- Proposed: the order is observable without a conversion, for example
  with `fn mk[T]() List[T]` and a parameter `xs: List[A]`, or the test
  expects `type-mismatch` at line 18. If the intent is that an untyped
  constant converts in a strict position, 8.2 rule 2 needs to say so, and
  the `g2` example then differs from `p(5, mk())` only in the constant.
- Resolved: the test was wrong. It now expects `type-mismatch` for
  `p(5, mk())`, and checks that `p(5, mk())` with the type `?i64` written
  is valid.

### 08-generics/strict-set-open-expected-type.bhop, lines 9 and 13: `a ?? ...` moves out of a borrowed `?T`

- Raised by: the bhopc implementer of Q8 (strict set with an open expected
  type).
- Spec: 8.4 says "`T` is treated as move-only unless constrained by
  `Plain`", and 5.5 says "An owned left operand is used by value". A
  parameter without a mode is borrowed (4.2), and 7.2 makes moving out of
  a borrowed value `move-out-of-borrow`.
- Test: `fn some_of[T](a: ?T) T { return a ?? panic("null"); }` and
  `listed`'s `l.push(a ?? panic("null"));` move a `?T` out of the
  borrowed parameter `a`, for an unconstrained `T`. bhopc reports
  `move-out-of-borrow` at both (it did so before this change as well:
  `some_of[i32](v)` alone shows it; the `type-mismatch` errors at lines 25
  and 33 merely came first in the test's expectations).
- With `[T: Plain]` on both functions (or `a: move ?T`), and nothing else
  changed, bhopc builds and runs the test, so the strict-set rule it is
  about holds.
- Proposed: `fn some_of[T: Plain](a: ?T) T` and
  `fn listed[T: Plain](a: ?T) List[T]` in the test. The spec example in
  8.2 names only the signature `fn some_of[T](a: ?T) T`, which is fine as
  a signature; a body for it needs `move` or `Plain`.
- Resolved: the test constrains both functions with `Plain`.

### 03-types/conversion-compose.bhop, lines 24 and 36: `?ref fn() u8 ! E` is a `?ref fn() (u8 ! E)`

- Raised by: the bhopc implementer of safety round S1 (GT6, conversion
  composition).
- Spec: A.3 says "A function type's return type extends as far as
  possible: `fn(A) R ! E` is a function returning `R ! E`", and the
  `type` rule gives a function type no `! error_type` after it. So
  `fn opt_fn() ?ref fn() u8 ! E` returns a `?ref fn() (u8 ! E)`, an
  optional closure, not an error union.
- Test: line 24, `return one;` with `fn one() u8`, needs `fn() u8` to
  convert to `?ref fn() (u8 ! E)`, which no rule of 3.10 does
  (`type-mismatch`), and line 36, `opt_fn() catch null`, applies `catch`
  to a value that is no error union (`catch-not-error-union`). bhopc
  reports both, as the grammar asks.
- The test means an error union of `?ref fn() u8`, which can be written
  only through an alias: `type OptFn = ?ref fn() u8;` and
  `fn opt_fn() OptFn ! E`. With that change (and nothing else), bhopc
  builds the test and prints the expected line.
- Proposed: the alias in the test, or a grammar change that lets a
  function type be parenthesized.
- Resolved: the test uses the alias; the grammar stays as it is.

### 07-memory/closure-write-through-captured-ref.bhop and assign-through-unwrap-loaded-ref.bhop: `kprint` output expected on standard output

- Raised by: the bhopc implementer of the place refactor (steps 7 and 8).
- Both tests print their result with `kprint` and give it as
  `// expect-stdout:`. Spec 12.7 says of `kprint`: "Output goes to
  standard error", and test-contract 2 says the same ("`kprint` writes to
  standard error"). A compiler that follows the spec leaves standard
  output empty, so neither test can pass: the runner reports "expected
  '5 6\n', got end of output" (and '0 1' for the second).
- bhopc after the fixes for D3 and D4 builds both programs, and they
  write `5 6` and `0 1` to standard error, as the tests intend.
- Proposed: `// expect-stderr:` in place of `// expect-stdout:` in both
  tests, or `io.print` with `import "std/io";`.
- Resolved: the tests were wrong (their author's mistake): they print with
  `io.print` now.

### `syntax_diff.py` requires `syntax-error` where A.8 asks for `postfix-question`

- Raised by: the bhopc implementation of `try`, `?.` and `!` (OC1-OC9).
- Spec: A.8 item 14 says a `?` after a postfix expression that does not
  begin an optional chain "is not a program; the compiler reports it as
  `postfix-question`", and docs/diagnostics.md says that slug is reported
  "instead of `syntax-error`, at that `?`". The grammar of Appendix A
  rejects such inputs, so the oracle classifies them as ungrammatical.
- Test: `tests/oracle/syntax_diff.py` (`judge`) counts only `syntax-error`
  and lexical slugs as a rejection, so bhopc's `postfix-question` is
  reported as "accepts an ungrammatical input". With the default seed, two
  mutated inputs hit this: `x ?` (spec/06-statements.md example 1, `?`
  inserted before `+=`) and `let first = xs?` (CHEATSHEET.md example 8,
  `[` replaced). In both, bhopc exits 1 with `error[postfix-question]` on
  the line where the grammar fails.
- Suggested fix: `judge` treats `postfix-question` as a syntax rejection,
  on the same line rule as `syntax-error` (the `?` is the token the grammar
  cannot accept, or the one before it). bhopc is not changed: reporting
  `syntax-error` there would contradict A.8 and the conformance test
  `tests/conformance/A-grammar/postfix-question.bhop`.
- Resolution (OC20): accepted. `judge` counts `postfix-question` as a
  syntax rejection under the same line rule as `syntax-error`.

### 07-memory/borrow-mut-argument-no-loan-from-owned.bhop, line 27

- Raised by: the bhopc implementer of mutable value semantics, round 2
  (MV9).
- The test calls `put(mut out, l)` with `fn put(out: mut List[[]u8], x:
  List[u8])`, then `l.push(2)` while `out` is still used (line 28), and
  expects it to be valid, because "a `List[[]u8]` cannot hold a `&` at
  all".
- Spec 7.5 ("Storing borrows through parameters", after MV9) now says a
  source of an owned type gives the `mut` argument a loan of its place
  "also, for the receiver and for a parameter whose declared type is not
  a type parameter, whenever the argument's type can hold a borrow at
  all, since a slice can point into the data such a source owns", and
  `07-memory/borrow-owned-data-into-mut-parameter-conflict.bhop` (`grown`)
  expects `borrow-conflict` for exactly this shape with a body that
  pushes `x[..]`. The loan is "made whether or not the body stores
  anything", so `put`'s body (which stores nothing) does not change it.
  bhopc reports `borrow-conflict` on line 27.
- The second half (`put_generic[T, U]`, whose `x: T` is a type
  parameter) agrees with the spec and still passes.
- Proposed: move `l.push(2)` after the last use of `out` (or print
  `out.len()` before it), or drop the first half; keep the `put_generic`
  half and the header's sentence about type parameters.
- Resolved by MV23 (bhopc implementer, round 4): the test was ported, and
  it passes with bhopc after MV20.
- Resolution (spec author, MV28): the test stands as at 8468ea3 and is
  restored to that version, undoing the MV23 port. MV28 reverts MV9 and
  MV20: an owned, managed or plain argument is never a store source, so
  `put(mut out, l)` leaves `out` borrowing nothing of `l`, and
  `l.push(2)` while `out` is used is valid. A callee that stores `x[..]`
  is `borrow-not-from-source` at the store
  (`07-memory/borrow-not-from-source-owned-data.bhop`). The MV9 and MV20
  tests this entry cites are removed.

### 08-generics/dyn-mut-borrow-holding-no-borrow-parameter.bhop, lines 67, 71 and 75 (and dyn-mut-borrow-holding-owned-parameter.bhop)

- Raised by: the bhopc implementer of mutable value semantics, round 2
  (MV9 against MV14).
- The test expects `Dec` (a view struct holding `src: []u8`) to convert to
  `dyn mut Source` and to satisfy `S: Source`, although `Source` has
  `fn read_into(mut self, out: mut List[u8], n: usize)`: "A method taking a
  `mut List[u8]` ... is no obstacle".
- Spec 7.5 ("Storing borrows through parameters", MV9) makes the `mut self`
  receiver of a second-class type a store target that borrows the place of
  `out`, a parameter whose declared type is not a type parameter, "whenever
  the argument's type can hold a borrow at all, since a slice can point
  into the data such a source owns". 7.5 ("Functions as values") then says
  "a method with such a signature does not satisfy an interface method of
  its name (8.3) ... A type with such a method does not convert to a `dyn`
  of that interface (`type-mismatch`, at the conversion), is not a type
  argument for a parameter constrained by it (`constraint-not-satisfied`)";
  only "such a loan of the receiver alone" is exempt, and here the loan is
  of `out`. bhopc reports `type-mismatch` on lines 67 and 71 and
  `constraint-not-satisfied` on line 75.
- Accepting it is unsound: the body `fn Dec.read_into(mut self, out: mut
  List[u8], n: usize) { self.src = out[..]; }` is valid (`out` is a `mut`
  source), and a `dyn mut` receiver takes no loans (7.5, 8.6), so
  `take(mut d, mut out); out = List[u8].new(); d.src[1]` with
  `fn take(s: mut dyn Source, out: mut List[u8]) { s.read_into(mut out, 0); }`
  reads freed memory. 8.6's MV14 condition ("no method of `I` has a
  parameter, besides the receiver, whose type can hold a borrow") misses
  this direction: a parameter whose owned data the receiver can borrow.
- Proposed: in 8.6, add to the MV14 condition "and no such parameter is a
  source whose owned data the receiver could borrow (7.5)", and drop
  `read_into` from the test's `Source` (or move it to a negative test of
  `type-mismatch`/`constraint-not-satisfied`). The lines 71-72
  (`take_two`) go with it.
- Still open after MV22 (bhopc implementer, round 3), and it covers
  `08-generics/dyn-mut-borrow-holding-owned-parameter.bhop` (lines 53 and
  55) too. MV22 rewrote the 8.6 condition ("Only the type counts, whatever
  the mode: a parameter `out: mut List[u8]`, a `str` ... does not"), and
  bhopc implements it: whether a conversion is `mut-escapes` now depends
  only on whether the types of `I`'s parameters can hold a borrow
  (`Formatter` excepted). But 8.6 gives a necessary condition, and 7.5
  ("Functions as values", unchanged) still says that a method whose call
  can make its `mut self` receiver borrow the place of another parameter
  ("a loan of a parameter's place for a slice into what it owns ...
  counts too"; only "a loan of the receiver alone" is exempt) does not
  satisfy the interface method, so the type does not convert
  (`type-mismatch`) and is not a type argument
  (`constraint-not-satisfied`). `Dec.read_into(mut self, out: mut
  List[u8], n: usize)` is such a method, whatever its body does, so both
  tests contradict 7.5 and bhopc reports what 7.5 says.
- Dropping the 7.5 rule for this case is unsound, which is why bhopc does
  not do it. Probe (bhopc today): with `Dec.read_into` above written as
  `{ out.push(n as u8); self.src = out[..]; self.pos = 0; }` (valid: `out`
  is a source of the `mut self` target, 7.5), `fill(mut d, mut out); out =
  List[u8].new(); d.byte()` for `fn fill(s: mut dyn Source, out: mut
  List[u8]) { s.read_into(mut out, 1); }` reads the freed buffer, because
  a call through `dyn mut` makes no loans (7.5, 8.6). bhopc reports
  `type-mismatch` at `fill(mut d, ...)`; the direct call `d.read_into(mut
  out, 1); out = List[u8].new();` is `borrow-conflict`. After MV20, which
  makes a `str` argument a source too, the same holds for 8.6's `note(mut
  self, tag: str, ...)`, through `self.src = tag.bytes()`.
- Proposed (pick one): (A) keep 7.5 and change the tests: take
  `read_into` and `note` out of `Source`, or give `Dec` no borrow (a
  `List[u8]` input), or make these lines negative tests of `type-mismatch`
  and `constraint-not-satisfied`; and in 8.6 replace "Only the type
  counts, whatever the mode" by a pointer to 7.5's conformance rule. (B)
  Restrict method bodies instead: a method may not store into `self` a
  borrow derived from another parameter whose type holds no borrow; this
  is signature-checkable, makes the MV22 tests sound, but turns valid
  programs (and tests such as `07-memory/borrow-stored-not-from-source.bhop`
  and the MV9 owned-source tests) into errors. A body-based exemption
  (only bodies that store nothing) breaks 8.7's rule that conformance is
  decided from signatures, and the build cache's check interfaces.
- Still open after MV20 (bhopc implementer, round 4). MV20 keeps the
  conformance rule (`fn_stores_inline`, lower.c, for an interface method:
  a `mut self` receiver that is a store target with any other store
  source that is not second-class). Both tests still fail on the same
  lines, and `v27/atk/mv14b.bhop` is still `type-mismatch`.
- Resolution (spec author, MV28): the MV22 tests stand. After MV28, an
  owned `mut List[u8]` parameter is no store source, so `self.src =
  out[..]` in `Dec.read_into` is `borrow-not-from-source` in the body
  (`07-memory/borrow-not-from-source-owned-data.bhop`, `owned_mut`), and a
  `Dec` whose receiver can hold no `&List[u8]` takes no loan of `out`'s
  place either. The 7.5 sentence that refused conformance for "a loan of
  a parameter's place for a slice into what it owns" is removed; 8.6's
  type-only condition is the rule. bhopc must accept lines 67, 71 and 75
  (and lines 53 and 55 of the `-owned-parameter` file); the unsound
  probes above become `borrow-not-from-source` in `read_into`'s body.
- Implemented (bhopc implementer, MV28): both tests pass; the conformance
  rule is the 8468ea3 `fn_stores_place` again (bootstrap/DESIGN.md 4.29).

### 07-memory/borrow-stored-not-from-source.bhop, line 22

- Raised by: the bhopc implementer of mutable value semantics, round 4
  (MV20).
- The test expects `fn Cursor.reset_plain(mut self, b: [2]u8) { self.src
  = b[..]; }` to be `borrow-not-from-source`, "a plain borrowed
  parameter".
- Spec 7.5 ("Storing borrows through parameters", MV20) makes every
  argument "whose type is ... a composite plain type (3.3, such as an
  array or a struct)" a store source passed by reference, and says "the
  callee may store a borrow of any part of a store source ...
  `out.push(x[..])` for ... `x: [4]u8`". 4.2 says the same: "a parameter
  of a composite plain type that a store into a `mut` parameter may point
  into ... [is] always passed by reference". So `b[..]` is from a source,
  and bhopc accepts line 22. The caller's `c.reset_plain(arr)` makes `c`
  borrow `arr`. `07-memory/borrow-mut-argument-borrow-target.bhop`
  (`puta`) and `-conflict.bhop` (line 57) expect exactly this.
- Proposed: drop `reset_plain` (or make it a valid case), and change the
  header's "or of a plain borrowed parameter" to "or of a borrowed
  parameter of a primitive type", with an `n: u8` parameter stored as
  `&n` if a negative case is wanted.
- Resolution (spec author, MV28): the test is right. MV28 restores the
  8468ea3 rule: a plain argument, array or struct, is never a store
  source, so `self.src = b[..]` is `borrow-not-from-source`. 4.2 is back
  to its 8468ea3 wording, and `borrow-mut-argument-borrow-target.bhop` and
  `-conflict.bhop` are removed.
- Implemented (bhopc implementer, MV28): the test passes.

### 7.5 "Functions as values": `collect(d: Doc, ...)` against borrow-mut-argument-borrow-target-outlives.bhop, line 197

- Raised by: the bhopc implementer of mutable value semantics, round 4
  (MV20).
- 7.5 still says "A loan of a parameter's place for a slice into what it
  owns (the receiver, or a parameter whose declared type is not a type
  parameter, above) counts too: `fn collect(d: Doc, out: mut
  List[[]u8])` and the method `Doc.collect` converted to `fn(Doc, mut
  List[[]u8])` do not convert." The new test converts `let f: fn(mut
  []u8, List[u8]) = put;` with `fn put(out: mut []u8, x: List[u8]) { out
  = x[..]; }`, the same shape, and expects only `borrow-outlives-source`
  at line 202.
- bhopc follows the test, which is sound: a call through a function value
  passes `x` as a shallow copy that holds a loan of the caller's place
  (`KRF_BORROW`), and the `mut` argument takes it, so the stored slice
  points into the caller's buffer while the caller's `List` is borrowed.
  Only data held inline in a copy dies with the call, so bhopc refuses
  the conversion (`type-mismatch`, `FN_STORES_PLACE_MSG`) exactly when a
  store source of a store target has array data inline: an array, a
  struct, tuple, optional or enum holding one, or a type parameter
  (`P.collect` with `arr: [4]u8`, `puta` with `a: [4]u8`). The receiver
  counts for a conversion to a function value; for an interface method it
  is passed by reference.
- Proposed: in 7.5, replace the `collect` sentence by the inline-data
  rule above (`fn collect(d: Doc, ...)` converts; `fn grab(a: [4]u8, out:
  mut []u8)` does not), and say that conformance is refused for a
  non-receiver source with inline data, and for a `mut self` store target
  with any other store source (the MV22 entry above).
- Resolution (spec author, MV28): moot. The `collect` sentence is removed
  from 7.5, and so is the MV20 shape it was checked against: an owned
  argument is no store source, so a function such as `put(out: mut []u8,
  x: List[u8]) { out = x[..]; }` is rejected in its body and never reaches
  a conversion. `borrow-mut-argument-borrow-target-outlives.bhop` now
  converts `fn(mut []u8, []u8)`, a slice argument.

### 7.5 store sources: `ref fn` and `shared fn` arguments (07-memory/ref-fn-argument-beside-mut-view.bhop)

- Raised by: the bhopc implementer of mutable value semantics, round 4
  (MV20).
- 7.5 (MV20) lists every managed type ("`str`, `ref T`, `shared T`") as a
  store source whose place a `mut` argument borrows. Read literally, that
  includes a `ref fn`, and `ref-fn-argument-beside-mut-view.bhop` (which
  expects `call_ref(keep_slice, mut h, l)` and a local `f` beside `mut h`
  to be valid) then fails with `borrow-not-from-source` on lines 19 and
  23.
- Nothing a callee derives from a `ref fn` or `shared fn` can be a borrow
  of it: a call through one returns no borrow of its captures, and stores
  none (5.11, 7.5 "Functions as values"). bhopc excludes them, and an
  optional of one, from store sources (`type_store_source`), so the test
  passes and they stay passed by value.
- Proposed: add "a `ref fn` or `shared fn`, from which nothing can be
  borrowed (5.11)" to the exclusions in 7.5 beside the primitive types.
- Resolution (spec author, MV28): moot. After MV28 no managed argument is
  a store source, `ref fn` and `shared fn` included, so
  `ref-fn-argument-beside-mut-view.bhop` agrees with 7.5 as written.

### 07-memory/borrow-mut-container-argument-no-loan.bhop, line 27

- Raised by: the bhopc implementer of mutable value semantics (MV3).
- The test calls `m.get_mut(1)` on `m: mut Map[i64, []u8]` and expects it
  to be valid. Spec 7.5 (the paragraph after `fn first(xs: []mut []u8)
  &mut []u8`) says a result granting mutable access points at a type that
  holds no borrow, and that `m.get_mut(k)` for `m: Map[str, []u8]` is
  `mut-escapes` at the call; `V = []u8` is second-class here too, so
  bhopc reports `mut-escapes` on line 27.
- The spec also contradicts itself: the paragraph of 7.5 on parameters
  whose declared type is a type parameter still says `m.get_mut(k)` takes
  no loan of `k` "for `m: Map[i64, []u8]`", as if the call were valid.
- Proposed: drop `rebind` (or rewrite it with `insert`) and the
  `Map[i64, []u8]` half of that 7.5 sentence.
- Resolution (spec author, MV15 item 18): upheld. `rebind` now stores with `insert` (`_ = m.insert(1, data[i..]);`, same output `3 2 3`), and 7.5 now says that `m.get_mut(k)` on a `Map[i64, List[u8]]` takes no loan of `k`, and that `m.insert(k, v)` on a `Map[i64, []u8]` takes none of `k` and borrows what `v` borrows. The `Map[i64, []u8]` `get_mut` claim is gone.

### A borrow of a `mut` parameter's own elements stored into it (7.5)

- Raised by: the bhopc implementer of MV6. bhopc at 8468ea3 accepted
  these, and the stored slice dangled once the list grew (an ASan
  heap-use-after-free). bhopc now reports `borrow-not-from-source` on the
  store.
- Rule: a `mut` parameter never stores a borrow of its own storage
  (7.5). The elements of a `mut List[H]`, of a `[]mut H`, and of a `List`
  field reached through the parameter are its own storage.
- Minimal programs, each `borrow-not-from-source` on the store:

```
view struct H { r: []u8; arr: [4]u8; }
fn j(l: mut List[H]) { l[0].r = l[1].arr[..]; }
fn k(xs: []mut H) { xs[0].r = xs[1].arr[..]; }
view struct V3 { hs: List[H]; data: List[u8]; }
fn i(v: mut V3) { v.hs[0].r = v.data[..]; }
```
- Resolution (spec author, MV18): tested by `07-memory/borrow-not-from-source-own-elements.bhop` (all three stores), and the deep-path form by `07-memory/borrow-not-from-source-deep-path.bhop`.

### A tuple result with a mutable and a read-only part (7.5, 3.6)

- Raised by: the bhopc implementer of MV6. bhopc at 8468ea3 treated the
  whole result of `pair` below as borrowing only its `mut` sources, so
  `s` kept no loan of `keep`, and the program printed freed memory.
  bhopc now reports `borrow-conflict` on the assignment to `keep`.

```
fn pair(a: mut List[u8], b: []u8) (&mut List[u8], []u8) { return (&mut a, b); }
pub fn main() {
    var l = List[u8].new();
    var keep = List[u8].new();
    keep.push(9);
    let (m, s) = pair(mut l, keep[..]);
    keep = List[u8].new();               //~ ERROR borrow-conflict
    m.push(2);
    io.print("{} {}\n", s[0], m.len());
}
```
- Resolution (spec author, MV18): tested by `07-memory/borrow-tuple-result-mixed-parts.bhop`, with `pair` and with a `mut self` method returning `(&mut List[u8], []u8)`.

### Rebinding a `mut` parameter of a `dyn` type (7.5)

- Raised by: the bhopc implementer of MV6. 7.5 says that "a `mut`
  argument of a `dyn mut I` type takes no loans", and that a `mut`
  parameter may store a value derived from the call's other sources.
  Taken together, the two allow the program below, where `dd` is left
  referring to `c2` after `c2` is destroyed. bhopc after MV5 accepted it
  and read freed memory. bhopc at 8468ea3 reported
  `borrow-outlives-source` on line 14.
- bhopc now keeps the first rule and limits the second: a `mut`
  parameter of a `dyn` type may be given only what it already holds, and
  anything else is `borrow-not-from-source` (`d = x` below). The spec
  should say which rule gives way. The other choice is that such an
  argument takes loans when the callee could rebind it, but that rejects
  the common pattern of passing a `mut dyn Sink` down a recursive walk.

```
interface I { fn get(self) u32; }
struct C: I { n: u32; s: List[u32]; }
fn C.get(self) u32 { return self.n + (self.s.len() as u32); }
fn f(d: mut dyn I, x: mut dyn I) { d = x; }    //~ ERROR borrow-not-from-source
pub fn main() {
    var c1 = C{ n = 1, s = List[u32].new() };
    var dd: dyn mut I = c1;
    {
        var c2 = C{ n = 5, s = List[u32].new() };
        f(mut dd, mut c2);
    }
    io.print("{}\n", dd.get());
}
```
- Resolution (spec author, MV12): the first rule stays. 7.5 now says a `mut` parameter of a mutable-view type may be rebound only to a value derived from what it already holds (`s = s.split_at(1).1;`), and anything else, a source included, is `borrow-not-from-source`. 3.6 and 4.2 add that such a parameter takes only a mutable binding. Tested by `07-memory/mutable-view-parameter-rebound-from-other.bhop` (this program and its slice, grid and local forms), `07-memory/mutable-view-parameter-advanced.bhop` and `07-memory/mutable-view-let-lent-to-rebinding.bhop`.

### `place-loan-through-constraint-in-generic-body.bhop` lines 27 to 30: `S` no longer satisfies `K` (8.3, 7.5, CL30)

- Raised by: CL29-CL33 fixer.
- The test's `user` function passes `s: S` for `T: K`, where
  `fn S.keep(self, out: mut H, x: []u8) { out.r = &x; }` can make `out`
  borrow `x`'s place. Under CL30 (8.3: "a type whose method can make one
  argument borrow another argument's place does not satisfy an interface
  method of that name", tested by
  `08-generics/constraint-place-loaning-method.bhop` with the same `H`,
  `K` and `keep`), both calls in `user` are `constraint-not-satisfied`,
  which the test does not expect, and that error stops the build before
  the borrow checker reports line 20.
- Proposed change: delete the `user` function (lines 27 to 30), or give
  it a type whose `keep` does not store a place loan. The generic-body
  rule the test is about still holds: without `user`, bhopc reports
  exactly `borrow-not-from-source` on line 20 (checked with a copy).
- Note, from the spec author's gap 2: no type can satisfy such a `K`, so
  the generic-body check guards code that cannot be instantiated.
- Resolution (overseer, CL30): upheld. The test contradicted 8.3; `user` is removed and the test keeps checking the generic body.

### What a call through a `fn` value borrows of its captures (7.5, CL2)

- Raised by: bhopc closure rework (CL1 to CL9).
- The approved reading is coarse: a call's result borrows the captured
  variables themselves. bhopc implements a finer one: the result borrows
  a captured variable's own place only when the result type can point
  into that variable's storage (a `&U` whose `U` is a part of its type,
  a slice or view of such a part, a `dyn` or a type parameter), and
  otherwise borrows what the variable borrows.
- Why: the coarse rule is unsound for `fn() => &v` of a by-value
  parameter `v` if captured parameters count as sources, and too strict
  otherwise. With the finer rule,
  `fn g(x: []u8) []u8 { let y = x[1..]; let f = fn() => y; return f(); }`
  is accepted (the result is a slice of `x`), where the coarse rule
  reports `borrow-not-from-source`. No conformance test distinguishes
  the two; a test writer should pin one down.
- Resolved (CL12): the finer reading is adopted. 7.5 ("Functions as
  values") now says that a captured variable gives a call what it would
  give as an argument for a borrowed parameter of its type: its own place
  only when the result's type can point at it, otherwise what it borrows.
  Tests: `07-memory/closure-call-borrows-what-capture-borrows.bhop` (the
  example above is valid) and
  `07-memory/closure-call-result-borrows-captured-place.bhop`
  (`fn() => &v` over a by-value parameter, `&y` of a local slice and `&w`
  of a local view struct are `borrow-not-from-source`).

### The closure rework supersedes several closure entries (3.7, 5.11, 7.5)

- A `fn` type may now be only a read-only parameter or a local
  (`fn-escapes`, 3.7), a `fn` literal borrows every capture as `&x` or
  `&mut x` (5.11), and a call through a `fn` value borrows what the closure
  captures, never the place that holds it (7.5, "Functions as values").
- So the entries below on a call borrowing a closure argument's place, a
  closure capturing a `mut self` view struct, a closure returning a
  captured plain parameter, and the `fn`-holder parts of
  `function-value-generic-callback-result.bhop` describe rules that no
  longer exist. Their tests were deleted or rewritten: returned closures
  are `fn-escapes`, and stores of a capture into a literal's own `mut`
  parameter are valid (`closure-stores-capture-into-own-mut-parameter.bhop`).
  They are kept for history.

### `function-value-generic-callback-result.bhop` line 13: `app_slice`'s own body (7.5)

- Raised by: round-8 fixer (N11/N15/N23 round, gap 1).
- `fn app_slice[K](k: K, f: fn(K) []u8) []u8 { return f(k); }` is
  `borrow-not-from-source` under 7.5 as written: a call through a
  function value borrows `k`, but `K` cannot reach `[]u8`, so `k` is
  not a source of `app_slice` (the `pick[K, V]` example in "Functions as
  values" is the same shape). bhopc reports it when the body is checked
  alone; the test passes only because its other two errors are
  check-phase errors and bhopc does not borrow-check a program that
  has them.
- Suggested change: give `app_slice` a source the result may borrow,
  keeping a type parameter, e.g.
  `fn app_slice[K](k: []u8, f: fn([]u8) []u8, tag: K) []u8 { return f(k); }`
  with `fn([]u8, fn([]u8) []u8, i64) []u8` as the expected type. The
  conversion itself is now accepted by bhopc: a `fn` closure parameter
  stops a conversion only when the result can point at its own slot
  (a `&U` with `U` the closure type, a `dyn` or a type parameter).
- Resolved (milestone 8.5, decision P9): `app_slice` takes `k: []u8`, the
  source its result borrows, and a tag `K`, converted to
  `fn([]u8, fn([]u8) []u8, i64) []u8`; the literal is bound before the
  call. 7.5 now says that a parameter holding a `fn` closure stops a
  conversion only when the result can point at the closure's own slot
  (decision P10). `07-memory/function-value-closure-holder-converts.bhop`
  runs such a conversion, where the borrow checker runs too.

### `derived-pure-methods.bhop` line 24: a derived `clone` of a `List[i32]` field (14.1, N20)

- Raised by: round-8 fixer (N20).
- The test expects `impure-call` for `l.clone()` in a `pure fn`, where
  `struct L: Clone { xs: List[i32]; }`. 14.1 now says `List.clone` is
  pure when the `clone` of the element type is (and std.md 3 agrees), and
  that a derived `clone` is pure when the `clone` of every field's type
  is. `i32`'s `clone` is pure, so `List[i32].clone` and `L.clone` are pure
  and the call is valid.
- Suggested change: keep line 24's `impure-call` with a field whose
  element `clone` is not pure, such as a `List[H]` where
  `fn H.clone(self) H` is hand-written (not `pure`), and describe it so in
  the header; `14-contracts/old-container-clone-impure.bhop` already uses
  that shape.
- Resolved (milestone 8.5, decision P9): line 24 now clones a
  `struct L: Clone { xs: List[H]; }` with a hand-written `H.clone` that is
  not `pure`, and a `List[i32]` field (`LI`) clones in pure code.

### `hash` of arrays and tuples (8.5)

- Raised by: round-8 fixer (N13, u9). Fixed in bhopc: `x.hash(mut h)` on
  an array or tuple, and on a type parameter instantiated with one, used
  to exit 2.
- Rule: 8.5 lists arrays and tuples as `Hash` when their elements are,
  hashing each element in order. A minimal program:
  `fn hc[T: Hash](x: T) u64 { var h = hash.Hasher.new(); x.hash(mut h);
  return h.finish(); }`, then `hc((1, 'b')) == hc((1, 'b'))`,
  `hc([_]{ 1, 2 }) == hc([_]{ 1, 2 })` print `true`, and
  `hc((1, 'b')) == hc((1, 'c'))` prints `false`; `[_]{ "ab", "c" }.hash(mut
  h)` writes the same as `"ab".hash(mut h); "c".hash(mut h);`.
- Resolved (milestone 8.5, decision P8): `08-generics/hash-arrays-tuples.bhop`
  hashes arrays, tuples and nested ones directly and through `[T: Hash]`,
  and uses them as `Map` keys. The byte-for-byte equivalence with hashing
  the elements one by one is not tested: 8.5 says only that hashing
  combines the elements.

### A call through a function value borrows a closure argument's place (7.5, 5.11)

- Raised by: round-8 fixer. Fixed in bhopc: the program below was
  accepted and printed `99 99` (a dangling pointer into the secondary
  stack); it is now `borrow-not-from-source` on line 5.
- Rule: a closure may return a borrow of a copy it holds (5.11), so a
  call through a function value with a second-class result borrows the
  place of every argument that holds a `fn` closure, as a direct call
  lending it by reference does (`call(k)` in
  closure-returns-borrow-of-copied-capture.bhop). 7.5 lists a `fn`
  closure among the arguments whose result "borrows only what the
  argument borrows"; for a closure holding a copied capture that is not
  enough, and the spec text may want the same exception it makes for
  `mut` arguments.
- Program:
  ```
  fn mk(t: [4]u64) fn() &[4]u64 { return fn() => &t; }
  fn bad(g: fn(fn() &[4]u64) &[4]u64, x: u64) &[4]u64 {
      let k = mk([4]u64{ x, x, x, x });
      return g(k);                              // borrow-not-from-source
  }
  ```
  Likewise a `via = g(k);` in a loop, read after it, with `k` local to
  the loop body, is `borrow-outlives-source`.
- Resolved (milestone 8.5, decisions P8 and P10): 7.5 now says that a
  second-class result borrows the place of every argument that holds a
  `fn` closure (as its value or in a tuple, optional or view struct), for
  named functions and function values alike, and that this borrow does
  not stop a conversion to a function type. Test:
  `07-memory/closure-argument-place-borrowed.bhop` (the program above, the
  loop, the reassignment of the verifier's `l1-fnvalue-closure-arg`, and a
  temporary closure made by a call).

### An interface that includes itself (8.1)

- Raised by: bootstrap milestone 8.5 (AG3, generics fixer).
- 8.1 lets an interface include others but does not say what a cycle of
  includes (`interface A: B`, `interface B: A`) is. bhopc reports
  `nesting-too-deep` at each interface on the cycle, the slug for
  includes nested more deeply than the compiler supports, since an
  include set of a cycle has no end.
- Suggested change: state in 8.1 that the includes of an interface form
  no cycle, and register a slug for it (or name `nesting-too-deep`), with
  a test.
- Resolved (milestone 8.5, decision N7): 8.1 now says the includes form
  no cycle (`interface-include-cycle`, registered, at each interface on
  the cycle; an interface reached twice by different paths is included
  once). Test: `08-generics/interface-include-cycle.bhop`.

### A slice result pointing into a view struct argument's own array (7.5)

- Raised by: bootstrap milestone 8.5, round 6 (found while checking Y5).
  Fixed in bhopc.
- Rule: a result that cannot hold a `&` (a slice, a `fn` closure) borrows
  only what a second-class argument borrows (Y5), so the callee may not
  return a borrow of the argument's own storage.
- Program: with `view struct W { a: [4]u8; s: []u8; }`,
  `fn W.sl(self) []u8 { return self.a[..]; }` must be
  `borrow-not-from-source` (and so must `fn sl2(w: W) []u8 { return
  w.a[..]; }`); before the fix it compiled, and
  `fn mk(x: []u8) []u8 { let w = W{ a = [_]u8{ 1, 2, 3, 4 }, s = x };
  return w.sl(); }` returned a slice of `mk`'s frame.
- The valid side is untested too: with `struct B { d: List[u8]; }`,
  `fn B.view(self) []u8` and `view struct W { s: []u8; b: B; }`,
  `fn g(w: W) []u8 { return w.b.view(); }` is valid (the list belongs to
  the caller's `W`). bhopc lends `w.b` by reference and the result borrows
  only what that argument borrows; nothing in the suite fails if the result
  borrows `w`'s own slot instead.
- Resolved (milestone 8.5, decision N17): both sides are tested by
  `07-memory/borrow-result-own-storage-of-argument.bhop`.

### A closure capturing a `mut self` view struct (5.11, 7.5)

- Raised by: bootstrap milestone 8.5, round 6 (attack3 d01). Fixed in bhopc.
- Rule: a closure that captures a `mut` parameter or `mut self` refers to
  the caller's variable, so the call's result borrows that variable itself.
- Program: `view struct W { s: []u8; }`,
  `fn W.get(mut self) fn() u8 { return fn() => self.s[50]; }`,
  `fn mk(x: []u8) fn() u8 { var w = W{ s = x }; return w.get(); }` must be
  `borrow-not-from-source` at `return w.get();`; before the fix it compiled
  and the closure read `mk`'s dead frame (ASan stack-use-after-scope).
- Resolved (milestone 8.5, decision N17): 5.11 and 7.5 now say that a
  closure capturing a `mut` parameter or `mut self` refers to the caller's
  variable, so a result holding it borrows that argument's place. Test:
  `07-memory/closure-captures-mut-self-receiver.bhop`.

### Function values: parameter types, and a generic function's callback result (3.7, 7.5)

- Raised by: bootstrap milestone 8.5, round 6 (attack3 c02). Fixed in bhopc.
- Rule 1 (3.7): a function converts only to a function type with the same
  parameter types. bhopc compared only the result and the modes, so
  `fn get2(s: S) i32` converted to `fn(ref S) i32` (and to `fn(i64) i32`),
  and the call passed a pointer where a struct was expected. Program:
  `let h: fn(ref S) i32 = get2;` must be `type-mismatch`.
- Rule 2 (7.5, the guard "decided from the declared type, before type
  arguments are substituted"): a generic function used as a value, whose
  parameter of a function type has a result written as a type parameter,
  must not be instantiated with a second-class type there. Program:
  `let g: fn(Mutex[List[u8]], fn(mut List[u8]) []u8) []u8 ! LockError = Mutex[List[u8]].lock;`
  then `let s = g(m, fn(t) => t[..])?;` lets `s` outlive the lock (ASan
  heap-use-after-free once the list grows). bhopc reports `type-mismatch`
  at the value. The spec states the guard for literals and calls; please
  confirm that it covers a generic function converted to a function type,
  and add a test.
- Resolved (milestone 8.5, decision N17): rule 1 is tested by
  `03-types/function-value-parameter-types.bhop`. For rule 2, 7.5 now says
  that converting a generic function to a function type may not
  substitute a second-class type for a type parameter that is a callback's
  result; test `07-memory/function-value-generic-callback-result.bhop`.

### Finalized Mutexes reached before their own finalization (7.9, Y4)

- Raised by: bootstrap milestone 8.5, round 6 (mutation testing). The new
  tests put the trigger before the `Mutex` in the node, so the Mutex's own
  finalization marks it before the trigger's `drop` runs, and nothing tests
  the mark made when the owner's `drop` returns (the node has none here).
  Program: `struct Node { mx: Mutex[Tag]; trig: Trig; me: ?ref Node; }`,
  with `Trig.drop` calling `fn lk(m: Mutex[Tag]) { _ = m.lock(...); }` on
  `o.mx`, must panic `finalized-write` at the `lock`. The same with `lk`
  calling the lock through a method value,
  `let g: fn(Mutex[Tag], fn(mut Tag)) void ! LockError = Mutex[Tag].lock;`,
  must panic too (the location is the runtime's, see DESIGN.md 11).
- Resolved (milestone 8.5, decision N17): the direct-call program is
  `07-memory/destroy-together-finalized-own-mutex-before-its-turn.bhop`.
  The method-value variant was parked until the result rule of 7.5 was
  settled for a type-parameter result and a closure argument (round 8
  gaps, item 1).
- Resolved (milestone 8.5, decision P10): `Mutex[Tag].lock` converts to
  `fn(Mutex[Tag], fn(mut Tag)) void ! LockError`, whose result is not
  second-class (7.5). The method-value variant is
  `07-memory/destroy-together-finalized-mutex-lock-method-value.bhop`.

### Milestone 8 review: surviving mutants and wrong answers (11, 12)

- Raised by: bootstrap milestone 8 review. Each was fixed in bhopc or the
  runtime, or was a mutant no test killed; the programs below are
  minimal tests for a test writer.
- M18, a `ref` argument of a spawned call (11.2): `fn f(r: ref Node) {}`
  and `scope { spawn f(new(Node{ v = 1 })); }` is
  `spawn-argument-not-sendable`; no test passes a `ref` (or a struct
  holding one) to a task by value.

### Two live elements of a view struct iterator returning slices (7.5)

- Raised by: bootstrap milestone 8.5, round 7 (H2, the parts rule).
- Test: `tests/conformance/07-memory/borrow-iterator-element.bhop`, line 31,
  expects `borrow-conflict` at the second `it.next()` while `a` is live.
- Spec 7.5 (the paragraph on results that can point at an argument's place,
  and the closing paragraph on iterators): a slice result "borrows only
  what the argument borrows", and an element returned by `next(mut self)`
  borrows the iterator "a view struct iterator only when the element can
  point at it". `Words.next(mut self) ?[]u8` returns a slice, which holds
  no `&` and so cannot point at the local `it`; `a` borrows only `text`,
  the second call lends `it` while nothing borrows it, and `rejected` is
  valid, as the spec's own `It.next` `?&u8` example is.
- Suggested change: drop the `//~` on line 31 (the function is then valid),
  or make the element type able to point at the iterator (for example
  `?&usize`, or a `?&[]u8` into a field), which keeps the conflict.
- Resolved (milestone 8.5, decision N1): the test contradicted 7.5. A
  `?[]u8` element cannot point at the iterator, so `Words` elements may be
  live together, and the test now says so. The conflict is kept with a
  second iterator, `Cursor`, whose `?&usize` element can point at its
  field `pos`.

### An optional field in a struct that derives `Format` (8.5)

- Raised by: bootstrap milestone 8.5 (AG10, generics fixer).
- Test: `tests/conformance/08-generics/clone-optional-managed.bhop` declares
  `struct S: Format, Clone { o: ?i32; r: ?str; n: ?ref Node; }` and expects
  `S{ o = null, r = x, n = Node{ v = 4 } }`.
- Spec 8.5, the `Format` row, lists primitive types, `str`, the numeric
  built-ins, arrays and tuples, the standard containers, `ref T`, `ref dyn I`
  and `shared T`, but not `?T`, and std 5.1 gives no `{}` form for an
  optional (`null`, or the value). By 8.3 the fields then do not conform,
  and bhopc reports `derive-field-not-conforming` at line 13. The `Clone`
  part of the test (8.5: `?T` is `Clone` when `T` is) passes when `Format`
  is dropped from the struct.
- Suggested change: either add `?T` when `T` conforms to the `Format` row
  with its form in std 5.1 (`null`, or the value's `{}` form), or drop
  `Format` from `S` and print the fields.
- Resolved (milestone 8.5, decision N2): `?T` stays not `Format` (8.5,
  std 5.1). `S` lists only `Clone`, and the test prints its fields with
  `??` and `if let`. Whether `?T` should be `Format` is left for the
  language owner.

### The second line of `contract-std-accessors-pure` (std 3)

- Raised by: bootstrap milestone 8.5 (AG7, generics fixer).
- Test: `tests/conformance/14-contracts/contract-std-accessors-pure.bhop`
  expects `2 1` from `io.print("{} {}\n", a + b - 1, m.len())`.
- `tag` inserts `"key"` into `m` (a new entry, then a replacement of its
  value, std 3 `Map.insert`) and returns `m.len()`, so `a` and `b` are both
  1, `m.len()` is 1, and the line is `1 1`. Every contract in the test holds
  and the final `push_bounded` panics as expected.
- The `//~ panic` marks line 41, the call of `push_bounded`, while the
  other `requires` tests (`requires-source-order.bhop`,
  `requires-checked-on-entry.bhop`) mark the failing clause, which is where
  bhopc reports it (line 15).
- Suggested change: expect `1 1`, or print `a + b` (`2 1`); move the
  `//~ panic` to line 15.
- Resolved (milestone 8.5, decision N3): the test now expects `1 1`, and
  the `//~ panic` marks the failing `requires` clause (line 15), as 14.2
  and the other `requires` tests say.

### A method value of `recv_op` as a `select` operand (11.5)

- Raised by: bootstrap milestone 8.5 (AK2, concurrency fixer).
- Test: `tests/conformance/07-memory/destroy-together-finalized-channel-select-recv-method-value.bhop`,
  line 23, binds `let f = Channel[Tag].recv_op;` and calls `f(c)` as the
  operand of a `select` arm on line 25, expecting the `//~ panic` there.
- Spec 11.5: "a method that makes one named as a value
  (`Channel[i64].recv_op` without a call), is an error
  (`op-outside-select`)". bhopc reports that at line 23.
- Suggested change: write the operand as `Channel[Tag].recv_op(c)` (or
  `c.recv_op()`) in the arm and drop the `let f`, which keeps what the test
  is about: a finalized channel reached by a `select`.
- Resolved (milestone 8.5, decision N4): the arm's operand is now
  `Channel[Tag].recv_op(c)`, a call through the type, as 11.5 allows; the
  `let f` is gone.

### `shared Atomic` in kernel code (12.2)

- Raised by: bootstrap milestone 8.5 (AK11, concurrency fixer).
- Test: `tests/conformance/12-kernels/kernel-atomic-bool.bhop`, line 11,
  declares `kernel fn mark(flag: shared Atomic[bool], hits: shared
  Atomic[u32], x: i64)` and passes the `share(...)` values from a
  `parallel for` body.
- Spec 12.2 admits `Atomic[T]` of an integer, float or `bool` type, but
  kernel code "does not use `ref`, `shared`, ...", so `shared Atomic[bool]`
  is not kernel-compatible and bhopc reports the parameter. The same
  program with `flag: Atomic[bool]`, `hits: Atomic[u32]` and locals
  `let flag = Atomic[bool].new(false);` prints `true 4` and is ASan-clean,
  as `std/atomic-zero-value.bhop` uses atomics in a `parallel for`.
- Suggested change: drop `shared` from the parameters and the `share(...)`
  calls, or, if a `shared Atomic` is meant to be kernel-compatible, say so
  in 12.2 and 3.1.
- Resolved (milestone 8.5, decision N5): 12.2 forbids `shared` in kernel
  code, so the parameters are `Atomic[bool]` and `Atomic[u32]`, and the
  atomics are locals of `main`.

### `once-cycle` for a task nested in the initializer's task (4.6)

- Raised by: bootstrap milestone 8.5 (AK11, concurrency fixer), from
  `tests/conformance/11-concurrency/once-let-poisoned-by-stop.bhop`, which
  printed `first: once-cycle` in about half the runs under
  `--sanitize=thread`.
- Spec 4.6: a read while the initializer runs panics with `once-cycle`
  "when it is in the task running the initializer, ... or in a task
  nested in that task through scopes". In the test, `leader` spawns
  `reader` and then reads `STARTED`; `reader` reads `STARTED` too, inside
  `LIMIT`'s initializer. When `leader` runs `STARTED`'s initializer while
  `reader` reads it, `reader` is nested in `leader`, so the literal rule
  makes the read `once-cycle`, by timing alone, though the initializer
  never waits for `reader` and no deadlock is possible.
- bhopc now applies the rule only to tasks nested through scopes entered
  while the initializer runs (DESIGN.md 7.9), which is the only nesting a
  wait could deadlock on; the test then passes in every run. The test is
  right; the spec's wording is wider than its purpose.
- Suggested change: in 4.6, "or in a task nested in that task through
  scopes entered by the initializer".
- Resolved (milestone 8.5, decision N6): 4.6 (and the `once-cycle` row of
  diagnostics.md) now name only tasks nested through scopes entered by the
  initializer. `11-concurrency/once-let-read-by-earlier-child-waits.bhop`
  checks that a task spawned before the initializer began waits.

### A closure returning a captured plain parameter (7.5, 5.11)

- Raised by: bootstrap milestone 8.5, round 5 (decision Y3).
- `07-memory/closure-returned-borrow.bhop` expects `borrow-not-from-source`
  on line 18, `fn from_plain(k: i32) fn() i32 { return fn() => k; }`.
  5.11 and 7.5 now say a closure copies an immutable parameter of a plain
  type, so it is not derived from the parameter and may be returned:
  `fn mk(t: [4]u64) fn() u64 { return fn() => t[3]; }` is valid, and
  `closure-captures-plain-parameter-by-copy.bhop` runs that form. bhopc
  follows the spec and accepts line 18; the test's header and that line
  need updating (the `from_local` case on line 14 stands).
- Resolved (milestone 8.5, decision Z7): the test contradicted 5.11 and
  7.5, which say a closure copies an immutable parameter of a plain type.
  Line 18 no longer expects an error, and the header says why; the
  `from_local` case stands.

### A generic type listing `Eq` beside an `eq` that is not `pure` (8.3, 8.5)

- Raised by: milestone 8.5 implementation (decision V6).
- `derive-listed-impure-method` makes a declared `eq` or `cmp` that is not
  `pure`, beside a listing of `Eq` or `Ord`, a `does-not-conform` error at
  the listing (8.3, 8.5: `Eq` requires `pure fn eq`). In
  `08-generics/instantiation-cycle-constraint.bhop`, `struct Pe[T]: Eq`
  declares `fn Pe[T: Plain + Eq].eq(self, o: Pe[T]) bool`, which is not
  `pure`, and the test expects no error there, only the
  `instantiation-cycle` at `a == a`.
- By the same rule `Pe` would be `does-not-conform`, and `a == a` would
  then have no `eq` to call. bhopc checks the rule only for types that are
  not generic, so that the test passes. Proposed fix: mark that `eq`
  `pure` in the test (its body is pure), after which bhopc can check
  generic types too.
- Resolved (milestone 8.5, decision W6): the test contradicted 8.3 and 8.5.
  Its `eq` is now `pure` (its body was pure already), so `Pe` conforms to
  `Eq` and only the `instantiation-cycle` at `a == a` is reported. 8.3 now
  says that a listing on a generic type is checked whatever its type
  arguments, and `08-generics/derive-listed-impure-method-generic.bhop`
  checks that bhopc reports `does-not-conform` there.

### Writes of different part forms in one `parallel for` (11.6)

- Raised by: bootstrap milestone 8 review.
- 11.6 names the iteration's part of an enclosing value (`xs[i]`, a row,
  `xs[i*k..(i+1)*k]`) but not what happens when one body writes the same
  value through parts of two forms: `data[i*2..(i+1)*2][0] = ...;` and
  `data[i*3..(i+1)*3][0] = ...;` overlap across iterations (iteration 1's
  second part, elements 3 to 5, holds element 4 of iteration 2's first),
  so the iterations are not disjoint. bhopc reports
  `parallel-for-write-outside-part` at the second form, and
  `parallel-for-read-outside-part` for a read of another form than the
  writes'. The spec should state that one loop's parts of a value all
  have one form.
- Resolved (milestone 8): spec 11.6 now states that the parts of one
  enclosing value all have one form in a body, fixed by the body's first
  write to it in source order; a write in another form is
  `parallel-for-write-outside-part`, and a read in another form of a value
  the body writes is `parallel-for-read-outside-part`, as bhopc reports.

### A kernel function given a closure parameter of a non-kernel function (12.2)

- Raised by: bootstrap milestone 8 review (k13, k14).
- A kernel function with closure parameters is specialized for each
  closure passed (12.2). A non-kernel function that forwards its own `fn`
  parameter to one (`fn outer(f: fn(i64, usize) i64) i64 { return
  par.reduce(0..1000, 0, f, add); }`) passes a closure whose body is not
  known there, and the closure may write captures
  (`outer(fn(acc, i) { calls += 1; return acc + 1; })`). bhopc exits 2
  ("this closure passed to a kernel function"). The spec should say
  whether this is an error (`kernel-closure-unknown`, or
  `non-kernel-call`), or whether the check moves to `outer`'s callers.
- Resolved (milestone 8): spec 12.2, "Closures in kernel code": from code
  that is not kernel code, a closure passed to a kernel function's closure
  parameter is a function literal, the name of a kernel function, or a
  `let` local bound to one of these; any other closure, such as `outer`'s
  parameter `f`, is an error with the new slug `kernel-closure-unknown`.

### Rules in the spec that have no slug

- Raised by: bootstrap milestone 1
- The spellings of the `spawn`/`scope` options, and of `result` and
  `cancelled`, have no registered diagnostic. Review verdict: the parser
  cannot check them (`spawn (s) f()` names a scope; `result` is an ordinary
  name outside `ensures`). They belong to milestones 3 and 8, with slugs
  added then.
- Milestone 3 (`result`, `old`): no new slug is needed. Outside `ensures`
  they are ordinary names (2.5), so a use that names nothing is
  `undefined-name`; `14-contracts/result-old-outside-ensures.bhop` tests
  both sides. Still open for milestone 8: `cancelled` outside a `select`
  arm and misspelled `spawn`/`scope` options (`spawn (s, contaned) f()`,
  `scope (timout = ...)`), which need slugs of their own.
- Resolved (milestone 8): `docs/diagnostics.md` registers `unknown-option`
  (11.2, 11.3, A.4, A.5) for a `spawn` or `scope` option the spec does not
  define, also a flag given a value; `11-concurrency/spawn-options.bhop`
  tests it. `cancelled` outside a `select` arm needs no slug of its own:
  it is an ordinary name there, so a use that names nothing is
  `undefined-name`, as for `result`.

### Build cache: refined module-level constants of other modules (test-contract 7, spec 14.4)

- Raised by: bootstrap milestone 7 review (findings 1, 2 and 5; mutant
  M20). Fixed in bhopc; no scenario in `tests/build/` covers it, and
  M20 (the refined constants left out of `main`'s key) passes all 85.
- Rule: a cached build gives the program a build from scratch gives
  (test-contract 7). Before `main` starts, every module-level constant
  whose value must meet a `where` predicate checked at run time is
  checked, whichever module declares it, and the panic names the
  constant's initializer (14.4).
- Scenario A (adding one). Step 0: `prog/a/a.bhop` holds
  `pub pure fn ok(x: u8) bool { return x <= 100; }` and
  `pub type P = distinct u8 where ok(self);`; `prog/main.bhop` holds
  `import "std/io"; import "a"; pub fn main() { io.print("{}\n", a.ok(1)); }`.
  Build with a cache: prints `true`. Step 1: append `let Y: P = 120;` to
  `a.bhop` and build with the same cache: must panic with
  `refinement-failed` at `prog/a/a.bhop:3:12` and exit 101, as from
  scratch (bhopc printed `true`).
- Scenario B (positions). Start from step 1 above, build; then insert a
  first line `// a new first line` into `a.bhop` and build again: the
  panic is at `prog/a/a.bhop:4:12` (bhopc reported `3:12`).
- Scenario C (remove, then add back with other values): from step 1,
  build with `a.bhop` at step 0's text, then with `let Y: P = 130;`, then
  with `let Y: P = 20;`; each run's output equals a scratch build's.
- Resolved (milestone 7 test round): scenarios A and C are
  `tests/build/stale-refined-constant-added` (add `Y`, remove it, add it
  back as 130, make it 20, return to the first `Y`), and scenario B is
  `tests/build/stale-refined-constant-line-shifts`. Both fail on M20 and
  pass on bhopc.

### Build cache: a public field default naming a constant of its module (test-contract 7.3 rule 3, spec 10.3)

- Raised by: bootstrap milestone 7 review (finding 4; mutant M01, which
  drops the field default's value from the check interface and passes
  all 85 scenarios; the scenario below kills it).
- Rule: a type's check interface includes its fields' defaults, so a
  user in another module is checked (and generated) again when a
  default's value changes, even when no token of the type changes.
- Scenario: `prog/config/config.bhop` holds `const DEFAULT: u32 = 4;
  pub struct Config { pub threads: u32 = DEFAULT; pub limit: u64; }`;
  `prog/main.bhop` holds `import "config"; pub fn main() { let c =
  config.Config{ limit = 10 }; kprint("{} {}\n", c.threads, c.limit); }`.
  Build with a cache (`4 10`), change `DEFAULT` to 8, build again: must
  print `8 10`.
- Resolved (milestone 7 test round): written as
  `tests/build/stale-field-default-const`, which fails on M01 (`4 10` in
  step 1) and passes on bhopc.

### Build cache: the facts of a translation unit (test-contract 7, DESIGN.md 9.8, 9.9)

- Raised by: bootstrap milestone 7 review (mutant M19, the
  translation-unit memo ignoring the program-wide facts it read, such as
  which object types are marked; the scenario below kills it, no
  scenario in `tests/build/` does).
- Rule: a cached build gives the executable and the run a build from
  scratch gives. A module whose own source is unchanged must still be
  compiled again when another module's edit changes whether a type it
  uses is borrowed through a `ref` (the marks of 7.6).
- Scenario: `prog/a/a.bhop` holds `pub struct H { pub items: List[i64];
  pub n: i64; } pub fn set(h: ref H) { h.n = 5; } pub fn get(h: ref H)
  i64 { return h.n; }`; `prog/main.bhop` holds
  `import "a"; fn f(n: i64, h: ref a.H) { a.set(h); kprint("{}\n", n); }
  pub fn main() { let h = new(a.H{ items = .new(), n = 1 }); let h2 = h;
  f(h.n, h2); kprint("{}\n", a.get(h)); }`. Build with a cache (prints
  `1` and `5`). Then make `f`'s parameter `n: mut i64` and the call
  `f(mut h.n, h2)` and build again: must panic with
  `exclusivity-violation` at `prog/a/a.bhop:2:24`, as from scratch. Then
  restore the first `main.bhop`, build (`1`, `5`), and repeat the edit:
  the same panic.
- Resolved (milestone 7 test round): written as
  `tests/build/stale-ref-borrow-marks-other-module`; step 1 gives `a.bhop`
  only the `//~ panic` annotation, a comment that moves no token. It fails
  on M19 (prints `5`, no panic) and passes on bhopc.

### Assignment into an object whose old value's `drop` reassigns the `ref` (7.6, 6.2)

- Raised by: bootstrap milestone 6, part 2 (review); left open by the
  milestone 6 leftovers round.
- In the `List.clear` program of the resolved entry "Calls into std that
  reach a borrowed object", `h.c.items = .new();` in place of `clear()`
  destroys the old list, whose element's `drop` assigns `h.c`, freeing
  the `C` that holds the place being assigned. 7.6 keeps a loaded `ref`
  alive only while a borrow passes through it, and does not say whether
  an assignment to a place reached through a loaded `ref` is such a
  borrow. Expected by memory safety alone: `drop 1`, `end`, and no use of
  freed memory. The spec should say so before a test is written.
- Resolved (user decision, 2026-10-16), as bhopc implements it: 6.2 now
  says an assignment evaluates the right side, moves the old value out,
  stores the new one, then destroys the old one; 7.6 says an assignment
  through a `ref` loaded from a field keeps that `ref` alive while the
  old value is destroyed, with no mark and no trap. Test:
  `07-memory/assign-through-ref-replaces-then-drops.bhop`. The program
  above prints `drop 1` and `end`, clean under `--sanitize`.

### Function literals in a field default and in an untyped `const` (4.4, 4.6, 5.9)

- Raised by: the milestone 6 leftovers round.
- `struct S { x: i64 = (fn() => 3)(); }`: 4.4 allows a field default that
  is "a call whose arguments are constant expressions", and this call has
  no arguments, so read literally it is valid and gives 3 at each use.
  bhopc reports `non-constant-initializer`, whose row in diagnostics.md
  names only `const` and module-level `let` initializers; no slug names a
  non-constant field default. The spec should say whether the callee of
  such a call must be a named function, and which slug a non-constant
  field default reports.
- `const E = fn() => 3;` breaks two rules: the initializer is not a
  constant expression (`non-constant-initializer`), and the `const` has a
  second-class type, `fn() i64` (4.6, `second-class-storage`). bhopc
  reports only the first. The spec should say whether both are reported.
- Resolved (overseer, 2026-10-16), as bhopc implements it: 4.4 now says a
  field default may call only a named function (a function, or an
  associated function or method reached through a type); any other call
  is `non-constant-initializer`, whose row now covers field defaults. 4.1
  says an untyped `const` with a non-constant initializer has no type, so
  only `non-constant-initializer` is reported. Both forms were added to
  `04-declarations/function-literal-constant-initializer.bhop`.

### A `match` or `if let` binding into an object, modified through an alias (6.6, 7.6)

- Raised by: bootstrap milestone 6, part 2.
- 6.6 borrows the matched value while the arm's bindings are live, and
  7.6 checks a borrow into a managed object at run time. bhopc did not
  mark the scrutinee, so a write through another reference to the object
  changed the payload under the binding, and the program printed `0`:

```c
enum S { A { v: i64; } B; }
struct H { s: S; }
fn poke(h: ref H) { h.s = .B; }
pub fn main() {
    let h = new(H{ s = .A{ v = 1 } });
    let h2 = h;
    match (h.s) {
        A(a) => { poke(h2); kprint("{}\n", a.v); }
        B => {}
    }
}
```

  Expected: `panic[exclusivity-violation]` at the assignment in `poke`.
  The same holds for `if let (A(a) = h.s) { poke(h2); kprint("{}\n", a.v); }`.
  An arm that uses its binding only before `poke` must not panic.
- Resolved (milestone 6 leftovers round): written as
  `07-memory/exclusivity-match-binding-alias.bhop` and
  `exclusivity-if-let-binding-alias.bhop`. Each first uses the binding
  only before `poke` (valid), then before and after it (the trap, at the
  assignment in `poke`).

### A borrow into an object assigned to an existing local (7.6)

- Raised by: bootstrap milestone 6, part 2.
- A borrow held in a local is marked while it is live (7.6), also when
  it is assigned to a `var` after its declaration. bhopc marked only
  initializers, so this program printed `5` and `3`:

```c
struct A { v: i64; w: i64; }
fn poke(x: ref A) { x.v = 3; }
pub fn main() {
    let a = new(A{ v = 1, w = 2 });
    let b = new(A{ v = 5, w = 6 });
    var s = &b.v;
    kprint("{}\n", s);
    s = &a.v;
    poke(a);
    kprint("{}\n", s);
}
```

  Expected: `5` on standard error, then `panic[exclusivity-violation]` at
  the assignment in `poke`. Once `s` is reassigned, its earlier borrow of
  `b` holds no mark: `poke(b)` after `s = &a.v` must not panic.
- Resolved (milestone 6 leftovers round): written as
  `07-memory/exclusivity-borrow-assigned-to-local.bhop`, with `poke(b)`
  after `s = &a.v` printing `3` before the trap.

### A value computed from a held borrow into an object (7.6)

- Raised by: bootstrap milestone 6, part 2 (review).
- A borrow held in a local keeps its mark, and the keep-alive of a `ref`
  loaded from a field, for as long as the borrow is live (7.6). That
  includes what is computed from it and used later: the slice of an
  `&List` passed as a `[]T` argument, `s[i]`, `for (x in s)`, and a
  `str` read from a payload binding. bhopc popped the mark at the
  holder's last use, before the derived value was used: a
  use-after-free, where 7.6 requires a trap or a kept object.

```c
struct H { items: List[i64]; }
fn use(xs: []i64, b: ref H) i64 { for (k in 0..64) { b.items.push(k); } return xs[0]; }
pub fn main() {
    let a = new(H{ items = List.from([_]{ 41 }) });
    let b = a;
    let s = &a.items;
    kprint("{}\n", use(s, b));
}
```

  Expected: `panic[exclusivity-violation]` at the `push`. With
  keep-alive (expected: `9`; also with `for (x in s)`, `let t = s;
  t[1]` and `s[0..2][1]`):

```c
struct C { items: List[i64]; }
struct H { c: ref C; }
fn H.reset(mut self) { self.c = new(C{ items = .new() }); }
pub fn main() {
    let h = new(H{ c = new(C{ items = List.from([_]{ 4, 9 }) }) });
    let h2 = h;
    let s = &h.c.items;
    h2.reset();
    kprint("{}\n", s[1]);
}
```

  And a match binding reached through a loaded `ref` whose payload holds
  a `str` (expected: `7 x5`):

```c
import "std/fmt";
enum S { A { v: i64; w: str; } B; }
struct C { s: S; }
struct H { c: ref C; }
fn poke(h: ref H) { h.c = new(C{ s = .B }); }
pub fn main() {
    let h = new(H{ c = new(C{ s = .A{ v = 7, w = fmt.str("x{}", 5) } }) });
    let h2 = h;
    match (h.c.s) {
        A(a) => { poke(h2); kprint("{} {}\n", a.v, a.w); }
        B => {}
    }
}
```
- Resolved (milestone 6 leftovers round), written as:
  - `07-memory/exclusivity-held-borrow-slice-argument.bhop`: the `[]T`
    argument, trapping at the `push`;
  - `keep-alive-held-borrow-derived.bhop`: `s[1]`, `for (x in s)`,
    `let t = s; t[1]`, `s[0..2][1]` and the `[]i64` argument, each
    reading the old list after `reset`, whose `drop` overwrites the list
    so that a read after it cannot give 9;
  - `keep-alive-held-borrow-element-receiver.bhop`: the same index, copy
    and slice forms, with the element of a `List[D]` as the receiver of a
    method that prints, so the order of `read` and `drop` shows whether
    the object was kept. bhopc fails it today: it destroys the old object
    before the call (a use after free);
  - `keep-alive-match-loaded-ref.bhop`: the reviewer's case, a `match
    (h.c.s)` whose payload holds a `str` and a `List`, read after `poke`
    replaces `h.c`.

### Calls into std that reach a borrowed object (7.6)

- Raised by: bootstrap milestone 6, part 2 (review).
- 7.6 omits a mark only when no argument, closure capture or other
  borrow can reach the object, whoever the callee is. bhopc never marked
  calls into std, nor kept their objects alive. `List.retain`'s closure
  reaches the list through a capture, and an element `drop` run by
  `List.clear` reassigns the `ref` the borrow passed through:

```c
struct H { items: List[i64]; }
pub fn main() {
    let h = new(H{ items = List.from([_]{ 1, 2, 3 }) });
    let h2 = h;
    h.items.retain(fn(x) {
        for (k in 0..8) { h2.items.push(k); }
        return x > 1;
    });
    kprint("{}\n", h.items.len());
}
```

  Expected: `panic[exclusivity-violation]` at the `push` (bhopc printed
  `2`; with `List[str]` it leaked the pushed strings).

```c
struct H { c: ref C; }
struct C { items: List[E]; }
struct E { id: i64; h: ref H; }
fn E.drop(mut self) {
    kprint("drop {}\n", self.id);
    self.h.c = new(C{ items = .new() });
}
pub fn main() {
    let h = new(H{ c = new(C{ items = .new() }) });
    h.c.items.push(E{ id = 1, h = h });
    h.c.items.push(E{ id = 2, h = h });
    h.c.items.clear();
    kprint("end\n");
}
```

  Expected: `drop 2`, `drop 1`, `end` on standard error, exit 0, no
  leak under `--sanitize` (bhopc freed `h.c` during `clear`). The same
  program with `h.c.items = .new();` in place of `clear()` (one element)
  also freed the object under the assignment; it should print `drop 1`
  and `end`. 7.6 does not mention assignment: the program is valid, and
  memory safety alone decides it.
- Resolved (milestone 6 leftovers round): written as
  `07-memory/exclusivity-std-closure-capture.bhop` and
  `keep-alive-std-call-element-drop.bhop`. In the second, `C` has a
  `drop` that prints, so the order shows that the `C` being cleared
  outlives `clear` while the one the first element installed is released
  by the second.
- Not tested: the assignment variant (`h.c.items = .new();`, whose old
  value's `drop` reassigns `h.c`). The spec does not yet say whether the
  place assigned keeps its object alive while the old value is destroyed;
  see its entry under Open.

### Indexing a borrow of an N-dimensional view (3.6, 5.7)

- Raised by: bootstrap milestone 6, part 2 (review); also at milestone 5.
- `&` of a view block gives a `&[,,]T`, which `c[i, j, k]` indexes
  through the reference. bhopc lowered it as a slice index, and the C
  compiler failed.

```c
pub fn main() {
    var a = [24]i32{};
    for (i in 0..24) { a[i] = i as i32; }
    let r3 = a.reshape(2, 3, 4);
    let c = &r3[1..2, 2.., 0..2];
    kprint("{}\n", c[0, 0, 1]);
}
```

  Expected: `21`.
- Resolved (milestone 6 leftovers round): written as
  `07-memory/view-block-borrow-index.bhop`, with a rank-2 block beside the
  rank-3 one.

### A function literal in a constant context (4.6)

- Raised by: bootstrap milestone 6, part 2 (review); also before.
- A module-level `let` or `const` initializer and a field default must be
  constant. bhopc crashed (exit 139) on a function literal there:
  `let E: ref fn(i32) i32 = fn(x: i32) => x * 3;`, `const E = fn() => 3;`,
  `let E: i64 = (fn() => 3)();`, `struct S { x: i64 = (fn() => 3)(); }`,
  each with `pub fn main() {}`. Expected: `non-constant-initializer` on
  the line of the literal.
- Resolved (milestone 6 leftovers round), in part: written as
  `04-declarations/function-literal-constant-initializer.bhop`, with the
  module-level `let` of a `ref fn`, a called literal in a module-level
  `let`, and a `const` written with a `ref fn` type. Two forms are left
  out; see their entry under Open.

### `fail e` of a captured `catch` binding (9.8, 5.11)

- Raised by: the compile-cost round review of bhopc.
- A function literal inside a `catch (e)` handler that does `fail e` on
  the captured binding must fail with that error. bhopc used the
  enclosing body's copy of the caught union as a local of the literal's
  body: the C did not compile, or, when local ids lined up, the literal
  read the wrong local.

```
enum E: Format { A; B; }
fn g(x: i32) i32 ! E { if (x > 0) { fail .B; } return x; }
fn call(h: fn() void ! E) void ! E { h()?; }
fn f(x: i32) void ! E {
    let y = g(x) catch (e) {
        let h = fn() void ! E { fail e; };
        call(h)?;
        return;
    };
    kprint("{}\n", y);
}
pub fn main() i32 { f(5) catch (e) { kprint("err {}\n", e); return 1; }; return 0; }
```

  Expected: `err B` on standard output, exit status 1.
- Resolved (milestone 6 decision round): written as
  `09-errors/fail-captured-catch-binding.bhop` (milestone 4). The
  program prints with `kprint`, so `err B` is expected on standard
  error, not standard output, with exit status 1.

### A field default checked at run time by its `where` predicate (14.4)

- Raised by: the compile-cost round review of bhopc.
- A field default converted into a type whose predicate calls a function
  is checked where a literal that leaves the field out is evaluated.
  bhopc built these programs without the check, and they printed `101`:

```
pure fn at_most_100(n: u8) bool { return n <= 100; }
type Checked = distinct u8 where at_most_100(self);
struct S { p: Checked = 101; q: u8 = 0; }
pub fn main() { let s: S = .{ q = 1 }; kprint("{}\n", s.p as u8); }
```

  Expected: `panic[refinement-failed]`. The same holds for `S{}`, for a
  field of type `?Checked`, `[2]Checked` or `(u8, Checked)`, for a generic
  struct's field and for a variant's payload field.
- Resolved (milestone 6 decision round): written as
  `14-contracts/refinement-field-default.bhop` (`.{ q = 1 }`),
  `refinement-field-default-composite.bhop` (`?Checked`, `[2]Checked` and
  `(u8, Checked)` fields, the last in a variant's payload) and
  `refinement-field-default-generic.bhop` (a generic struct's field).

### A module-level optional constant checked at run time (14.4, 3.10)

- Raised by: the compile-cost round review of bhopc.
- `let O: ?Checked = 101;` at module level (with `Checked` as above) must
  panic with `refinement-failed` before `main` starts. bhopc lost the
  check when it wrapped the value into the optional, and the program ran.
- Resolved (milestone 6 decision round): written as
  `14-contracts/refinement-module-optional-constant.bhop`.

### Nested scopes that each own a value moved on one branch (C5)

- Raised by: the compile-cost round review of bhopc.
- No generator in `tests/scale/` covers drop flags in deeply nested
  scopes. Generator: `n` levels, each declaring `var l<i> =
  List[i64].new();`, then `if (x > <i>) { t += eat(l<i>); }` (with `fn
  eat(l: move List[i64]) i64`), then opening `if (x != <i>) {`; at the
  bottom `t += step(x)?;` (a function returning `i64 ! E`), then the `n`
  closing braces, in one function returning `i64 ! E`; `BUILD = True`,
  sizes 60 and up. gcc's jump threading made `bhopc build` grow about 3
  times per doubling of `n` until the function passed bhopc's `-O0`
  threshold.
- Resolved (milestone 6 decision round): written as the generator
  `tests/scale/nested_scope_moves.py`, `BUILD = True`, at depth 60 (so
  `4n` is 240 levels, within bhopc's parser limit).

### Two instantiations on line 38 of `instantiation-cycle-constraint.bhop` (8.4)

- Raised by: bhopc, implementing methods' own vertices (commit dc8e618).
- `consume(Res[(T, T)]{ items = .new() });` in `Res[T].drop` holds two
  instantiations that each add a growing edge on a cycle: the call of
  `consume` (an edge from `drop`'s `T` to `consume`'s `U`, back through
  `U`'s edge to `drop`) and the written type `Res[(T, T)]` (an edge from
  `drop`'s `T` to `Res`'s `T`; `Res`'s `T` is a type parameter of a
  declaration of the module, so it has an edge to each parameter of each
  `drop` method, closing `drop.T -> Res.T -> drop.T`). 8.4 reports a
  growing edge on a cycle "at the instantiation that adds it", so two
  `instantiation-cycle` errors are due on that line (columns 5 and 13),
  but `//~ error[instantiation-cycle]` means exactly one (test contract,
  section 3). Suggested fix: annotate the line
  `//~ error[instantiation-cycle] error[instantiation-cycle]`, or split
  it, e.g. `let r = Res[(T, T)]{ items = .new() };` (the growing type)
  and `consume(r);` on separate lines, each marked.
- Resolved: the test was wrong. The line is split into the written type
  and the call, each marked; the spec now also names implied method calls
  (operators, `for`, indexing, destruction) as instantiations.

### Does a pack argument have an expected type? (8.2 rule 1, 4.2)

- Raised by: the conformance tests of the compile-cost decisions.
- Rule 1 of 8.2 now says that when a generic call's result type `R` is a
  type parameter not yet known, `R` is equated with the expected type `X`.
  If an argument of a pack `..dyn Format` has the expected type
  `dyn Format`, then `kprint("{}\n", quad(a))` with `fn quad[T: Integer](x:
  T) T` makes `T` `dyn Format`, and `a: u8` no longer matches.
  `08-generics/infer-call-as-pack-argument.bhop` and many run tests that
  print a generic call's result (such as `nested-instantiation.bhop`)
  assume the pack gives no equation. The list of expected types in rule 1
  names "a parameter type" but not a pack. The spec should say that a pack
  argument has no expected type for rule 1 (only the conversion to `dyn I`
  after the arguments decide), or that an expected `dyn I` gives no
  equation even for a bare type parameter. The same question arises for a
  `dyn I` parameter: `describe(id(c))`.
- Resolved (audit of the compile-cost decisions): an expected `dyn I`,
  `ref dyn I` or `shared dyn I` gives no equation, even for a result that is
  a bare type parameter: the arguments decide and the result converts. This
  is what the compile-cost study (3.6) recommended. 8.2 rule 1 now says so
  first, with `describe(id(c))` and a pack argument as examples, so
  `infer-call-as-pack-argument.bhop` and the run tests stand.

### Polymorphic recursion (8.2, 8.4)

- Raised by: bootstrap milestone 4 review.
- 8.4 compiles a generic function once per type argument, but nothing in
  chapter 8 bounds the instances: `fn f[T](x: move T, n: u32) u32 { if (n
  == 0) { return 0; } return f(W{ x = x }, n - 1); }` needs `f[W[i32]]`,
  `f[W[W[i32]]]`, and so on without end. bhopc stops at 10000 instances
  and reports "not implemented" (exit 2). The spec should say whether
  such a program is an error (and register a slug, such as
  `unbounded-instantiation`) or what an implementation may do.
- Resolved (compile-cost decisions): such a program is an error. 8.4
  defines a module's instantiation graph; a growing edge on a cycle is
  `instantiation-cycle` (or `type-expansive` for a type declaration),
  reported at the instantiation that adds it, before any instance is made.
  A type that an instance needs and that is deeper than 64 (3.10) is
  `type-too-deep`. Tested by `08-generics/instantiation-cycle.bhop`,
  `instantiation-cycle-valid.bhop`, `instantiation-cycle-method-prefix.bhop`,
  `type-expansive.bhop`, `recursive-generic-type.bhop`,
  `type-too-deep-instance.bhop` and `03-types/type-too-deep.bhop`.

### A `pure fn` literal that assigns to a captured variable (3.7, 14.1)

- Raised by: bootstrap milestone 5 review (bhopc accepted a pure literal
  that assigned to a capture).
- Resolved (milestone 5 closing round): 14.1 and 5.11 say a function
  literal checked as pure may read its captures but not modify them
  (`impure-operation` at the assignment, compound assignment, `mut`
  argument or receiver, or `&mut`); its own locals and `mut` and `move`
  parameters stay mutable. Tested by `14-contracts/pure-literal-captures-read-only.bhop`.

### Missing tests of the milestone 5 review (3.1, 4.8, 6.5, 7.3, 7.5, 8.4, 14.1)

- Raised by: bootstrap milestone 5 review.
- Resolved (milestone 5 closing round), each as a conformance test:
  - lending a `[]mut` or `&mut` value again:
    `07-memory/borrow-mutable-view-lent-again.bhop`;
  - `for (mut x in a)` with a live shared borrow of `a`:
    `07-memory/borrow-for-mut-shared-borrow-live.bhop`;
  - borrow and move errors in a generic body, instantiated or not:
    `08-generics/generic-body-borrow-move-errors.bhop`;
  - storing into a local view struct built from a parameter:
    `07-memory/borrow-stored-into-local-view-struct.bhop`;
  - a parameter named like its function's decorator:
    `04-declarations/decorator-name-not-hidden-by-parameter.bhop`, with 4.8
    now saying the decorator's name is looked up at module level;
  - a function literal bound to a local of a `pure fn`:
    `14-contracts/pure-function-local-literal.bhop`, with 14.1 and 5.11 now
    saying a literal in a `pure` function is checked as pure code.

### Missing tests for implicit members and array literal elements (5.8, 5.12)

- Raised by: bootstrap milestone 4 (bhopc accepted `.Name`, `.{ ... }` and
  `null` elements after a typed element of an array literal, and reported
  `type-mismatch` for `.Name`, `.Name{ ... }` and `.{ ... }` without an
  expected type).
- Resolved (milestone 5 test round): written as
  `05-expressions/array-literal-elements-without-expected-type.bhop` and
  `05-expressions/implicit-member-without-expected-type.bhop`, each with the
  accepted forms beside the rejected ones.

### Missing test for moves of type-parameter values (8.4)

- Raised by: bootstrap milestone 4 (bhopc accepted a second use of a moved
  value of a type parameter without `Plain`).
- Resolved (milestone 5 test round): written as
  `07-memory/move-generic-use-after-move.bhop`, with the four rejected bodies
  and the `T: Plain`, `break` and borrowed-parameter forms that are accepted.

### Missing test for the derived `eq` of a vector field (8.3, 8.5)

- Raised by: bootstrap milestone 4 (bhopc compared a vector field with IEEE
  `==` while a scalar float field used the total order).
- Resolved (milestone 5 preparation): 8.5 now says the `eq` of a vector,
  matrix or complex value compares the parts by the total order, and
  `08-generics/derive-eq-vector-field.bhop` tests it, with
  `vector-eq-total-order.bhop` and `matrix-complex-eq-total-order.bhop`.

### Listing a non-interface after `:` (8.3)

- Raised by: bootstrap milestone 3 closing round. Listing anything but an
  interface after `:` (or, on an enum, its leading integer type), such as
  a struct, a primitive type on a struct or a predeclared interface name
  that the module hides with a struct, had no slug.
- Resolved (milestone 4): `not-an-interface` is registered in
  `docs/diagnostics.md` and tested by
  `04-declarations/predeclared-interface-hidden.bhop`. A name that names
  nothing is `undefined-name`.

### `T: Float` treated as copyable in `distinct-refined-not-number.bhop`

- Raised by: bootstrap milestone 4, part 1.
- `08-generics/distinct-refined-not-number.bhop` line 14 declares
  `fn root[T: Float](a: T) T { return a; }` and expects no error. 8.4 says
  that `T` "is treated as move-only unless constrained by `Plain`, and
  values of `T` cannot be implicitly copied", and that the `max` example
  "fails because `a` is a borrowed parameter, and returning it would require
  a copy". `Float` does not include `Plain` (the 8.5 table), and 12.4 writes
  `kernel fn scale[T: Plain + Number]`, listing `Plain` beside `Number`. So
  line 14 is `move-out-of-borrow`, which bhopc reports. Either the test
  should write `T: Plain + Float`, or the spec should say that `Number`,
  `Integer` and `Float` imply `Plain`.
- Resolved (milestone 4): the test contradicted 8.4. Line 14 now returns
  `a * a`, so it still tests only that `root(r)` fails `Float`.

### `catch (e) fail e` that converts the error (9.8)

- Resolved (milestone 3 close): 9.8 says `fail e` of the caught error,
  written as that name, continues its trace also when it converts the error
  implicitly to `Error` or into an `@from` variant, as `?` does.

### Spec and test editorial issues (milestone 3 close)

- Resolved: the 4.1 example is inside a function, 4.4 and 9.2 are rewrapped,
  and `refinement-compound-assignment.bhop` moved to `03-types/`.

- The operand of `old` cannot use `result` or names bound elsewhere in its
  clause, such as quantifier variables (`undefined-name`); names it binds
  itself are allowed (14.2).
- `no-zero-value` is registered: `[N]T{}` with `N > 0`, a module-level `var`
  without an initializer, and `take` need a type with a zero value; `str`'s
  is `""`, and `distinct A` of a refined `A` has none (4.1).
- A return trace belongs to the error: `fail` starts it, `?` adds to it,
  storing the union keeps it, and bounded storage may lose only its oldest
  locations (9.8).
- `nesting-too-deep` is registered in `docs/diagnostics.md` under
  "Implementation limits", as an error that is never `syntax-error`.
- CHEATSHEET.md no longer advises wrapping a match expression in parentheses
  to use it as a statement; by 6.9 that is `invalid-expression-statement`.
- `fn f();` outside an interface is `missing-function-body` (A.2, A.7).
- Quantifiers are allowed exactly in the places 14.5 now lists; elsewhere
  `quantifier-outside-contract`.
- `\xHH` is at most `\x7F` in `"..."` and character literals, any byte in
  `b"..."` and `c"..."` (2.7); `'\x41'` is valid.
- Whitespace is space, tab, LF and CR; other control characters outside
  comments and literals are `invalid-character` (2.1). CRLF in a raw string
  reads as LF.
- `a[i..=]` and `a[..=]` are `inclusive-range-without-end` (5.7, A.7).
- Misplaced underscores in numbers are one `malformed-number` (2.7).
- Test format (test-contract 3): a bare `//` is an empty output line;
  near-miss directive spellings, annotations beside `expect-` directives,
  and `expect-panic` with an `expect-exit` other than 101 are malformed;
  missing `expect-stdout` means empty output; each diagnostic is reported
  exactly once. `//~` counts anywhere, even inside a string literal.
- bhopc's readings of the questions left by those tests are adopted:
  `i..=` outside a slice is only `inclusive-range-without-end`; a body-less
  `lemma fn` is `missing-function-body`; underscores in floats follow the
  integer rule and exponents have none; control characters inside literals
  are accepted; DEL is `invalid-character`, C1 controls
  `non-ascii-identifier`; `\xHH` digits may be lowercase; a quantifier in a
  closure inside a contract clause is allowed, and `decreases` may hold one.
- A hexadecimal float needs both a `.` and a `p` exponent (2.7).
- `tools/grammar/check.py`'s lexer follows the new chapter 2 rules.
- An untyped constant operand of `as` gets no type from the conversion and
  no default type; the conversion applies to its exact value at compile time,
  and one that would trap is `constant-overflow` (5.6, 5.9, 2.7).
- A union literal names exactly one field, `Bits{ f = 1.0 }`, needs no
  `unsafe`, and zeroes the other bytes; otherwise `union-literal-fields`
  (5.8, 3.9).
- `.step(0)` traps with the panic kind `invalid-argument`, registered for
  invalid arguments of built-in methods and library functions (5.13).
- A type larger than the target's maximum object size is `type-too-large`,
  an implementation limit (5.9).
- A missing module or header is `unknown-module` (10.2, 13.4), a name used
  as a type that is not one `not-a-type` (4.4); `recursive-struct` covers
  alias cycles, and `duplicate-declaration` fields, variants, methods and
  imports.
- A header that Clang rejects is `c-import-failed` (13.4); a missing
  libclang exits 2 with no diagnostic (test contract 1).
- The target maximum of a vector's alignment is 64 bytes on the test targets
  (test contract 2).
- `as-untyped-constant-distinct-trap` converts through the underlying type,
  `(a as u8) as u32`; 5.6 stands.
- A vector, matrix or complex literal or broadcast is a typed constant
  expression, so a NaN or infinite result of literals alone is
  `constant-overflow` (5.9).
- A constant index past the end where the value is needed at compile time
  is `constant-index-out-of-bounds`; elsewhere it traps at run time (5.9).
