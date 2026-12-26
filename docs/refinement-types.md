# Experiment: integer, slice and struct refinements

This is a design probe, not accepted syntax. The self-hosted compiler now
implements a guarded subset (results below); the bootstrap compiler, normative
grammar and proof library's default imports are unchanged. Start with one
use case: validate a port once and carry it through ordinary calls and tasks.

```text
type Port = distinct u16 where (self > 0);
type Percent = u8 where (self >= 0 && self <= 100);

fn parse_port(raw: u16) ?Port { return Port.check(raw); }
fn number(port: Port) u16 { return port as u16; }
```

## Parsing experiment

Add two alternatives in Appendix A.2—one on `type_declaration` and one on `param`—attaching contextual `where (expr)` only to non-function types (`type_prefix* base_type`):

```text
| "type" IDENT generic_params? "=" "distinct"? type_prefix* base_type "where" "(" expr ")" ";"
| IDENT ":" mode? type_prefix* base_type "where" "(" expr ")"
```

`where` stays contextual and usable as an identifier (e.g., `struct where`, `fn ArgDecoder.where`). Restricting the refined target to `type_prefix* base_type` avoids the 15 LALR(1) conflicts caused by optional `fn()` return types while covering primitives, `distinct` types, structs, and generic slice aliases (`type NonEmpty[T] = []T where (...)`). `tools/grammar/refinements.py` verifies 3,459 LALR(1) states with zero conflicts and all 213 spec examples passing. `edit(mut x) do (mut draft) { ... };` and `try_edit(mut x) do (mut draft) { ... }` reuse BunnyHopper's existing call + `do` block grammar with no new keywords or statement productions.

## Semantic proposal

* Check predicates **once per declaration**. Accept conjunctions of comparisons
  `self < k`, `<=`, `>`, `>=`, `==` with signed integer literals. `self` is
  the immutable base value, not a method receiver. Reject calls, captures,
  arithmetic, disjunction and floats. Intersect with the base domain and reject
  empty intervals. Normalize strict bounds using mathematical integers, not
  machine `k+1` or `k-1`. Store inclusive endpoints with the public declaration
  and invalidate clients when they change. Different declarations stay distinct
  even if their normalized intervals agree.
* `R.check(B) -> ?R` is a generated static constructor, evaluating its input
  once. Return null on failure. Fold constant calls without changing their type
  or failure behavior. Allow contextual integer literals that fit; no implicit
  narrowing of computed values. Arithmetic on a transparent refinement widens
  the inputs by value and returns the base type. A fresh check is needed to
  repack. A nominal refinement requires an explicit `as B` to project.
  This is a restricted declaration form, **not** ordinary `distinct` plus a
  linter (compare §§3, 5). A rejected `Port.check(0)` yields null, not a trap.
* Respect the zero-value rules (§§4, 5, 7): `R` has a zero iff the normalized
  interval contains zero. Thus `take(mut port)` and `[2]Port{}` must fail;
  `replace` with another Port is fine, and `?Port` still defaults to null.
  Check transitive aggregate defaults and generated deserializers too.
* Keep the scalar layout, not a runtime proof or a niche optimization. Never
  expose a mutable base projection, including through slices or `mut self`.
  Permit assignment of an already checked R, under existing exclusivity rules.
  Audit unsafe bitcasts, FFI ingress, byte views, zeroed buffers and generic
  APIs that materialize arbitrary Plain bits before promising optimizer facts.
  Exclude kernels/foreign layouts initially; unsafe ingress must establish the
  invariant before safe use. Do not silently reinterpret an integer buffer.
* Cost target: one linear predicate walk (plus literal processing), two bounds
  per declaration, ordinary nominal equality at uses, at most two comparisons
  per dynamic construction. No solver, path search, whole-program inference,
  or Lean in `bhopc`. This is a design budget, not measured build performance.

## What the Lean probe establishes

`formal/lean/BunnyHopper/Refinement.lean` uses the real existing models.
The lemmas are separate boundary checks, **not** end-to-end soundness.

1. **Core-T.** A fresh `.named id (.prim .u16)` is stable under substitution.
   `conv` cannot silently pack u16 into it or its optional. `checked_call`
   uses `algo_sound` for the generated signature. The constructor body is not
   part of Core-T; `check_iff` specifies its separate integer semantics. The
   link between a fresh id and a fixed normalized interval is assumed.
2. **Kind mismatch.** `nominal_kind` proves the existing `Ty.kindOf` gives
   `.owned`, not `.plain`, even with a scalar argument. Do not change all
   `.named` kinds or erase identity before checking. For a full extension add
   a closed scalar-tag case with plain kind and identity substitution; revisit
   kind substitution, conversion uniqueness, literal eligibility, oracle and
   Core-T/Core-O translation. Alternatively supply a declaration-aware kind
   environment if generalized distinct declarations are to be modeled too.
3. **Core-O.** After erasure, `StoreOk` alone accepts any integer. A static map
   from live slot ids to intervals strengthens it. `replace_checked` uses the
   existing integer store preservation lemma and proves the entire map stays
   valid after a checked replacement. It assumes authority to write; it does
   not prove loans, introduction, scope exit, heap updates or arbitrary steps.
   Failure produces no replacement. An unvalidated base write of zero to a
   Port slot would preserve ownership but violate the strengthened invariant.
4. **Concurrency (§11).** Scalar copies carry no authority or captured state;
   follow structural Plain/Send once the kind bridge is in place. Never use a
   predicate reading shared mutable state: a second task could invalidate it
   after validation. `worker_step` uses `Parallel.chunks_disjoint` to prove an
   authorized worker preserves validity and leaves a later chunk untouched.
   It models one allocation, with whole values indexed by starting byte, not
   bytewise writes. Permissions and checked writes are premises. This is not
   a scheduler, atomicity or task-transfer proof. A full treatment needs the
   layout-to-cell bridge, disjoint worker composition and transfer preservation.

## Reproduce from the worktree root

```sh
python3 tools/grammar/check.py
python3 tools/grammar/refinements.py
make lean
(cd formal/lean && lake build BunnyHopper.Refinement)
```

Before release, specify paired acceptance/rejection cases
for both compilers (including raw casts, generic zero creation, aliasing and
cross-module bounds changes), prove normalization agrees with predicate
execution, and benchmark clean and incremental builds against the baseline.

## Transparent values vs nominal identity

```text
type Node = usize where (self < 96);
type Split = usize where (self < 111);
fn cost(i: Node, j: Node) i32 {
    return (1 + (i * 43 + j * 79 + i * j * 13) % 97) as i32;
}
```

