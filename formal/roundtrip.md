# Annotation round trip: results

Milestone FT1 of [`docs/formal-core.md`](../docs/formal-core.md) (T.5 a).
This file records what the round trip found. The calculus it checks is
[`core-t.md`](core-t.md): its algorithm A and deviation inventory.

## How to run it

```text
make -C bootstrap -s all
python3 tools/formal/roundtrip.py --oracle --jobs 12 [--verbose] [--no-run]
```

- `bhopc check --dump-types=json` (bootstrap/DESIGN.md 4.19) dumps,
  for each body, every expression's type, conversion, resolution and
  unwrap, each binding, function literal and generic use, and the
  defaulted constants.
- `tools/formal/annotate.py` writes the inferred types back into a copy
  of the source. It writes binding types, literal parameter and result
  types, type arguments of generic uses, and `(c as T)` for each
  defaulted constant. Line numbers stay the same.
- `tools/formal/roundtrip.py` checks the copy again and compares. The
  copy must be accepted with the same warnings. Every original record
  must have the same type, conversion, resolution, flags and unwrap
  layers. The same instances must exist, and a run-mode test must still
  pass. It classifies each failure as `printer`, `nameability`,
  `lemma-u` or `k1`; the classes are explained in its docstring.

The corpus is every conformance test that bhopc accepts. With
`--oracle`, it also includes the accepted programs of
`tests/oracle/arith.py` (seed 1, 2000 random cases) and
`tests/oracle/closure_escape.py`. `tests/oracle/syntax_diff.py` is left
out because it only parses.

## Results (2026-10-28, bhopc at main b121cda plus FT1)

The full run (`--oracle --jobs 12`, run-mode tests built and run) took
1 min 53 s of wall-clock time, with a peak of 2.2 GB resident. With
`--no-run`, the conformance suite alone takes about 6 s.

| | count |
|---|---|
| programs | 3886: 2121 conformance tests, 1765 oracle programs |
| accepted by bhopc, so in the corpus | 3009 |
| round-tripped with no difference | 3006 |
| failed | 3, all `nameability` (N1 to N3 below) |
| `printer`, `lemma-u`, `k1` | 0, 0, 0 |
| dump records compared | 561,999 |
| annotations written | 7527 binding types, 1219 type-argument lists, 2174 defaulted constants, 8 literal results |
| sites skipped as unnameable | 670 (see below) |
| sites the grammar gives no place | 1133 arrow-literal results, 280 type uses at `spawn`, 14 decorator calls, 1 call through `.name` |
| run-mode tests not run | 3, since writing a deprecated type's name warns |
| instance-edge assertions | 0 |

Unnameable sites: 640 calls of `List.from` with an array, which resolve
to the hidden `List.from_array[N]`; 18 mutable views inside a tuple or a
type argument (`let (a, b) = xs.split_at(i)`); 6 error unions as type
arguments in an expression; 4 error unions under a prefix (`[3]R` with
`type R = i32 ! E`, or `Task[R ! Panic]`); 1 `<error>` type (finding
R1); 1 type from a module the file does not import (`fmt.Spec`).

About 1200 of the original records have no partner in the annotated
dump. These are callee `NAME`/`MEMBER` nodes that a written `[T...]`
wraps in an index node, and generic type uses, which are no longer
inferred once their type is written. Those uses are not compared.

The instance-edge assertion (T6, completeness lemma) never fired on
any corpus. Its first version also checked kernel functions'
specializations for closures (12.2). Those are not type instances, and
they triggered 6070 false reports on two tests in `12-kernels/`, so they
are now excluded.

## Printer failures found and fixed while building the annotator

None remain. Each one below was fixed in `annotate.py`, or in the dump's
type spelling:

- `as` binds tighter than a binary operator, so `1 << 40` becomes
  `((1 << 40) as i64)`, not `(1 << 40 as i64)`.
- A decorator's call has no source site for type arguments.
- A C header's types (`c:"<path>":Name`) are written through the
  import's alias, and so is `c_void`.
- `List.from(array)` resolves to `List.from_array[N]`, which the
  source does not name. Such sites are skipped as nameability.
