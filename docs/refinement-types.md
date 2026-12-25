# Experiment: checked nominal integer intervals

This is a design probe, not accepted syntax. No changes to either compiler,
the normative grammar or the proof library's default imports. Start with one
use case: validate a port once and carry it through ordinary calls and tasks.

```text
type Port = distinct u16 where (self > 0);
type Percent = distinct u8 where (self >= 0 && self <= 100);

fn parse_port(raw: u16) ?Port { return Port.check(raw); }
fn number(port: Port) u16 { return port as u16; }
```

## Parsing experiment

Add a third alternative to `type_declaration` in Appendix A.2:

```text
| "type" IDENT "=" "distinct" IDENT "where" "(" expr ")" ";"
```

`where` is contextual only after the single base name in this production.
The real parser must check its spelling there. Like `tools/grammar/check.py`,
the probe treats it as IDENT even there. Keep `where` usable as a name.
There is no new expression precedence or type suffix at use sites. Accept
only builtin fixed-width integer bases after resolution, not type parameters,
other distinct types or paths. No inferred anonymous predicates in signatures.

Why not append an optional `where` to `distinct type`? In the full grammar
that adds IDENT to the follow set of `type`. After `fn()` it could be the
return type or the suffix. The probe reports 15 conflicting actions. The
single-name alternative instead grows the baseline from 3385 to 3391 states
with no conflicts. This measures grammar compatibility, not compiler speed.
If general bases become necessary, try a delimited base before reserving a word.

## Semantic proposal

* Check predicates **once per declaration**. Accept conjunctions of comparisons
  `self < k`, `<=`, `>`, `>=`, `==` with signed integer literals. `self` is
  the immutable base value, not a method receiver. Reject calls, captures,
  arithmetic, disjunction and floats. Intersect with the base domain and reject
  empty intervals. Normalize strict bounds using mathematical integers, not
  machine `k+1` or `k-1`. Store inclusive endpoints with the public declaration
  and invalidate clients when they change. Different declarations stay distinct
  even if their normalized intervals agree.
* `R.check(B) -> ?R` is a reserved generated static method, evaluating its input
  once. Return null on failure. Fold constant calls without changing their type
  or failure behavior. No contextual literals, implicit narrowing, direct
  `as R`, unchecked generic numeric construction or inherited numeric operators.
  Project by value via `as B`; arithmetic on B requires a fresh check to repack.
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

Before implementing: decide whether the restrictions on ordinary `distinct`
are worth a separate spelling. Then specify paired acceptance/rejection cases
for both compilers (including raw casts, generic zero creation, aliasing and
cross-module bounds changes), prove normalization agrees with predicate
execution, and benchmark clean and incremental builds against the baseline.