`where` alone allows widening to the base scalar. `distinct` opts out of
implicit widening. An inferred binding keeps its refined type. In numeric
operators, widen before giving the other operand a contextual type: `i < 100`
compares two usize values, not an impossible Node literal. `i + j` is usize,
not Node. `table[i]`, typed local bindings, ordinary assignments, returns and
direct by-value arguments also accept transparent values. The checker marks
these individual reads for guarded projection. It does not recursively widen
containers or storage. `mut usize` cannot take a Node place. `i += 1` is
rejected; explicitly check `i = (i + 1) as Node` instead. These are local
rules for the prototype, not a general subtyping relation. Nominal integer refinements keep their inherited
operators, but native lowering checks unary and binary results, including
flattened intermediates, before use. Both forms reject compound assignment.
`swap` requires identical storage types. `replace` checks the incoming value
like assignment; `take` still requires a valid zero. Projection guards remain:
these checks are not a proof that every construction path is sealed.

### Static initialization

Ordinary module `const`, `let` and `var` data cannot rely on KIR runtime
checks. Both nominal and transparent integer refinements require a constant
proof, including nominal arithmetic results. Typed storage is checked after
record fields resolve; an aggregate wrapper must not hide a refined field.
Record casts require runtime validation and are rejected in constant contexts,
even for a valid literal. Use a checked runtime construction instead. `once
let` initializers run at runtime and are not static proofs.

## Exclusive integer edits

```text
type Digit = i32 where (self >= 0 && self < 10);
fn next(x: mut Digit) {
    edit(mut x) do (mut draft) {
        draft += 1;
        if (draft == 10) { draft = 0; }
    };
}
```

`edit` and `try_edit` are built-in block calls (like `take`, `replace`, and `swap`,
not reserved keywords). Their target is an initialized mutable local or `mut`
parameter with a transparent or nominal integer or struct refinement. The checker
exclusively borrows that local and gives the `do (mut draft)` block its unrefined
base type. The original is inaccessible by name until the block ends. Work on
the draft uses ordinary base arithmetic and may call mutable base helpers.

Native lowering snapshots the checked value, runs the body and its deferred
work, then checks the draft before writing it back. `edit` traps with
`invalid-argument` on a failed commit; `try_edit` returns `bool` (`true` on
commit, `false` on rejected commit). Transfers out of the edit skip writeback.
This is not a transaction on other effects: a completed inner edit of another
destination is independent. Projected targets are not supported. The Lean `Edit`
model separates checked closure from the destination policy; it does not verify
the compiler or its loan analysis.

## Struct refinements and coordinated edits

```text
struct Interval { lo: i32; hi: i32; }
type Ordered = Interval where (self.lo <= self.hi);

fn example() {
    var x = Interval{ lo = 3, hi = 10 } as Ordered;
    edit(mut x) do (mut draft) {
        draft.lo = 20;
        draft.hi = 30;
    };
    assert(x.lo == 20 && x.hi == 30);
}
```

Use up to 16 comparisons joined by `&&`, with or without `distinct`. Each
compares a field with a second field of identical type, a fitting integer
literal (in either operand order), or a fixed array field's `.len()`,
using `<`, `<=`, `>`, `>=`, `==` or `!=`. The base must be a non-generic,
unpacked struct containing integers (including refined integers) through 64 bits
or fixed arrays of those integers, with no field defaults or custom drop, and
all referenced fields must be visible. Field names resolve after signature
collection; the declaration may precede the struct. Use `as` to convert in
either direction, not an alias literal. Direct field reads obey visibility;
assignment and mutable arguments require the base draft. `take` and array
defaults require every field to have a zero value and every clause to accept
the all-zero representation.

```text
struct Window { lo: usize; hi: usize; }
type Checked = Window where (self.lo <= self.hi && self.hi <= 1024);
```

KIR checks immutable input parameters at entry. For a direct field of that
same parameter, the compiler propagates inclusive `usize` upper bounds along
left-to-right `<`, `<=` and `==` comparisons for at most one pass per clause.
Thus both endpoints index `[1025]u64` without further checks, but neither
is proven safe for `[1024]u64`. This does not trust mutable parameters,
relate separate objects or infer facts from arbitrary boolean code.

Run `python3 tools/bench/refinement_windows.py --asm --width 256` after
`make compiler` (omit `--asm` outside macOS ARM64). The benchmark queries
32 rows of prefix sums, includes construction in the timed loop, verifies
checksums independently and saves each variant under `build/refinement-windows`.
Compare `--width 1024` for a larger working set.

The native path checks packing, projection and draft entry defensively, then
checks the final draft after cleanup and before writeback. An ARM64 probe
with two `i32` fields and dynamic replacement endpoints used a stack draft,
compared both candidate fields and wrote the destination with one 64-bit store.
This is not a guarantee of atomicity or copy elimination.

## Recoverable construction

```text
enum InputError { InvalidRange; }
fn parse_interval(raw: Interval) Ordered ! InputError {
    return Ordered.check(raw) ?? fail .InvalidRange;
}
```

On an integer or struct refinement alias (unqualified `R.check(raw)` or
qualified `mod.R.check(raw)` for a public alias), `check` evaluates one base
value once. Success yields `?R` containing that value; predicate failure yields
null. This uses the same native validation as `try_edit`. It does not catch
errors or panics evaluating `raw`. A literal outside the base type is still a
compile-time error. For example, if `Digit` refines `u8` to values below 10,
`Digit.check(10)` returns null but `Digit.check(256)` does not compile. An
explicitly declared `check` method takes precedence. Use `raw as R` for
trapping conversion.

## Recovery on rejected edits

```text
enum RangeError { InvalidRange; }
fn resize(x: mut Ordered, lo: i32, hi: i32) void ! RangeError {
    if (!try_edit(mut x) do (mut draft) {
        draft.lo = lo;
        draft.hi = hi;
    }) {
        fail .InvalidRange;
    }
}
```

`try_edit` returns `true` when commit validation succeeds and `false` only when
**commit validation** fails. After `try_edit` returns, the loan has ended, the
original is unchanged and accessible, and the draft is out of scope. A `try`
propagating an error out of the body bypasses both commit and the `if` handler.
Neither body panics nor defensive entry checks become catchable.

## Mutation contract and future extensions

**A live refined place always contains a valid value.** The unit of validation
is the enclosing value whose predicate depends on the write, not the field
being written. A draft is a separate base value, never a temporarily invalid
refined value. `test_mutation_draft_model` exercises this with ordinary code.

For `lo <= hi`, moving `[3,10]` to `[20,30]` may set `lo` first on a draft.
The edit model and intended extensions are:

1. Locate a destination once and reserve exclusive access for the edit. Start
   with a plain local or a whole `mut` parameter, not a resizable indexed place.
   Copy its base representation into a private draft. Do not copy facts about
   the original into mutable draft storage.