- Spans are byte offsets, so a file with non-ASCII text needs byte
  slicing.
- A constant inside an untyped constant expression (`if (!B) 1 else
  2.5`) takes its type from the root of the expression, so only roots
  are marked as defaulted.
- bhopc prints `[3](i32 ! E)` and `([3]i32) ! E` the same way, as
  `[3]i32 ! E`, and a diagnostic showed the bug: "expected `[3]i32 ! E`,
  found `[3]i32 ! E`". The dump now writes the first form with
  parentheses. Diagnostics still print both the same way (finding R2).

## Non-printer failures, each with a minimal reproduction

### N1. A private type reached through a `pub` signature (nameability)

`10-modules/pub-signature-private-type`: `let s = shape.make(7, 9);` has
type `shape.Size`, and `Size` is private in `shape`. Writing it is
`not-public`. 4.5 allows this on purpose: an importer holds such a value
without naming its type.

```text
// shape/shape.bhop
struct Size { pub w: i32; }
pub fn make(w: i32) Size { return Size{ w = w }; }
// main.bhop
let s = shape.make(7);          // s: shape.Size, which main cannot write
```

### N2. A written `[T]` gives up 3.6's exception for a `mut T` parameter (nameability)

`03-types/mut-view-type-argument-body-uses.bhop`. 3.6 lets a type
parameter that is the whole type of one `mut` parameter stand for a
`dyn mut I`, unless the body names `T` in "a written type that contains
it". The annotator writes the type arguments of the inner calls
(`bump_once[T](mut it)`). That counts as such a written type, so the
caller's instantiation becomes `mut-escapes`:

```text
interface Bump { fn bump(mut self); }
struct C { n: u64; }
fn C.bump(mut self) { self.n += 1; }
fn once[T: Bump](it: mut T) { it.bump(); }
fn inferred[T: Bump](it: mut T) { once(mut it); }
fn written[T: Bump](it: mut T) { once[T](mut it); }
fn f() {
    var c = C{ n = 0 };
    var d: dyn mut Bump = c;
    inferred(mut d);            // accepted
    written(mut d);             // mut-escapes
}
```

bhopc does what 3.6 says. A spec question: should a type argument that
is exactly `T` count as "a written type that contains it"? It adds no
second value of `T`.

Resolved (2026-10-28): no. 3.6 now lets that call write its type argument
as `T` itself, so writing out what inference found never changes the
outcome; bhopc must accept `written(mut d)`.

### N3. A partial annotation is rejected at a strict argument (nameability)

`09-errors/try-known-type-unwrapped.bhop` (lines 33 and 57). The type
argument of `first(xs)` is `i32 ! E`, and an error union cannot be a type
argument inside an expression (A.5). So it stays unwritten, while the
binding gets `let a: i32`. 9.3 then passes the expected type `i32`
through `try` to `first`'s result, which fixes `T = i32` before `xs`
(`[]R`) is seen. The result is `type-mismatch` and `try-without-error`:

```text
enum E { Bad; }
type R = i32 ! E;
fn first[T: Plain](xs: []T) T { return xs[0]; }
fn g(xs: []R) i32 ! E {
    let a: i32 = try first(xs);     // rejected; `let a = try first(xs);` is accepted, a: i32
    return a;
}
```

The full annotation, `first[R](xs)` written through the alias, is
accepted with the same types. The test itself checks this. T.5 (b)
allows an erasure to be rejected with `type-mismatch` at a strict
argument, so this is no Lemma U failure. It does show that a binding's
written type is not neutral under 9.3's flow of the expected type. When
the type argument can't be written, the result is a rejection, never a
different program.

## GT1

The GT1 probe (`docs/formal-core.md` Appendix B, the `inferred` body
with `expect-stdout: c == null is true`) was run with two compilers:

- **Pre-DT2 bhopc.** Commit f792478, just before 9c4616f "Decide on
  known types", with the FT1 dump patch applied. The round trip fails,
  classified `k1`:
  `CHAIN t/c was ['? ?i32', None], is ['?i32', '? ?i32']`. The original
  chain is not flattened, and its type is the open `?T`, later
  `? ?i32`. In the annotated copy, the chain is decided on the known
  `?i32`, flattened, and wrapped by a conversion.