2. Edit the draft using normal base operations. Disallow access through aliases
   of the destination, escaping draft references and concurrent captures. The
   draft may be passed synchronously to ordinary base helpers under the existing
   loan rules. Do not let a draft masquerade as the refined type.
3. Only normal fallthrough commits, after draft-local deferred work and argument
   copy-backs. Early transfers out of the edit, including propagated errors,
   discard the draft. Validate the final candidate before the first destination
   store. Failed validation leaves the destination unchanged; offer trapping and
   recoverable forms with the same commit point. Unrelated effects are not undone.
4. Publish one whole value. This is not hardware atomicity. Scalar replacement
   may eliminate the copy when no observation or failure path changes meaning.

Apply the same rule to every write path. Whole-value `mut` may accept the exact
refined type, never its writable base. A direct field store must establish all
intersecting ancestor predicates before publishing; otherwise require an edit.
Do not export writable dependent fields via `mut`, `out`, method receivers,
byte views, slices, `swap`, `take`, `replace` or captures. In particular,
ordinary disjoint paths (§7.3) may share an invariant: two copy-backs cannot
independently validate against the same old sibling. From `[3,10]`, `lo = 9`
and `hi = 4` each fit the old pair but together violate it. Reject those
projected loans; pass fields of the **draft** instead.

Current target: plain value structs with integer fields, no indirect mutable state,
custom drop, raw pointers or sharing. Resolve dependencies to field paths, not
names. Initially treat the entire root as affected; later prove disjoint writes
from the predicate read set. Before extending the supported subset, test nested places,
shadowing, alias conflicts, callbacks, early exits, defers and copy-back order.
Do not infer stable optimizer facts from storage until those paths are covered.

## Composing transparent refinements

```text
type Port = usize where (self < 65536);
type PrivilegedPort = Port where (self < 1024);
type UserPort = Port where (self >= 1024);
type Positive = usize where (self > 0);
type Percentage = Positive where (self <= 100);

fn widen(p: Percentage) Positive { return p; }
fn narrow(p: Positive) Percentage { return p as Percentage; }
```

The prototype intersects each declaration with its transparent base. `UserPort`
is `[1024, 65536)` and `Percentage` is `[1, 101)`. A missing upper bound
includes `usize.MAX`. Empty intersections are errors. Comparisons `<`, `<=`,
`>`, `>=`, `==` take `self` on the left and an optionally negated integer
literal (magnitude through `u64.MAX`) on the right; combine them with `&&`.

The integer domain covers `i8`–`i64`, `u8`–`u64`, `isize` and `usize`.
The target determines pointer width. Each refined value retains its base layout.

```text
type Temperature = i16 where (self >= -40 && self <= 125);
type Freezing = Temperature where (self <= 0);
type Level = u8 where (self <= 100);
```

Internally, inclusive `i128` endpoints allow strict comparisons at either
64-bit extreme without overflow. Intersect with the base domain before
checking emptiness. Containment and checked refinement casts require the
same base; a numeric conversion is a separate operation. `i128` and `u128`
bases need wider endpoint handling and are not supported yet.

Implicit scalar widening uses interval containment, even across independent
transparent declarations. It does not widen mutable storage, containers, or
nominal `distinct` values. A nominal type cannot serve as a transparent base.
Narrowing uses a trapping cast. The guard checks the intersection of source
and destination once, not every ancestor. A nonzero lower bound rules out
implicit zero construction, including `take` and zero-filled arrays.

The external Lean results `intersect_valid`, `intersect_empty`, and `widen`
are about mathematical intervals, not a verification of compiler lowering.

## Flow-sensitive integer facts

```text
type Digit = u8 where (self < 10);
type Sum = u8 where (self <= 18);
fn digit_or_zero(x: u8) Digit {
    if (x >= 10) { return 0; }
    return x;
}
fn add(a: Digit, b: Digit) Sum {
    let total = a + b;
    return total;
}
```

The checker tracks facts separately from expression types. `total` remains
`u8`; its inferred interval is `[0, 18]`. Scalar value contexts can use this
fact without a cast. The same rules apply at every optimization level.

Immutable local comparisons against integer literals refine the appropriate
`if` arms and short-circuit operands. When only one arm continues, its guard
holds for subsequent statements in the block. The checker does not carry
branch-local facts across a two-way join, infer facts about mutable places,
or represent arbitrary disjoint intervals. `!=` can exclude an endpoint or zero.

Arithmetic covers `+`, `-`, `*` and division by a positive singleton. Each
intermediate must fit its base; unsupported operations or analysis depth
beyond 32 do not establish a narrower interval. KIR retains defensive checks
for inferred conversions, subject to the same native range optimization as
explicit casts. A refined return is not an interprocedural optimizer proof.

## Nonzero and alignment facts

```text
type NonZero = i32 where (self != 0);
type Even = i32 where (self % 2 == 0);
type Aligned = usize where (self % 16 == 0);
type Block = Aligned where (self != 0 && self <= 4096);
```

The supported modulo test is `self % N == 0` for a positive power-of-two
literal representable in the base. The checker combines alignments by taking
the stricter mask and rounds interval endpoints inward to actual multiples.
Zero can be excluded even inside a signed range. Contradictions fail during
declaration checking. The same facts can come from an immutable branch
condition. Addition and subtraction preserve the common alignment; a product
preserves at least the stronger alignment if overflow is ruled out.

KIR checks alignment with a low-bit mask and signed nonzero with a comparison.
The interprocedural SSA pass still proves only the enclosing interval; it
does not assume divisibility or a hole in the middle of a range.

## Minimum lengths on immutable slices

```text
type NonEmpty[T] = []T where (self.len() > 0);
type Prefix[T] = NonEmpty[T] where (self.len() >= 3);
fn head(xs: NonEmpty[i32]) i32 { return xs[0]; }
fn sum(xs: Prefix[i32]) i32 { return xs[0] + xs[1] + xs[2]; }
fn checked(xs: []i32) i32 { return head(xs as NonEmpty[i32]); }
```

Transparent immutable slice aliases accept `self.len() > N` and
`self.len() >= N` with unsigned literals. Composition keeps the largest
minimum. Fixed arrays and slices with sufficient minimum length and identical
element types can be passed directly. An explicit narrowing cast checks the
length and traps with `invalid-argument` on failure, even without indexing.
Subslicing produces an ordinary slice. The usual parameter-only lifetime
rules and slice ABI are unchanged.

KIR guards the descriptor at entry and omits individual bounds checks for
literal reads below the validated minimum on that same immutable parameter.
Dynamic indices and `xs[3]` on `Prefix` still need a bounds proof. In an
ARM64 `--opt=3` probe with a single `[3]i32` caller, the three loads in
`sum` needed no length checks. A slice-parameter probe retained one entry
comparison against 3. Integer addition overflow checks remained in both.

## Scalar parameter pairs

```text
fn span(lo: usize, mid: usize where (lo <= self), hi: usize where (self >= mid)) usize {
    return hi - lo;
}
```

An ordinary function can compare `self` with one earlier immutable parameter
of the same built-in integer type (up to 64 bits). Either operand order is
accepted for `<`, `<=`, `>`, `>=`, `==` and `!=`. Both parameters must be
passed by value in default mode. No implicit widening, offsets, conjunctions
or forward references. A chain uses one predicate per dependent parameter.

The checker resolves the earlier local and normalizes operand order. The
callee checks the typed comparison before the body, including on indirect
calls. Failure traps with `invalid-argument`; function types and ABI are
unchanged. No caller assertion is trusted. On ARM64 at `--opt=3`, the
`scalar-pairs.bhop` fixture retains both entry comparisons and uses a plain
`sub` for `hi - lo`: unsigned transitivity proves no underflow. Signed
ordering alone cannot rule out subtraction overflow, e.g. `i64.MAX - i64.MIN`.

## Index contracts on parameters

```text
fn get(xs: []i32, i: usize where (self < xs.len())) i32 {
    return xs[i];
}
```

This is a checked precondition, not a new function ABI or a requirement
that callers supply a proof. An ordinary function body checks the immutable
`usize` against an earlier fixed slice descriptor on entry, even if it never reads
the element. Failure traps with `invalid-argument`. The check permits KIR
to omit bounds checks on reads and writes for the validated length group.
Neither an unrelated `ys[i]` nor `xs[i + 1]` inherits the slice proof. Rebindable
parameters and kernel contracts are unsupported. No general predicate expression runs.

### Stable slice descriptors

```text
fn copy_bytes(src: []u8, dst: []mut u8 where (self.len() == src.len())) {
    for (i in 0..src.len()) { dst[i] = src[i]; }
}
```

Default-mode `[]mut T` permits element writes but does not make the descriptor
assignable. Its length can participate in the same entry checks, equality
groups and index contracts as `[]T`. A write or reborrow may change the data;
the length proof says nothing about element values or pointer equality. A
shorter subslice cannot inherit the parent's index proof. Mutable-element
refinement aliases remain unsupported.

In the ARM64 `--opt=3` mutable-slices fixture, the caller supplies equal
lengths. The copy loop has no per-element bounds checks but retains the
checked byte increment. The in-place swap validates its two-byte window
before two byte loads and two stores.

### Fixed-width reads

```text
fn read_le32(x: []u8, i: usize where (self + 4 <= x.len())) u32 {
    return (x[i] as u32) | ((x[i+1] as u32) << 8) |
        ((x[i+2] as u32) << 16) | ((x[i+3] as u32) << 24);
}
```

`self + N <= x.len()` and `self + N < x.len()` accept a positive integer
literal fitting both `u32` and `usize`. Normalize to `i + slack < len`,
where slack is `N-1` or `N` respectively. Check `len > slack` before
checking `i < len - slack`, so even `usize.MAX` fails as an invalid argument
without arithmetic overflow. Adding a nonnegative constant to the proven
index consumes that much slack on the temporary. Larger offsets and unrelated
slices retain their ordinary checks.

## Equal lengths and native SIMD

```text
pure fn dot(a: []u32, b: []u32 where (self.len() == a.len())) u32 {
    var sum: u32 = 0;
    for (i in 0..b.len()) { sum +%= a[i] *% b[i]; }
    return sum;
}
```

The callee checks equality once at entry, even for empty inputs. Immutable
slice parameters share a length group only after that check. A direct `len()`
upper bound in an ordinary forward half-open loop, or `i: usize where
(self < a.len())`, licenses indexing any slice in the group. This proves
nothing about pointer disjointness, alignment, or numeric overflow.

The native dot matcher previously required a bounds branch between two
loads. It also recognizes the single-block form with shared index scaling,
unit stride and wrapping `u32` multiply and add. It uses the existing SIMD
prefix and scalar tail, without a second-slice guard. Equal lengths alone do
not authorize reassociation of checked or floating-point arithmetic.

### Checked byte dot products (ARM64 NEON)

```text
pure fn dot(a: []u8, b: []u8 where (self.len() == a.len())) u32 {
    var sum: u32 = 0;
    for (i in 0..a.len()) { sum += (a[i] as u32) * (b[i] as u32); }
    return sum;
}
```

The check-free load pair exposes this unit-stride reduction. A separate
runtime guard selects SIMD only for a zero accumulator and at most 66,051
terms (`floor(u32.MAX / 255²)`). Each product fits `u16`; every partial
sum is nonnegative and bounded by the maximum total, so widening `UMULL`
and `UADALP` into `u32` lanes is exact. The vector prefix processes whole
64-byte chunks. If only the accumulator survives into a supported return block,
the guarded path uses the full trip count and skips the scalar loop when the
residual is zero. Otherwise it reserves a scalar iteration for live-outs.
This is a runtime remainder test, not a static divisibility requirement.
Compare at 63/64/65 and 127/128/129 bytes with `python3 tools/bench/refinement_tails.py --before PATH_TO_37a4bdc_COMPILER`.
Longer inputs and
nonzero seeds run the original checked loop: 66,052 terms are legal when
the actual sum fits. This is an optimization threshold, not a precondition.
Use `python3 tools/bench/refinement_dot.py --checked --asm` to compare.

### Whole-chunk length contracts

```text
fn dot(a: []u8 where (self.len() <= 65536 && self.len() % 64 == 0),
       b: []u8 where (self.len() == a.len())) u32 {
    var sum: u32 = 0;
    for (i in 0..a.len()) { sum += (a[i] as u32) * (b[i] as u32); }
    return sum;
}
```

A fixed slice parameter can combine literal length bounds, power-of-two
divisibility and equalities to earlier fixed slice descriptors, in any order:
`b: []u8 where (self.len() % 4 == 0 && a.len() == self.len() && self.len() <= 8)`.
These are **preconditions**: failure traps at entry. Zero is a multiple of 64;
the empty dot still returns zero. A conjunction such as
`self.len() == c.len() && a.len() == self.len()` merges both existing groups.
The checker intersects their bounds and declared minima, rejects empty
intersections, and assigns the aggregate interval to the earliest parameter.
Every other member checks equality directly against that root. KIR receives
the normalized interval and resolved local identity, not a predicate AST to
interpret again. Scalar bounds and length equality require separate proofs
before entry checks can be removed.