- **Current bhopc.** The probe is `cannot-infer-type` at the chain
  (DT2, test `05-expressions/optional-chain-open-type.bhop`), so it is
  not in the corpus. The open decision is now an error, never a
  silently different program, and no other chain in the corpus fails.

## Findings for bhopc

### R1. An array literal whose length is a constant parameter is `<error>` in a generic definition

In a generic definition, `[N]u8{}` and `[(N * 2)]u8{}` get the type
`<error>` with no diagnostic. That silences every check that uses the
value in the definition. Only an instance finds the mistake, and then
bhopc stops with exit 2 instead of a diagnostic:

```text
fn f[N: usize](a: [N]u8) {
    let p = [N]u8{};
    let s: bool = p;            // no error: p is <error> in the definition
}

fn twice[N: usize](a: [N]u8) [(N * 2)]u8 {
    var out = [(N * 2)]u8{};
    out[0] = true;              // no error in the definition
    return out;
}
pub fn main() { _ = twice([2]u8{ 1, 2 }); }
// bhopc: not implemented yet: an instantiation that does not check like its generic function
```

The dump shows it on `08-generics/array-length-from-constant-parameter.bhop`,
where `out` is `<error>` and the annotator skips it ("an error type").
The test passes only because its instances are well typed.

### R2. Diagnostics print `[N](T ! E)` and `([N]T) ! E` alike

`type-mismatch` in `09-errors/error-union-values.bhop`'s annotated copy
read "expected `[3]i32 ! E`, found `[3]i32 ! E`". The display form of
types has no way to tell an array of error unions from an error union
of an array. The dump now distinguishes them (DESIGN 4.19), but
diagnostics still do not.

No Lemma U or K1 failure remains in the corpus.

## Loan clause round trip

Loan clauses (spec 7.5) are elided from the signature alone, and 7.5
promises that "writing out the clause that elision gives changes
nothing". This round trip checks that promise, as the type round trip
above checks inference.

### How to run it

```text
make -C bootstrap -s all
python3 tools/formal/loans_roundtrip.py --oracle --rejected --jobs 12 [--verbose] [--no-run]
python3 tools/formal/loans_roundtrip.py --std --jobs 12 [--no-run]
```

- `bhopc check --dump-loans` (bootstrap/DESIGN.md 4.21) prints one record
  per target of each signature: functions, methods, interface methods,
  function types and function literals, with the clause, whether it was
  written, elided or taken from the literal's expected type, and the
  byte offsets where a clause and a parameter name go and where the
  written annotations are.
- **Forward.** The tool writes every elided clause, and every clause a
  literal takes from its expected type, into a copy, with a name for each
  unnamed parameter of a function type that a clause names (`lp1: `), and
  checks the copy again. It must be accepted with the same warnings,
  every target must have the same clause (by parameter position, now
  `written`), and a run-mode test must still pass.
- **Mixed.** In a second copy, it writes the elided clauses of every
  other function type only, so that both spellings of one function type
  meet, as type arguments and in conversions, and checks it the same way.
- **Reverse.** In a third copy, it deletes every written clause that
  elision would give, found by checking a copy with the written clauses
  deleted (signatures and literals separately), and checks it the same
  way, the targets now `elided` again.
- `--rejected` writes the clauses into the tests that bhopc rejects
  (forward only): the test must still pass, with the same diagnostics.
- `--std` does the same for `lib/std`: it writes every elided clause of
  the standard library into a copy (`BHOPC_STD` selects it), then checks
  and runs every conformance test against that copy, comparing status,
  diagnostics and every target of the library and of the test; then the
  reverse.

Failures are classified as `printer` (the clause written does not parse
or is not where the dump says), `nameability` (a clause that cannot be
written: no place in the grammar, which is counted and skipped, or
`invalid-loan-clause` on the clause written) or `mismatch` (the written
form and the elided form disagree). The corpus is the type round trip's:
every conformance test bhopc accepts, with `--oracle` the accepted
programs of `tests/oracle/arith.py` and `closure_escape.py`.