For checked NEON sums and byte dots with safe exits, a bounded backward walk
from the loop preheader looks for a unique chain of at most 12 predecessor
edges in functions of at most 128 blocks and registers. It checks the actual
length register, zero start and seed, nonempty loop edge, upper limit and low
bits. Joins, unsupported writes or insufficient facts keep the guarded path.
When proven, the compiler uses the full vector count without a scalar tail,
extra overflow dispatch or zero-vector test. This is not a pointer alignment
claim. Run `python3 tools/bench/refinement_chunks.py --asm` on macOS ARM64
for dynamic, handwritten-validation and contract variants.

### Checked integer postprocessing

The final scalar iteration can also be skipped through a bounded continuation
including checked conversions. Track possibly stale loop temporaries and the
induction variable, killing each on definite overwrite and taking the union
at joins. Check operands before writes, including select alternatives, runtime
arguments and terminators. A stale read, unsupported call or implicit operation,
or exceeding 256 blocks or 256 visited instructions and terminators keeps
the scalar last iteration.
The epilogue itself is unchanged, including checked arithmetic. An exact
length established by intersecting dominating bounds also proves low bits;
this works when the zero seed is merged into the preheader.

`python3 tools/bench/refinement_kernels.py --baseline build/bhopc-before-kernels --asm`
compares identical sources against the compiler at `49baf74`. These are
focused ARM64 kernels, not end-to-end model or image pipeline timings.
Each run computes 1,048,576 outputs checked in aggregate against independent
Python integer references. Medians (MAD), 31 interleaved pairs:

| Kernel | Before, ms | After, ms | Checksum |
|---|---:|---:|---:|
| Rounded 8×8 tile average | 26.646 (0.252) | 2.326 (0.023) | 133693440 |
| Unsigned 64-input dense layer with rounded rescale | 41.771 (0.113) | 3.414 (0.016) | 66684160 |

Previously reserving one scalar iteration left 63 bytes, too few for even
one 64-byte SIMD chunk. Both optimized bodies have zero scalar byte loads.
Entry validation and checked rounding remain.

### Shared checked reduction queries

`reduction_facts.bhop` derives the limit rather than storing it in the dot
matcher. `unsigned_product` also serves scalar expression checking. The
optimizer takes unsigned ranges from actual loads, not a declared element
refinement. For nonnegative terms, `safe_sum_count` returns
`floor((capacity - seed.hi) / term.hi)` (unrestricted for all-zero terms).
Unknown or unsupported facts skip specialization. `guarded_sum` in the Lean
module proves the partial-sum bound, not the emitted machine code.

The same zero-seed guard and scalar fallback now serve checked `u32` sums
of `u8` and `u16` slices (16,843,009 and 65,537 terms respectively). These
loops need no source annotation. Run `python3 tools/bench/refinement_sums.py
--asm` on macOS ARM64 to compare with `@optimize(no_vectorize)`.

Run `python3 tools/bench/refinement_dot.py --asm` after `make compiler`
(omit `--asm` outside macOS ARM64). It varies the length from 4096 to 4159,
checks a Python reference, and compares both loop bounds with operand order
fixed. `scalar` uses the same contract with `@optimize(no_vectorize)`.
The original two-block vectorizer can already accelerate some unrefined
loops, so compare both directions before attributing a speedup to the type.

## Fixed storage and packet scans

```text
struct Packet { length: usize; received: usize; data: [256]u8; }
type ValidPacket = Packet where (
    self.length <= self.received && self.received <= self.data.len()
);
fn at(p: ValidPacket, i: usize where (self < p.length)) u8 {
    return p.data[i];
}
fn checksum(p: ValidPacket) u32 {
    var sum: u32 = 0;
    for (i in 0..p.length) { sum +%= p.data[i] as u32; }
    return sum;
}
```

`self.data.len()` on the right of `<` or `<=` is the declared fixed
capacity, not a method call. The left field must be `usize`. The parameter
contract checks the actual visible field of an earlier immutable refined
record, not just its maximum. The record entry guard proves `length <= 256`.
Either the parameter guard or a forward half-open range over that field
then establishes `i < 256`. The resulting numeric fact applies to any fixed
array with at least 256 elements. No such deduction is made for inclusive,
reversed or stepped loops, offsets, or shorter arrays. Array fields remain
read-only outside `edit`, including element writes and mutable iteration.

Run `python3 tools/bench/refinement_packets.py --framed --asm` on macOS ARM64
(omit `--asm` elsewhere). Drop `--framed` to isolate the single bound. The
ring is built before timing; the timed scan includes defensive entry guards.
Plain indexing and the raw slice are throughput references, not full frame
validators. Compare `manual` (one conjunction), `split` (two assertions) and
`checked_slice` for equivalent validation. Inspect the emitted checksum loop,
not just the panic site count: the native backend can already eliminate the
inner check for split assertions.

## Native code generation experiment

The self-hosted prototype accepts `type Node = usize where (self < 96);`
and the compositions above. Unlike the proposed final
API it uses trapping `as` casts, not a generated optional constructor.
Packing and projection lower to ordinary KIR comparisons with a panic edge.
Contextual integer expressions must fit the declared limit, including folded
sums and shifts. Constant casts need a known in-range value. Dynamic casts
check the converted result, including when a representation change is needed.

### Sealing a native call boundary

The advanced host pipeline can discharge a projection guard without assuming
that every possible producer of the type is trustworthy. After pruning and
before parallel optimization, it checks direct callers in temporary SSA.
For each transparent by-value parameter, the actual argument register must
have a nonempty interval contained in the parameter interval at that call.
Lower-only facts use unsigned bounds rather than assuming a signed maximum. The pass
starts with **no** incoming assumptions, including on recursive edges.

For a fixed slice length contract, the proof targets the second
word of the native slice ABI, not the data pointer. Alongside the interval,
a per-SSA-value mask tracks consecutive low zero bits through constants,
copies, AND, and native-width sums and differences. An interval alone cannot
prove divisibility unless it is a singleton. For example, `64 + (q & 64)`
proves both a maximum of 128 and divisibility by 64. The callee can fold
these two checks and still use the proven length for whole-chunk SIMD.
Equal-length contracts are certified independently of numeric bounds. At each
call, two length words must be the same SSA value, equal singleton values, or
matching native-width `end - start` definitions whose corresponding endpoints
are identical SSA values or equal singletons. This looks through copies and
one subtraction, not arbitrary arithmetic. Distinct pointers are fine:
`dot(x[0..n], y[0..n])` qualifies. Merely sharing a range or an end does not.
Only matching comparisons of the original incoming length registers (or their
copies) can fold. A failed equality proof retains the equality guard without
invalidating an independent bound or divisibility proof.