### Results (2026-11-02, branch loan-clauses at 89e3493 plus this work)

The full run (`--oracle --rejected --jobs 12`, run-mode tests built and
run) took 39 s of wall-clock time, with a peak of 254 MB resident
(`/usr/bin/time -v`). With `--no-run`, the conformance suite alone takes
about 7 s. `--std` takes 5 min 12 s with a peak of 2.2 GB resident (every
test is built and run against the copy), and 35 s with `--no-run`.

| | count |
|---|---|
| programs | 4277: 2512 conformance tests, 1765 oracle programs |
| accepted by bhopc, so in the corpus | 2642 (1524 tests, 1118 oracle programs) |
| round-tripped with no difference | 2642 |
| failed | 0, before and after the fix below (F1 was found by a probe outside the corpus) |
| rejected tests with clauses written | 177, all still pass |
| clauses written | 895: 462 on functions, 200 on methods, 118 on function types, 99 on interface methods, 16 on literals; 341 in accepted tests, 554 in rejected ones; 56 parameter names |
| mixed copies | 9 (tests with two or more function types with elided clauses), 9 run |
| run-mode tests run | 127 forward, 9 mixed, 1 reverse |
| written clauses | 73, of which elision gives 2 (reverse) |
| sites the grammar gives no place | 69 arrow-literal results, 15 literal parameters without a type, 2 decorator calls |
| `lib/std` (`--std`) | 463 targets in 29 files, 433 clauses written, 30 written clauses of which elision gives none; every conformance test checked against the copy: about 474,000 library targets compared (474,155 in a `--no-run` run before the new test), then every run-mode test run, no difference |

The oracle programs have no signature that returns or stores a borrow,
so they contribute no clause; they check that the tool leaves such
programs alone. The `nameability` sites are those the grammar has no
place for (an arrow literal's result, an untyped literal parameter);
no written clause was rejected as `invalid-loan-clause`, and no target
needed a clause that cannot be written.

### F1. Two spellings of one function type as a type argument (mismatch, fixed)

The corpus round-tripped with no failure. The one mismatch was found by
a probe written to try the positions the corpus does not cover, a
function type in an alias, a field and a type argument: a function type
written with the clause elision gives, used as a type argument beside
the same type written without it, made a program that `bhopc check`
accepts and `bhopc build` cannot compile.

```text
type Tail = ref fn(a: []u8) @carries(a) []u8;

fn tail(s: []u8) []u8 { return s[1..]; }
fn keep[T](xs: mut @carries(x) List[T], x: move T) { xs.push(x); }

pub fn main() {
    var a: List[Tail] = List.new();
    var b: List[ref fn([]u8) []u8] = List.new();
    let f: Tail = tail;
    keep(mut a, f);
    keep(mut b, f);
}
// bhopc build: the C compiler failed: symbol
// `std/prelude.List[reffn([]u8)[]u8].truncate' is already defined
```

3.7 says the two are one type ("two function types are identical when
their parameters, results and clauses are"). bhopc keys a function type
by its written clauses and reduces the key to its canonical form once
the declarations' pass is done, but a type written before then kept the
unreduced key. The checker treated the two keys as one type, but generic
instances are made per TypeId, so `List` and `keep` had two instances
each, with one C name. In the corpus, every program spells each function
type one way, so the forward and reverse copies could not show it. The
mixed copy was added to the tool for it: it writes the clauses of every
other function type, and on the program above without its alias (both
lists spelled `ref fn([]u8) []u8`) it reports the failed build as a
`mismatch` with the bhopc before the fix. No test of the corpus uses two
function types as type arguments in a run-mode test, so the 9 mixed
copies of the corpus pass with either bhopc. Fixed in bhopc: every type
that outlives the declarations' pass is made canonical, and instances
are registered under their canonical arguments (DESIGN 4.21). Test:
`tests/conformance/03-types/fn-type-elided-clause-written-type-argument.bhop`,
which fails to build before the fix.

No other failure: elision and the written form agree on every target of
the corpus and of the standard library.