For the first 64 ABI words, the caller pass also intersects positive `usize`
facts over all certified calls. This can remove the empty-loop edge without
changing the declared contract. One zero or unknown length keeps that edge.
A merged entry can dispatch directly to SIMD only with the proven nonempty
length, a safe upper bound, whole chunks, zero seed and zero start.

Run `python3 tools/bench/refinement_calls.py --baseline build/bhopc-before-cross --asm`
on macOS ARM64 after saving a pre-change compiler under that name. This pairs
identical sources across compilers, including an unchanged packet-ring control
and a two-size checked variant.

Every reference must be accounted for. Roots, address escapes, static
relocations, an unknown argument or an analysis budget miss block the
optimization. Only then does the ordinary range pass start the callee with
bounded incoming SSA registers. No fact attaches to a mutable storage
location, later definition, or arbitrary memory load. Inlined bodies still
rely on local range analysis. This is a call-boundary optimization, not a
claim that generic or unsafe code cannot manufacture an invalid value.
The Lean probe does not verify this compiler implementation.

Reproduce on macOS ARM64 (omit `--asm` without llvm-objdump or on other targets):

```sh
make -j4 compiler
build/bhopc test tools/bench/refinement_tests --opt=1
build/bhopc test tools/bench/refinement_tests --opt=3
python3 tools/bench/refinements.py --asm --builds 9 --runs 61
```

The runner derives four variants from `tools/bench/styles/algorithms/functional.bhop`.
It leaves the suite source untouched. Plain is unmodified. Manual asserts the
bounds. Local packs and immediately projects the inputs of `cost`. Signature
passes `Node` arguments across the call boundary. Both refined variants use
an identical local `Split` in the matrix-chain closure (`k < j <= 111`).
The generated inputs, executables and listings are in `build/refinement-bench/`.

Original explicit-projection experiment (commit `55538ef`): native `--opt=3` medians in ms, randomized interleaved order after
warm-up, 9 uncached builds including linking and 61 algorithm timings from the
benchmark itself. Every result checked (160, 70136, 348790 respectively).

| Work | Plain | Manual | Local | Signature |
|---|---:|---:|---:|---:|
| Build | 116.449 | 116.822 | 117.378 | 116.523 |
| Held–Karp | 1.665 | 1.659 | 1.671 | 2.378 |
| Floyd–Warshall | 0.855 | 0.854 | 0.851 | 0.887 |
| Matrix chain | 0.516 | 0.497 | 0.497 | 0.496 |

Static ARM64 counts through the first return, not dynamic instruction counts:

* `cost`: 39 → 31 instructions. Four multiply and two add overflow branches
  become two input guards. For indices through 95 the largest intermediate
  before `% 97` is `95*43 + 95*79 + 95*95*13 = 128915`.
* Matrix-chain callback: 44 → 42 instructions. Four index panic call sites
  become two (i and j remain); one split guard replaces two bounds checks.
  Total conditional branches drop from seven to six. Arithmetic checks remain.
* Manual and refined forms achieve the same counts. This shows reuse of the
  existing optimizer, not a speed advantage over explicit guards. Small timing
  differences are noisy, especially for sub-millisecond workloads. Build times
  compare input variants under the same compiler, not compiler versions.
* The signature variant repeats validation in the Held–Karp caller and callee.
  Better assembly in `cost` alone does not mean a faster program. Before using
  incoming parameter facts directly, seal all safe construction paths and
  establish preservation across calls. Keep the defensive guards until then.

Cast-free rerun (5 builds, 41 timings per variant): the same fast-path counts
as above. Plain vs signature medians in ms: Held–Karp 1.661 vs 2.364,
Floyd–Warshall 0.852 vs 0.888, matrix chain 0.513 vs 0.498. Implicit widening
removes source casts, not the defensive checks across the function boundary.

With call-boundary proofs (9 builds, 61 timings per variant), the signature
`cost` fast path has **27 instructions and no conditional branches**, versus
31 and two for manual/local and 39 and six for plain. Median build time was
118.046 ms for signature vs 117.148 ms plain. Signature vs plain medians in
ms: Held–Karp 2.393 vs 1.670, Floyd–Warshall 0.887 vs 0.851, matrix chain
0.497 vs 0.516. The only remaining direct call to `m0_cost` in the signature
listing is from Floyd–Warshall. The standalone improvement does not address
Held–Karp's inlined calls; those require a separate investigation.

## Application indexing experiments

`python3 tools/bench/refinement_apps.py --asm` derives variants of the existing
BFS maze and graph churn programs under `build/refinement-apps`. Omit `--asm`
without macOS ARM64 llvm-objdump. The original programs stay unchanged.
The runner checks the full visitation trace, solution and total path length,
rejects bad maze sizes, starts and reachable neighbors in the refined variants,
and checks both graph snapshots against the independent ring calculation.

Native `--opt=3` on ARM64, 31 randomized interleaved runs after two warmups.
BFS measures 50,000 solves with the application timer; graph measures the whole
process. Values are median ms (median absolute deviation).

| Workload | Control | Manual checks | Refinements |
|---|---:|---:|---:|
| Maze, dynamic parents | 23.622 (0.098) | 25.527 (0.226) | 25.658 (0.176) |
| Maze, fixed parents | 26.118 (0.132) | 25.458 (0.139) | 25.812 (0.251) |
| Ring, slice helpers | 9.280 (0.168) | 9.250 (0.163) | 9.270 (0.148) |

The dynamic control is the original BFS. Other maze variants require 99 cells;
the manual and refined versions also validate the start, every dequeue and
every visited neighbor. Static index panic sites drop from 9 to 8 with dynamic
parents and 8 to 4 with fixed parents. These counts exclude contract checks.
Repeated validation costs more than it saves versus the original BFS.

The original ring took 9.367 (0.115) ms. The slice control extracts the two
connection phases into non-inlined helpers borrowing the ID table. Requiring
49,152 IDs removes both index panic sites in each helper, but yields no clear
end-to-end gain. Owner and generation checks remain necessary across churn.

### Validate the maze at construction

`python3 tools/bench/refinement_apps.py --construction --asm` checks the
99-cell size, start, goal and every adjacency entry before traversal, including
unreachable rows. Validate in `usize` before narrowing: 256 must not become
cell 0. The immutable traversal does not assume that arbitrary byte loads are
valid cells. A 256-entry parent table covers every byte index. The compact
version stores predecessor + 1 in a byte, leaving zero for unseen. Marking on
discovery permits a 99-entry FIFO without wraparound; queue indexing stays
checked. This is a representation experiment, not compiler propagation of
arbitrary element predicates through memory.

ARM64 `--opt=3`, median ms (MAD), 31 interleaved trials of 50,000 solves.
Input construction is outside the timed region. Every variant matches the
original trace and path; separate cases cover a full queue, duplicate edges,
a self-loop, an unreachable goal, identical endpoints and malformed inputs.

| Variant | ms (MAD) |
|---|---:|
| Original | 23.679 (0.137) |
| Validate on traversal | 25.644 (0.128) |
| Validate on construction, original storage | 23.702 (0.103) |
| Byte edges | 23.693 (0.112) |
| Byte edges, 256 machine-word parents | 29.928 (0.162) |
| Byte edges, 256 byte parents | 23.710 (0.124) |
| Compact plus fixed FIFO | 19.480 (0.098) |
| Same FIFO, manual input assertions | 19.437 (0.121) |
| Same FIFO, additionally recheck each neighbor | 18.181 (0.064) |

Moving validation to input recovered the repeated-check cost on the original
layout. The additional gain came with the queue change, not from refinement
syntax. Rechecking neighbors was faster on the compact FIFO in this run;
branch counts alone do not explain performance.

### Uniform element ranges for private storage

The native SSA range pass can now recover `[0, max stored]` for loads from a
private, fully zeroed stack slot. The proof is about the allocation, not a
nominal refinement or an application. It uses a single conservative range
for all elements, not per-index facts. The existing scalar consumers can use
that range for indexing, arithmetic or argument proofs.

First inventory all SSA uses. Require one full zeroing operation dominating
the load, a single element width, unsigned reads and no pointer escape. Only
direct slot addresses and one addition of an aligned, in-bounds offset qualify.
The range walk joins the maxima of nonnegative store values that fit without
truncation. Every static store must have been analyzed before consuming a
load, including writes in other branches and backedges. A skipped or unknown
store keeps the check. No iteration to a fixed point or optimistic initial
load assumptions. Skip functions above 256 slots, 4096 SSA names or 512
blocks. This does not cover nested heap lists, borrowed buffers, or general
aliasing. The BFS construction variants retain their previous index-site counts.

`python3 tools/bench/refinement_calls.py --baseline build/bhopc-before-elements --asm`
includes a validated remapping table. With the baseline at `88612e2`, 31
interleaved ARM64 trials took 7.821 ms (MAD 0.062) before and 7.367 ms (MAD
0.087) after. Input validation remains; the inner consumer index panic site
is gone. The independent checksum is 880803840.

### Push-built lists

On 64-bit targets the same range walk recognizes private `List.with_capacity`
descriptors for `u8`, `u16`, `u32`, `u64` and `usize`. The summary follows
one owner across compiler-generated growth, not the old buffer address.
Only the initialized prefix qualifies: the list index check still applies.
Each published length increment must follow a matching append store in the
same block. Unrecognized writes, mutable views, escaping pointers and unknown
push ranges prevent using the summary. Compiler drop glue is allowed only
at exit. This is not a general heap alias analysis.

`python3 tools/bench/refinement_calls.py --baseline build/bhopc-before-heap --asm`
adds `heap-elements` (baseline `efde3e1c`). On ARM64 it retained validation
and the list bounds check, removed the palette index check (two index panic
sites down to one), and returned 880803840. Guard elimination alone
regressed by 6–7%. In a fixed-address ARM64 diagnostic, replacing the guard
with two NOPs took 10.011 ms vs 10.618 ms originally; compacting the loop
at the same start address took 11.303 ms. This isolates a sensitivity to
loop layout, not the exact microarchitectural cause.

LICM previously left the list data pointer load behind the list index guard.
It now permits a guarded ordinary load from a unique, direct frame base
in a memory-invariant loop with an unconditional preheader, subject to slot
bounds and alignment. The pointer itself is read once; dereferencing it
remains guarded. ARM64 then folds the scaled address into the element load.
No padding or list-specific machine-code rules are needed.

In 31 interleaved ARM64 trials the heap medians (MAD) were 10.823 (0.050) ms
before, 11.481 (0.050) ms with element facts alone, and 7.798 (0.057) ms
with LICM, a 27.9% time reduction vs baseline. The stack control was flat
at 7.490, 7.473 and 7.477 ms. All variants returned 880803840.

### Image and inference workloads

Save the compiler at `02bec6b` as `build/bhopc-before-vision`, then run
`python3 tools/bench/refinement_vision.py --baseline build/bhopc-before-vision --asm`.
Identical checked sources, ARM64 native `--opt=3`, 31 interleaved pairs.
Times include the full output checksum walk, but not data generation. Each
variant must match an independent Python integer reference on every trial.

| Workload | Before ms (MAD) | After ms (MAD) | Time saved |
|---|---:|---:|---:|
| Interleaved RGB888 to grayscale | 14.790 (0.043) | 10.944 (0.044) | 26.0% |
| Five-tap binomial convolution | 16.046 (0.050) | 11.569 (0.054) | 27.9% |
| 32×32 tile histogram equalization | 12.952 (0.061) | 12.476 (0.064) | 3.7% |
| 8×64 by 64×8, pretransposed weights | 20.631 (0.064) | 1.237 (0.010) | 94.0% |
| Two unsigned layers, 64 → 64 → 8 | 95.168 (0.258) | 7.180 (0.041) | 92.5% |

RGB and convolution remain scalar. The range pass proves nonwrapping u32
arithmetic, retaining width for later consumers. The dot matcher independently
rechecks the product bound from its loads even when the multiply has already
lost its overflow check. Histogram updates reuse a nearby computed address
when single-definition bases designate the same frame slot and the offset
is identical. No counter bound or general mutation invariant is assumed.

The destination bounds checks and postprocessing checks still apply. These
are small cache-resident examples, not throughput claims for arbitrary sizes.

### Review checkpoint: fact boundaries and affine loops

* `IntegerInterval.constrain` is shared by lexical flow and declared bounds.
  `OrderFact` means `lhs + gap <= rhs` for a nonnegative mathematical gap.
  KIR spends slack on fresh temporaries; SSA keeps three distinct outgoing
  targets per value in each dominator snapshot, preferring larger gaps then
  lower target IDs. Equality supplies zero-gap edges in both directions.
  Queries follow up to eight links with a queue of 24 paths. Overflow,
  eviction and exhaustion can lose proofs; absence never proves a comparison.
  Backward unsigned addition transfer requires full width and evidence of
  non-wrap for the entire offset. This is not a general difference solver.
  `test_order_finite_oracle` enumerates 729 graphs, checks the 178 satisfiable
  ones in both insertion orders against three-rank models, and requires
  retention of every direct edge in those graphs.
* A header phi's identity does not make its value loop invariant. For upward
  induction, require a dominating limit definition or rematerialized literal,
  and prove entry ordering from endpoint separation, relationships or the
  entering edge. Comparing two upper endpoints alone is insufficient.
* After SSA destruction, `lir_affine_dot.bhop` reconstructs local definitions
  rather than reusing stale SSA names. Starting at the checked accumulator,
  follow product and load inputs and flatten modular full-width additions
  into one induction coefficient and up to two invariant terms per stream.
  Require coefficient one, two unsigned byte loads (one for a repeated
  product operand), no other effects and no escaping stale values. The latch step may be local or uniquely defined
  at entry. Only redirect the proven preheader. A constant seed reduces the
  available sum capacity; a nonempty remainder runs the original scalar loop.
* Limits: zero start, constant count and seed, a rotated body with a simple
  latch, at most 24 body instructions, 8 address visits per stream, 256
  blocks and a 256-unit continuation walk. Unknowns decline this transform.
  Dynamic dot and other SIMD passes still have separate recognition logic.
  This is not a general SSA vectorizer or a proof of all construction paths.

Run `python3 tools/bench/refinement_variants.py --opt 1` and repeat with
`--opt 3`. For macOS ARM64 with `llvm-objdump`, add `--asm` for observation
or `--expect-neon` for a separate codegen gate. The Python oracle checks
all 1,024 outputs outside the timer and the timed checksum on every run.
The probe uses a 16-bit rescale shift to keep longer dots in byte range.

Local ARM64 medians in ms, alternating 11 runs with `--baseline` pointing
at a compiler built from `338ccc1` and the new compiler from `a07708e`:

| Variant | Before | After |
|---|---:|---:|
| Original ordering | 1.417 | 1.355 |
| Both indices commuted | 15.417 | 1.226 |
| Seed 65537 | 15.285 | 1.487 |
| Separate guards | 1.404 | 1.341 |
| Combined guard | 15.234 | 1.228 |
| 63 terms (scalar control) | 14.453 | 14.440 |
| 65 terms | 15.008 | 1.726 |
| 96 terms | 22.751 | 8.493 |
| 127 terms | 31.050 | 15.228 |
| 128 terms | 1.938 | 1.974 |
| 97, commuted, seeded, combined guard | 23.136 | 8.808 |

NEON appeared in 3 of 13 variants before and 12 of 13 after. The 63-term
case stays scalar. A single optimized compiler-object rebuild on the same
sources took 6.47 vs 6.49 s and 744 vs 736 MiB peak RSS; treat this as a
smoke check, not a statistically significant cost estimate.

For the next review, prioritize invalidation of SSA edge facts at joins,
header limits changed on backedges, aliasing and live-outs after register
coalescing, and the remaining positional dynamic reduction paths.

### Conformance after the second review

`make refinement-conformance` runs the experimental fixtures through the
normal conformance runner at optimization levels 1 and 3. These are separate
from the normative suite: the bootstrap compiler does not implement this
syntax. `guard-domain` compares all 4,096 triples in `[0,16)^3` against a
closed-form result. This source test does not guarantee a particular CFG.
`byte-domain` checks every signed and unsigned byte value; `dot-boundaries`
checks unscaled results for every length from 0 through 129. Static and
runtime conversion cases distinguish diagnostics from required traps even
when the final destination has an ordinary integer type.

Run `build/bhopc test pkg/compiler --filter rotated_guard` for the five-block
SSA regression and `--filter checked_offset` for the evidence matrix. An
unrelated entry expression cannot supply a zero offset. The affine pass now
also accepts a uniquely defined step in the specific preheader it versions.
The first expansion of `refinement_variants.py` had 22 variants including seeds 1 and
2; `--expect-neon` remains a separate ARM64 codegen check, not a semantic
requirement. The 13-case measurements above refer to the earlier suite.

### Checked byte squares

The 26-case suite adds four sum-of-squares controls. When both operands
refer to one byte load, the affine reduction reuses its hoisted address.
ARM64 uses one load stream and `UMULL`/`UMULL2` with identical source
registers. The existing count, seed, exit and scalar tail checks still apply.
An extra unused load blocks the rewrite. The Python oracle checks every
scaled output and the checksum; separate runtime tests check the unscaled
result at `u32.MAX`, a changed lane, a changed tail and overflow by one.

Local ARM64 `--opt=3` medians in ms, seven alternating runs against
`101931e` with `--baseline`, `--runs 7` and `--expect-neon`:

| Bytes per row | Before | After | After codegen |
| ---: | ---: | ---: | :--- |
| 63 | 12.002 | 11.848 | scalar |
| 64 | 15.396 | 1.096 | NEON |
| 65 (seed 17) | 13.314 | 1.570 | NEON + tail |
| 128 | 29.232 | 1.751 | NEON |

These are repeated row-square workloads, not general matrix multiply gains.

## Generalization for real code (Phases 1–4)

* **Standard interfaces & casts:** Transparent integer refinements inherit
  `Format`, `Eq`, `Ord`, `Hash`, `Clone`, `Plain`, `Send`, `Encode`, and
  `Decode` from their base integer (allowing `io.print("{}", port)`,
  `Map[Port, V]`, `p.cmp(q)`, and widening `digit as u32`), while remaining
  excluded from `Integer`/`Number` so `math.truncate[Port]` cannot bypass
  refinement validation.
* **General non-owned structs & projected `edit`:** Record refinements accept
  any non-owned struct (including `str`, `f32`/`f64`, `bool`, nested structs,
  and refined integer fields), support `self.field.byte_len()` on `str` fields,
  allow direct mutation of fields not referenced by the predicate, and support
  projected `edit`/`try_edit` targets (`edit(mut h.cursor)`, `edit(mut xs[i])`).
* **Sealed loads & call returns in SSA:** `kir_to_lir` attaches refined
  integer intervals (`LirFunc.value_bounds`) to scalar `.Load` and `.CallDirect`
  instructions; `lir_ranges` intersects them immediately so `dist[e.to]` (from
  `[]Edge`) and `dist[next_node(n)]` eliminate bounds checks at `--opt=3`
  (verified with `@expect_codegen(no_bounds_checks)`).
* **Flow-sensitive slice & `str` length facts:** `if (xs.len() >= N)` /
  `if (xs.len() == 0) { return ...; }` refines `xs` into slice refinement
  aliases without an `as` cast; `type NonEmptyStr = str where (self.byte_len() > 0);`
  supports `.check()`, flow refinement, automatic optional wrapping, and `str`
  method calls.
* **Signed `i8` NEON/SSE2 checked dot & element bounds:** `aot.bhop` emits
  signed `SMULL`/`SMULL2`/`SADALP` on ARM64 NEON and SSE2 `PSRAW`/`PMADDWD`
  on x86-64 for checked `i8 * i8 -> i32` dot products (up to 131,071 terms
  with zero seed), and `reduction_facts.bhop` consumes `LirFunc.value_bounds`
  for refined element slices such as `[]Digit`.
