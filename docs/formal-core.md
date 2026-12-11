# Formalizing the core of BunnyHopper: plan

Revision 3, 2026-11-26. Section references such as "7.3" are to `spec/`,
and "DESIGN 5.8" is `bootstrap/DESIGN.md`.

**Status.** The owner approved the two-strand plan with **Core-T first, then
Core-O**, and scoped Lean 4 strictly to **proving the specification's core
calculi** (never a compiler implementation in Lean); the C bootstrap compiler
`bhopc` is validated differentially against the spec via round-trip, conformance
and oracle tests. Since revision 1:

- DT2, DT3 and DT4 are taken: safety round S1 put "decisions on known
  types" (8.2), the closed composition of conversions (3.10) and
  conformance at the instantiating site (8.3) into the spec, and bhopc
  implements them. GT1 to GT6 and GT8 are closed by that.
- GT7 is decided: a generic method never satisfies an interface method.
- G1 and G2 (Appendix A) are closed (and the `ref`/cycle-collector model they
  pertained to was replaced by §7.10 lexical lifetimes).
- FT0 is done: `formal/core-t.md` has §6 (algorithm A), the deviation
  inventory (§7) and the trace (§8), `tools/formal/trace.py` passes, and
  the owner reviewed core-t.md on 2026-10-28.
- FT1 is done. `bhopc check --dump-types=json` (DESIGN 4.19) carries
  the T6 instance-edge assertion. `tools/formal/annotate.py` and
  `tools/formal/roundtrip.py` make up the round trip.
  [`formal/roundtrip.md`](../formal/roundtrip.md) records the results:
  of 3009 accepted programs, 3 fail, all on nameability.
- **Revision 3 (Core-O alignment):** Part II is updated from the earlier
  `ref` / runtime-mark / cycle-collector / `@borrows`-clause design to the
  current chapter 7 memory model: flow-sensitive moves and reverse-order
  destruction (7.1, 7.2, 7.8), call-scoped exclusivity (7.3), and lexical
  scoped references & reference-bearing structs proved by declaration-order
  outlives (7.10, including scoped-returning `self`/`mut self` methods).

The other decisions of section 9 stand as recommended until the owner
says otherwise. **Next:** Lean 4 Core-T proofs (FT4–FT5), followed by Core-O
(F0–F6). The appendices are kept as written, as the record of what earlier
drafting found.

**What changed.** The owner's new priority is to *show that the way
BunnyHopper relaxes and narrows Hindley–Milner is sound, because deviations
from known good designs are where things go wrong.* The plan now has two
strands:

- **Core-T** (Part I, new): types, inference and type-directed elaboration.
  It is the first proof target.
- **Core-O** (Part II): the ownership core of revision 1, renamed. Its
  theorems are now O1 to O3.

The strands meet at kinds and modes (T.7). Core-O takes the explicitly
typed programs that Core-T elaborates as its input.

**Contents.**

- Part I: T.1 why first; T.2 deviation inventory; T.3 theorems; T.4
  calculus; T.5 empirical side; T.6 Lean; T.7 meeting Core-O.
- Part II: sections 1 to 7 of revision 1.
- Shared: 8 milestones; 9 decisions; 10 risks.
- Appendix A: Core-O gaps G1 to G6.
- Appendix B: Core-T gaps GT1 to GT8, with probes. Two of them change a
  program's behaviour, one when inferred types are written in and one when
  a statement moves. One more is bhopc guessing a type.

---

# Part I. Core-T: types, inference and elaboration

## T.1 Why this strand comes first

BunnyHopper's inference is local and bidirectional. Bodies are monomorphic.
Generic bodies are checked once against their constraints. Each of these
parts has a well-studied ancestor. But BunnyHopper adds things those ancestors
avoid:

- implicit conversions;
- untyped constants with late defaulting;
- closures that wait for their parameter types;
- **type-directed elaboration**: which subexpressions `try` unwraps,
  whether a chain flattens, which `??` form applies, and which error
  conversion an unwrap inserts.

8.2 sums this up in one sentence:

> A body therefore has at most one typing, and the result does not depend
> on the order in which the compiler visits it beyond the rules above.

That sentence is a coherence theorem and an order-independence theorem,
stated in prose. OC14 and OC15 were holes in it. Drafting this part found
two more (GT1, GT2). In each, the same body behaves differently after one
of two changes: writing in the types inference found, or moving one
statement. Neither is a crash. But both break what makes local inference
trustworthy: an annotation the compiler accepts never changes what the
program does.

Core-T is also the cheaper strand. Its proofs are about terms and
substitutions, not stores and marks. Its first test (T.5 a) needs one
small bhopc flag and runs over the existing conformance suite.

## T.2 Deviations from Damas–Milner

Damas–Milner (HM) has:

- let-generalization;
- principal types found by unification, in any order;
- no conversions;
- no meaning that depends on types.

Each BunnyHopper deviation below gives four things: the spec rule (**Spec**),
the nearest known-good design (**Near**), how BunnyHopper differs (**Diff**),
and the specific risk (**Risk**).

Risk levels describe coherence and soundness, not convenience:

- **high**: a change of meaning is confirmed or likely;
- **medium**: an order dependence or substitution failure is plausible,
  and the proofs must rule it out;
- **low**: the effects are error-only.

**D1. No let-generalization; open variables are fixed by later uses.**
- **Spec:** 8.2 rule 3; 2.7 ("context may come later").
- **Near:** "Let should not be generalised" and OutsideIn(X) (Vytiniotis,
  Peyton Jones, Schrijvers, 2010/2011); Rust and Swift body-wide
  inference.
- **Diff:** stricter than `MonoLocalBinds`. Nothing local is polymorphic,
  closures included, and every variable belongs to one body. That much is
  a safe restriction. The deviation is that variables stay open across
  statements while decision points (D5, D6, D8) read them.
- **Risk:** **medium**, order dependence. Unification alone is
  confluent. The risk comes only through decisions that observe a
  partly solved variable.

**D2. Expected types, and the rule-1 equation.**
- **Spec:** 8.2 rule 1. There is one equation, "never tried and dropped".
  `?U` and `U ! E` are peeled off while `R` is not of that form, and there
  is no equation for a `dyn` form. Expected types also come from 5.4
  (comparison operands), 5.8 (`.V`, `.{}`, `.name()`, elements) and 5.12
  (branches).
- **Near:** local type inference (Pierce & Turner, 2000); colored local
  type inference (Odersky, Zenger & Zenger, 2001); bidirectional typing
  (Dunfield & Krishnaswami, 2013, and their 2021 survey).
- **Diff:** the expected type contributes an *equation*, chosen by the
  outermost constructors. It is neither a minimal subtyping constraint
  (Pierce–Turner) nor a pure checking mode. The peeling is a heuristic
  for the conversions `T→?T` and `T→T!E`.
- **Risk:** **medium**, loss of uniqueness. With `fn mk[T]() ?T` and
  `X = ? ?i32`, two typings exist: `T = ?i32`, and `T = i32` plus a wrap.
  They give different values. So the declarative system must contain the
  rule itself. Also, `X` may still be a variable at the call, and the
  rule reads its head "as known". Lemma K1 (T.3) must show that this only
  produces errors.

**D3. Implicit conversions applied after matching; the slice match.**
- **Spec:** 3.10 rules 1–7; 8.2 rule 2 ("conversions apply after the
  match"; a collection matches a slice parameter; "no other conversion
  takes part").
- **Near:** coercive subtyping and coherence: Reynolds (1980, 1991);
  Breazu-Tannen, Coquand, Gunter & Scedrov (1991); Luo.
- **Diff:** coercions stay out of the solver: inference only equates.
  That is the safe direction; Swift scores optional promotions inside its
  solver. But the rule needs a precise notion of "strict" (no
  conversion). Given `h[T](a: ?T)` and `o: ?i32`, `h(o)` gives
  `T = i32`, and `T = ?i32` with a wrap would also check.
- **Risk:** **medium**, incoherent elaboration if two coercion paths
  reach one target. Lemma C needs the coercion relation to be a partial
  function. 3.10 states compositions case by case (GT6), and strictness
  is under-specified (GT8).

**D4. Argument order and literal defaulting.**
- **Spec:** 8.2 rule 2 (other arguments, then function literals, then
  untyped constants); 2.7 (defaults `i64` and `f64`; a constant local
  defaults when it is a method receiver).
- **Near:** Haskell 2010 numeric defaulting (4.3.4); C#'s phased method
  type inference.
- **Diff:** two literal classes, defaulted at the end of the body. That
  much is Haskell's defaulting, and it is order-free. The deviation is
  defaulting at the point of need for receivers:
  `let b = 1; _ = b.cmp(2); let c: u8 = b;` fails, while the reverse
  order checks.
- **Risk:** **low**. It is documented, and Lemma K1 makes it error-only.

**D5. Closures typed from the expected type, and delayed.**
- **Spec:** 8.2 rule 2 ("waits until it is known"); 5.11 (the kind,
  `fn`, `ref fn` or `shared fn`, comes from the expected type, also
  through `?` and also when the result is inferred later).
- **Near:** C# lambda inference (output types only after input types are
  fixed); checking a lambda against a known arrow (Pierce–Turner,
  Dunfield–Krishnaswami).
- **Diff:** a closure may wait past its call, so its body is checked out
  of text order, and its result can fix variables that later statements
  have already read.
- **Risk:** **high**, order dependence and stuck waits. Confirmed: bhopc
  does not wait. It guesses `void` instead (GT3).

**D6. Method calls, fields and `.name` need a known head type.**
- **Spec:** 8.2 rule 3; 2.7 (receiver defaulting); 5.8 (`.V`, `.{}`,
  `.name()`).
- **Near:** Rust's "type annotations needed" (E0282); Swift's implicit
  member expressions; OCaml's type-directed disambiguation, whose
  `-principal` mode warns when the information used depends on the order
  of propagation (Garrigue). That warning is exactly the safeguard
  BunnyHopper lacks.
- **Diff:** name resolution reads a type as known at that point.
- **Risk:** **low**, if every such point is "stuck or decided", that is,
  it errors and never guesses (K1).

**D7. Type parameters fixed through constraints (rule 4).**
- **Spec:** 8.2 rule 4; 8.3 (structural conformance, visibility at the
  site, constrained methods of 4.3).
- **Near:** improvement for qualified types (Jones, 1995); functional
  dependencies (Jones, 2000); Rust's associated-type projection.
- **Diff:** the dependency is not declared. It is read off a structural
  method lookup, whose answer can depend on the site, through visibility.
- **Risk:** **medium**, meaning that depends on the instance.
  Confirmed: a private method satisfies a constraint from outside its
  module (GT4), and rule 4 binds to a generic method's own parameter
  (GT7).

**D8. Type-directed elaboration, decided on the generic definition.**
- **Spec:** 9.3 (the unwrap positions, "the expected type wins", nested
  layers, error-type identity at each unwrap); 9.5 and 3.10 rule 6
  (explicit error conversions); 5.5 (chains flatten "as known at the chain"; `??` takes
  `b: T` or `b: ?T`). All of these are decided "on the definition, for
  every instance alike".
- **Near:** the elaboration of type classes and its coherence (Wadler &
  Blott, 1989; Jones, 1993; Bottu, Xie, Marntirosian & Schrijvers, 2019);
  Swift's optional promotion as a warning example.
- **Diff:** meaning depends on whether a subterm's type is an optional or
  an error union. On a rigid type parameter, the spec fixes the answer
  parametrically. On an **inference variable**, 5.5 decides "as known"
  and 9.3 says nothing.
- **Risk:** **high, confirmed twice.** GT1: writing in the inferred types
  turns a chain's `null` into a non-null `? ?i32`. GT2: moving one
  statement below a `try` turns an error into a success. GT5 leaves a
  choice point in `??`.

**D9. Generic bodies checked once.**
- **Spec:** 8.4 (checked once; `T` is move-only unless `Plain`; literals
  must fit every type the bounds admit; exactly two instantiation-time
  errors); 8.5 (an operator in generic code is the instance's operator).
- **Near:** Featherweight Generic Java (Igarashi, Pierce & Wadler, 2001)
  and bounded quantification; type-class dictionary semantics;
  Featherweight Generic Go (Griesemer et al., 2020), which checks once and
  then monomorphizes.
- **Diff:** bhopc monomorphizes and *re-checks* every instance
  (DESIGN 4.9).
- **Risk:** **high**, instance-dependent errors or meaning. OC14 and OC15
  were both instances deciding differently from their definition. T5
  rules out this whole class.

**D10. Kinds and type parameters.**
- **Spec:** 3.1 (structural kinds; listed `Plain` and `Send` across
  modules); 8.2 (second-class type arguments; no `fn` types; no mutable
  views except one `mut` parameter used as itself); 8.4 (`Storable`).
- **Near:** Rust's `Copy` and the implicit `Sized` bound; Swift's
  `~Copyable`; kinds as calling conventions (Eisenberg & Peyton Jones,
  2017).
- **Diff:** kinds are computed, so they change under substitution, and
  one exception depends on the body.
- **Risk:** **medium–high**, failure of substitution at second-class
  instances. Core-T meets Core-O here (T.7).

**D11. Finite instantiation.**
- **Spec:** 8.4, now instance-based and checked per module (item 28,
  option B): the instances a module's own uses need, with the calls the
  language makes, are walked; type arguments deeper than 32 are
  `instantiation-too-large`, types over 4,096 parts `type-too-complex`.
  The instantiation graph and `instantiation-cycle` are gone.
- **Near:** Rust's and C++'s instantiation depth limits, here fixed by
  the spec and reported at the use; formerly the CLI's
  expansive-recursion rule (ECMA-335 II.9.2) and Kennedy & Pierce (2007).
- **Diff:** none in kind: a call through a constraint reaches the bound
  type's method, as the monomorphizer does.
- **Risk:** **low**, the walk always terminates; a checker that misses a
  source of instances (derived methods, decorators, closure instances,
  destruction) accepts a program the spec rejects.

Nominal type identity (3.10) and interfaces without generic or default
methods (8.1) are not deviations. They keep conformance a lookup.

## T.3 Theorems

The calculus (T.4) has three parts:

- a surface language, **Core-T-S**;
- a declarative system **D**, which relates a body to a *ground* typing θ
  and an elaboration;
- an explicitly typed target, **Core-T-E**.

**A** is the algorithm, shaped like bhopc's checker.

Every type-directed choice of D is a **decision function**
`dec(site, θ)` of the ground types. The sites:

- whether each `try` position unwraps;
- the error conversion at each unwrap;
- whether a chain flattens;
- the `??` form;
- the coercion at each expected position;
- the rule-1 equation;
- whether each argument is strict;
- the closure kind;
- `.name` and method resolution.

In a generic body, θ leaves the parameters rigid.

**T1. Soundness of Core-T-E.** A well-typed Core-T-E term evaluates to a
value of its type, panics with a defined kind, or diverges. This is in a
value semantics, since Core-O adds ownership. T1 fixes the run-time
meaning of every coercion and elaboration node, so that "same
elaboration" (T3, T5) means the same behaviour.

**T2. Inference soundness.** If A accepts a body with θ_A and elaboration
`e_A`, then D derives `θ_A ∘ default` with elaboration `e_A`, and `e_A` is
well typed. The key lemma is **K1, stuck or decided**:

- at every decision site, A either knows the head constructors that `dec`
  reads, from the constraints processed so far, or it reports an error;
- substitutions only grow, so a known head never changes, and A's
  decision equals `dec(site, θ_final)`.

GT1 and GT2 are counterexamples to K1 today, so T2 needs decision DT2
(section 9).

**T3. Coherence: at most one typing.**

- (a) Up to defaulting, D admits at most one ground typing of a body.
- (b) The elaboration is a function of that typing.

So two derivations give identical Core-T-E: the same types, coercions,
unwraps, flattenings, `??` forms and error conversions. Two lemmas carry
the proof:

- **Lemma C:** coercion `τ ⇝ σ` is a partial function on ground types.
- **Lemma U:** wherever a decision feeds an equation back (`??`, rule 1,
  an unwrap that changes a binding's type), D has a unique fixed point.

Coherence here is *syntactic* (identical elaboration), not semantic
(Reynolds; Bottu et al.). It is far cheaper in Lean, and it holds for
BunnyHopper's design once the gaps are closed.

**T4. Order independence, honestly.** The fixed orders of 8.2 stay:

- statements in text order;
- other arguments, then literals and closures, then constants;
- deferred checks after defaulting.

The claims:

- (a) **Confluence.** Within those orders, equations may be solved in any
  order, and give one most general unifier up to renaming. The
  unification is first-order, with the literal classes and the slice
  match.
- (b) **Result independence.** Every order that A accepts gives the
  unique typing and elaboration of D. This follows from T2 and T3.
- (c) **Incompleteness.** A rejects a uniquely typable body exactly when,
  in its order, a **knowledge point** comes before the head it needs is
  known. The knowledge points are:
  - a receiver, field or `.name` (D6);
  - a defaulted receiver local (D4);
  - a forced closure (D5);
  - a chain end, or a `try` position (D8);
  - the head of `X` in rule 1 (D2);
  - the strict set (D3).

  The error is `cannot-infer-type` (`type-mismatch` for strictness). It
  is **never a different meaning**, by T2 and T3.

T4 does not claim that text order never affects acceptance. It does, by
design. 8.2's last sentence should say (b) and (c) (DT5).

**T5. Check once: substitution.** Suppose a generic body `b`, with
parameters `ā : B̄`, checks in D with elaboration `e`. Let σ be ground and
satisfy `B̄` at the instantiating site: conformance, `Plain`, `Storable`,
and the second-class rules of D10. Then:

- (i) `e[σ]` is well typed;
- (ii) the instance's elaboration *is* `e[σ]`. Decisions stay the
  definition's. Operators and constraint methods are dictionary nodes,
  resolved to σ's, which is 8.5's instance meaning;
- (iii) every literal of type `a` fits `σ(a)`.

The exceptions are errors only: lane counts outside 2 to 64, and types
deeper than 64. **Not claimed:** that re-checking `b[σ]` gives `e[σ]`. It
differs exactly at sites decided on a rigid parameter. That is why bhopc
must replay the definition's decisions; OC14 and OC15 broke this.

**T6. Finite instantiation.** (Superseded: 8.4 is now instance-based per
module, and the walk terminates because the instances within its depth
and size limits are finitely many; see 8.4. The graph statement below is
kept as written.) If no growing edge lies on a cycle, the set
of instances reachable from non-generic code is finite, so
monomorphization terminates. The argument is Kennedy and Pierce's: type
size grows only along growing edges. Its premise is the **completeness
lemma**: every instance the monomorphizer creates is the image of an edge.
That covers calls, implied methods, `for`, indexing, destruction, `dyn`
conversions, constraint calls and derived methods.

**Proved or tested.**

| Theorem | Lean | Tested |
|---|---|---|
| T1 | yes (FT4) | by every run |
| T2, K1 | yes, for A on the fragment (FT5) | round trip (a), erasure (b) |
| T3, Lemmas C and U | yes (FT4) | round trip (a), Python D (c) |
| T4 | (a) yes (FT5); (b) corollary; (c) on paper | permutation (e), erasure (b) |
| T5 | yes (FT4) | instance-vs-definition (d) |
| T6 | graph lemma (FT6) | completeness for bhopc by instrumentation (e) |

## T.4 The Core-T calculus (sketch)

```text
types   τ ::= α | a | b | void | never | ?τ | τ ! τ | (τ, …) | N[τ, …] | [n]τ
            | []τ | []mut τ | &τ | &mut τ | ref τ | shared τ
            | dyn I[τ…] | ref dyn I[τ…] | shared dyn I[τ…]
            | fn(π τ, …) τ | ref fn(π τ, …) τ | shared fn(π τ, …) τ
α       inference variable with class κ ∈ {any, int, float};  a  rigid parameter
bounds  B ::= I[τ…] | Plain | Storable | Send | B + B;     modes π ::= brw | mut | move
sigs    fn f[a: B, …](π x: τ, …) τ      interface I[a…] { fn m(π self, …) τ; … }
exprs   e ::= x | c_int | c_float | null | f[τ̄?](e, …) | e.m(e, …) | e.f | e! | e?.ℓ…
            | e ?? e | try e | fail e | e catch e | fn(x[: τ], …) => e
            | N[τ̄?]{ f = e, … } | .V | .{ … } | .m(e…) | if (e) e else e | (e, …) | [n]τ?{ e, … }
stmts   s ::= let x[: τ] = e; | var x[: τ] = e; | p = e; | e; | return e;
```

**Judgments of D:**

```text
Δ ⊢site τ ⊨ B            conformance and kind predicates, at a site
τ ⇝c σ                   coercion: the 3.10 rules plus listed compositions
Δ; Γ ⊢ e ⇐ X ⇝ e'        check against expected type X (X may be ⊥)
Δ; Γ ⊢ e ⇒ τ ⇝ e'        synthesize
Δ; Γ ⊢ s ⊣ Γ' ⇝ s'
```

A derivation fixes one ground θ for the whole body. The rules are
syntax-directed. The type-directed ones:

- **Check:** `e ⇒ τ`, and then either `τ = X`, or `τ ⇝c X`, which
  elaborates to `coerce(e')`.
- **Generic call:**
  - the equation `eq₁(X, R)` is a function: none, `R = X`, or
    `R = peel(X)`;
  - `F` is the set of parameters fixed by explicit arguments or by `eq₁`;
  - an argument whose parameter type mentions a parameter outside `F` is
    **strict**: its type must equal `θ(param)`, or match it as a slice;
  - the other arguments coerce.
- **Rule 4:** `θ(a_j)` is read from the unique method visible at the site.
- **Literal:** the literal's class must admit `θ(α)`, and its value must
  fit (2.7).
- **Closure:** checked against `θ(X)`.
- **`try`:** a 9.3 position whose ground type is `U ! E`, and whose
  expected type is not a union, elaborates to `unwrap(e')`. Its error
  type must equal the enclosing function's error type.
- **Chain:** `chain(e₀, x.e₁, flat)`, where `flat` is decided on ground
  types (DT2).
- **`??`:** `b` is checked against `T` (DT3).

A body is **accepted** when, after defaulting, it has exactly one ground
typing. Two or more is `cannot-infer-type`.

**Algorithm A**, bhopc's checker made explicit:

1. Walk the body in text order with a growing θ. Solve equations at once,
   by union-find with literal classes, in the 8.2 orders.
2. Keep a **deferred queue**. Each item is tagged with the variables it
   waits on, and runs as soon as they are known, or at the end of the
   body in queue order. The items:
   - closures waiting for their parameter types (they may run mid-body
     and feed θ);
   - checks that need final types;
   - rule-4 improvements;
   - error conversions.
3. At each **knowledge point**, apply K1: if the head is still unknown,
   report an error. Never guess.
4. Finish: rule 4 to a fixed point, default, zonk, report open variables
   as `cannot-infer-type`, check bounds, and emit the elaboration.

Each closure runs once, and rule 4 only binds variables. So step 2
terminates, and that is part of T2.

**Core-T-E** is Core-T-S with:

- every binder typed;
- explicit type arguments;
- these nodes: `coerce_k(e)`, `unwrap_conv(e)` (with the 9.3 location, the
  last token), `chain(e, x.e', flat)`, `coalesce(e, e', form)`,
  `const(v : τ)`, and `dictop[a](op)` for an operator or constraint
  method on a rigid `a`.

Core-O's Core-S reads Core-T-E (Part II, 4.1). It desugars the unwrap,
chain and coalesce nodes into `match` and `return`.

## T.5 Empirical side (stage 2 for Core-T), cheap and early

**One small bhopc request: `bhopc check --dump-types=json`.** It prints
one JSON line per node of each checked body, definitions and instances
included, keyed by source span. Each line holds:

- the final type and the coercion;
- the resolution: method, variant or explicit `Error.from`;
- the type arguments of generic uses;
- the unwrap layers, with the conversion of each;
- the flatten flag and the `??` form;
- the defaulted literal types;
- the closure kind;
- for an instance, its arguments.

The data already exists in `CheckedBody` (DESIGN 4.1, 4.7), so this is
about a day of implementer time. The same request adds a debug assertion
that every enqueued instance has an edge in the instantiation graph (for
T6; moot now that 8.4 has no graph).

**(a) Annotation round trip.** `tools/formal/annotate.py` writes the
inferred information back into the source:

- binding types;
- explicit type arguments (`f[τ…]`, `List[τ].new()`);
- closure parameter and result types;
- a typed binding for each defaulted constant.

Nested optionals are written `? ?T`. Then `bhopc check` must give the same
dump, modulo spans. Tests with expected output must also build and run
identically.

The corpus is every conformance test bhopc accepts (2017 files), the
`tests/oracle/` programs, and later Core-O's generated programs. Types
that cannot be named at the site are skipped and counted. A run is mostly
check-only and takes minutes. Today it finds GT1 by construction.

**(b) Annotation erasure.** Start from generated, fully annotated
programs, whose typing is known. Erase all annotations, each one singly,
and random subsets. bhopc must then either give the same dump, or reject
with `cannot-infer-type` (or `type-mismatch` at a strict argument) at a
knowledge point. It must never accept with a different dump. This tests T2
and T4 (c) directly. GT2 and GT3 come out of it.

**(c) Python reference inferencer** (`formal/oracle/infer.py`). It has two
parts: D, as a checker of annotated programs that computes the
elaboration from `dec`; and A, as an inferencer. They are used three ways:

- against bhopc: the same dump, or the same class of verdict;
- against each other: A's result must be D's typing (T2);
- searching D for a second typing over the literal and choice sites,
  within bounds (T3).

It reads the conformance tests of 02, 03.10, 05, 08 and 09 that fall in
the fragment, whose verdicts were written by other authors.

**(d) Instance against definition.** For every generic in the corpora, the
dump's decisions for the definition and for each instance must agree at
every site (T5 ii). Python D also re-checks each `b[σ]` and lists the sites
where it differs from `e[σ]`. They must be exactly the rigid-parameter
sites. bhopc's "instance-only error, reported as not implemented"
(DESIGN 4.9) counts as a failure of T5 (i).

**(e) Permutation.** The generator knows which statements depend on
which. Permuting independent statements must give the same dump, or a
rejection at a knowledge point (T4 b, c).

The runner is `tests/oracle/infer_diff.py`, with the other oracles' flags.
Python and bhopc run under `ulimit -v 4000000`.

## T.6 Lean for Core-T

The files live under `formal/lean/BunnyHopper/T/`:

- `Types` (with substitution);
- `Coerce` (Lemma C);
- `Decl` (D, `dec`, and conformance as a parameter);
- `Elab` (Core-T-E, T1);
- `Coherence` (T3);
- `Subst` (T5);
- `Algo` (A, K1, T2, T4 a);
- `Finite` (T6).

**The fragment** contains every deviation:

- primitives, `?`, `!`, tuples, one generic named type, `List`, slices,
  `dyn I`, `ref`, `fn` and `ref fn`;
- two-method interfaces, and `Plain` and `Storable`;
- `try`, chains, `??`, explicit wrappers and `Error`;
- closures, literal classes, and rule 4.

Conformance is a decidable relation indexed by site, with the axiom "at
most one visible method per name". Types are first-order terms. Generic
declarations are top-level schemes. Locals have unique names. So there are
no binders to manage. Coherence is syntactic, so no logical relation is
needed.

Estimated size: 4 to 7 kLoC, against about 15 kLoC for Core-O's L1 to L3.

## T.7 Where Core-T meets Core-O

- **Shared kinds.** `Kinds.lean` and `kinds.py` define the kind `κ(τ)`
  once. Core-T uses it to decide the bounds and the type-argument rules of
  D10. Core-O uses it for copies, moves and borrows. Modes `π` are part of
  Core-T's function types, and Core-O uses them unchanged.
- **The bridge lemma.** If `a : B` and σ satisfies `B`, then `κ(σ(a))`
  refines what `B` promises: move-only unless `Plain`, possibly
  second-class unless `Storable`. It is proved once, in FT4. Core-G (F9)
  uses it for the 7.5 exclusions.
- **The contract.** O1 and O2 take a Core-T-E program as input: explicitly
  typed, with explicit coercions and elaboration nodes. It is
  monomorphized for F0 to F8, and has rigid parameters for F9. Core-O
  re-infers nothing. The end-to-end claim composes:
  - a body bhopc accepts has one elaboration (T3);
  - A computes it (T2);
  - it is safe (O1).

  Core-O's generators emit fully annotated programs. Erasing those
  annotations is test (b).

---

# Part II. Core-O: ownership, call exclusivity and lexical lifetimes

Revision 3 updates Core-O to the current chapter 7 memory model. The earlier
`ref` objects, runtime read/mut/hold marks, cycle collector, NLL forgetting
and `@borrows`/`@carries` loan clauses were removed from the language and
replaced by **lexical scoped references and reference-bearing structs (7.10)**
plus immutable `shared T` and owned `Box[T]`. Core-O's theorems remain O1 to
O3, and its input is Core-T-E (T.7). Types, coercions, type arguments and the
`try`, chain and `??` decisions are given, not inferred.


## 1. Goal and theorem statements

### 1.1 Why

Chapter 7 combines three static mechanisms:

1. **Flow-sensitive moves and reverse-declaration-order drops** (7.1, 7.2, 7.8);
2. **Call-scoped exclusivity / non-overlapping arguments** (7.3);
3. **Lexical scoped references (`&T`, `&mut T`), scoped structs, and
   scoped-returning functions/methods** governed by **declaration-order
   outlives** (7.10).

Because all three invariants are purely static and lexical—with no runtime
borrow marks, no cycle collector, no lifetime parameters, no variance, and no
non-lexical lifetimes—the core calculus is small enough to prove directly in
Lean 4 (O1, O2) while validating `bhopc` differentially against the spec (O3).
Lean stays strictly a proof of the specification's core calculus, never a
compiler implementation.

### 1.2 The calculus

**Core-O** is a small language with these parts:

- a surface-shaped layer, **Core-S**, which is a syntactic subset of
  BunnyHopper;
- a kernel layer, **Core-K**, written in ANF with explicit places,
  temporaries, lexical blocks, and `storage_dead` / `destroy`;
- an elaboration **Core-S ⇝ Core-K**;
- a static judgment on Core-K (with Core-S accepted iff its elaboration is
  accepted);
- a small-step dynamic semantics of **Core-K** over a stack-ordered frame
  store and heap buffers (`Box`, `List`, immutable `shared`).

### 1.3 Theorems

**Theorem O1 (type safety with defined panics).** Let `P` be a Core-S
program, `⊢ P ok`, and `P ⇝ K` its elaboration into Core-K. Every
configuration reachable from `init(K)` is one of these:

1. *final*: `main` returned, with the output and exit status produced so
   far;
2. *a defined panic* `panic(k, loc)`, with `k` drawn from the panic table
   of `docs/diagnostics.md`. The subset the core can produce is
   `unwrap-null`, `index-out-of-bounds`, `integer-overflow`,
   `division-by-zero`, `explicit`, and `stack-overflow`;
3. *able to step*.

So no well-typed program gets *stuck*. Stuck states are exactly the
undefined behaviours: reading an uninitialized or moved slot; dereferencing
a dangling pointer into a dead frame slot or a freed/reallocated buffer;
aliasing a live `&mut` pointer; writing through a read-only path; a value of
the wrong shape; and freeing or dropping twice. Divergence is allowed.

Corollaries, stated in the same development:

- **(1a) drop at most once.** Every value with a `drop` has it run at most
  once (7.8). It runs exactly once on every execution that ends normally.
- **(1b) declaration-order outlives.** At every reachable configuration,
  every live scoped reference `&T` / `&mut T` (standalone or inside a scoped
  struct/composite) points to a live place declared strictly earlier on the
  frame stack (or in immutable module storage), and no live `&mut` reference
  overlaps any other live read or write access.

**Theorem O2 (checker soundness; Lean only).** The algorithmic checker
accepts `P` only if a declarative derivation of `⊢ P ok` exists.

**Property O3 (bhopc agrees with the core).** Tested, not proved.
For every Core-S program `P`, printed as BunnyHopper text `⟦P⟧`:

- `bhopc check ⟦P⟧` exits 0 iff the reference checker accepts `P`. When
  both reject, the first diagnostic slug of each is in the same class.
- If both accept, then `bhopc build ⟦P⟧` and the run give the same stdout,
  stderr, exit status, panic kind and panic line as the reference
  interpreter on `K`.
- A program bhopc builds never shows undefined behaviour under
  `--sanitize`.

Properties O1 and O3 are separate on purpose. Property O1 proves the
*specification* and does not involve bhopc. Property O3 tests *bhopc against
the specification*.

---

## 2. Core scope

### 2.1 In

| Construct | Core form | Spec sections modelled |
|---|---|---|
| Places and paths | `x`, `p.f`, `p.i`, `p!`, `p[*]` (whole-owner element projection), `*p` (deref of `&T`, `&mut T`, or `Box[T]`), `p.data` (buffer a `List` owns) | 7.3, 7.10 |
| Kinds | `Plain`, `Owned`, `Scoped` (transitive over structs, tuples, enums, arrays, optionals, error unions), `ParamOnly` (slices, `fn`, `do`, `dyn I`) | 3.1, 3.6, 7.10 |
| Parameter modes | `brw` (read), `mut`, `move`; `self` / `mut self` / `move self`; a `self` receiver on a scoped-returning method desugars to `&Self` / `&mut Self` | 4.2, 4.3, 7.3, 7.10 |
| Moves and copies | copy of `Plain` values, moves of `Owned` ones, flow-sensitive `moved` state | 7.1, 7.2 |
| `take`, `replace`, `swap` | intrinsics on any non-scoped mutable place (rejected on scoped places) | 7.2, 7.10 |
| Call-scoped exclusivity | non-overlapping `mut` / read arguments at a call; read-only vs mutable access | 7.3 |
| Lexical scoped references | `&p`, `&mut p`, reborrows `&*r` / `&mut *r`, whole-owner index/unwrap borrows `&xs[i]` / `&opt!`, scoped slice borrows `&xs[a..b]` / `&mut xs[a..b]` | 7.10 |
| Scoped structs & returns | reference-bearing structs initialized at declaration, no whole-value or ref-field reassignment, no heap/outer escape, downward flow, conservative input provenance on scoped returns | 7.10 |
| Restricted contexts | no lexical loan inside `defer`/`errdefer`, blocks with `defer`, `shared fn`, task `scope`, collection loops, or pattern arms | 7.10 |
| `if let` scoped bindings | `if let (v = m.get_mut(k)) { ... }` in statement position, desugared to a nested lexical block whose loan ends at block exit | 6.4, 7.10 |
| Heap owners & immutable sharing | `List[T]` (`new`, `push`, `pop`, `len`, indexing, `clear`), `Box[T]` (`new`, `*b`, `into_inner`), `shared T` (deeply immutable refcounted handle) | 3.4, 3.5, 5.7 |
| Optionals, structs, tuples, enums | `?T`, `null`, `p!`, `??`, `if let`, `match` | 3.3, 5.5, 6.6 |
| Closures & blocks | `fn` (stack-scoped borrow of captures), `do` (non-escaping block parameter), `shared fn` (storable, no scoped captures/returns) | 3.7, 5.11, 7.10 |
| `drop` | user `drop(mut self)` on non-scoped structs/enums; reverse declaration order | 7.8, 7.10 |
| Control flow | nested blocks, `if`, `loop`/`break`/`continue`, `return`, `defer` (desugared per exit), `panic` | 6.1–6.8 |

### 2.2 Out, for now

- **Tasks, `Mutex`, `Channel`, `Atomic`, `Send` / `Sync`** (ch. 11).
- **Kernels and `parallel for`** (ch. 12).
- **C and `unsafe`, raw pointers, `cstr`, unions** (ch. 13). The theorem is
  about safe code.
- **Contracts and `pure`** (ch. 14).
- **Error unions, `try`, `catch`, `fail`, `errdefer`** (desugar to `Result`,
  `match`, and early `return`).
- **Formatting, argument packs, modules, visibility, decorators.**
- **SIMD vectors, matrices, N-dimensional views beyond rank-1 slices.**

### 2.3 Generics: monomorphic first, then Core-G

Core-O starts monomorphic (progress and preservation over a stack-ordered
store). Core-G then adds generic type parameters with kind bounds (`Plain`,
`scoped`, `Storable`) and proves the ownership substitution lemma, assuming
Core-T's Theorem T5 and the kind bridge of T.7.

---

## 3. The calculus

### 3.1 Syntax

Core-S is a subset of BunnyHopper's grammar (Appendix A): the constructs of 2.1
written as BunnyHopper. Core-K is the language that is judged and run:

```text
types     τ ::= i64 | bool | void | S | E | (τ, …) | ?τ | [n]τ
              | List[τ] | Box[τ] | shared τ
              | &τ | &mut τ | []τ | []mut τ
              | fn(π τ, …) τ | shared fn(π τ, …) τ
modes     π ::= brw | mut | move
places    p ::= x | p.f | p.i | p! | p[*] | *p
loan kind k ::= shr | mut
operands  o ::= copy p | move p | &k p | slice k p (o, o) | c | null
rvalues   r ::= o | some o | (o, …) | S{ f = o, … } | E.v{ … } | o ⊕ o
              | box o | share o | closure⟨fn | shared fn⟩ f [x₁ ↦ k₁, …]
stmts     s ::= let x: τ = r | p := r | x := call f(a₁, …, aₙ)
              | x := callv o(a₁, …) | intrinsic(push | pop | len | at | at_mut | clear | take | replace | swap)
              | if o { b } else { b } | match p { arms } | loop ℓ { b }
              | break ℓ | continue ℓ | return o | panic k | print o
              | block β { b } | storage_dead x | destroy x
args      a ::= o | place(π, p)
```

Every temporary is a named local with a unique name, introduced by `let` in
left-to-right ANF order. A `self` / `mut self` method returning a scoped type
elaborates directly to a function whose first parameter is `&Self` /
`&mut Self` (preserving the receiver's address even for `Plain` structs).

### 3.2 Static judgments

```text
kinding        ⊢ τ : κ                 κ ∈ {Plain, Owned, Scoped, ParamOnly}
places         Γ ⊢ p : τ ▹ root(x)     owning local/param root x
statements     Σ; Λ; Γ ⊢ s ⊣ Γ'; Λ'    flow-sensitive moves + lexical loan stack Λ
blocks         Σ; Λ; Γ ⊢ b ⊣ Γ'        pops loans created in b at block exit
functions      Σ ⊢ fn f(…) τ { b } ok
programs       ⊢ P ok
```

- **Γ** maps each in-scope local `x` to `(τ, mut?, depth, ι)` where `depth`
  is `x`'s lexical block depth (fixing declaration order) and
  `ι ∈ {init, moved}`.
- **Λ** is the stack of active **lexical loans** `ℓ = (x, k, depth)`:
  `x` is the borrowed root local/parameter, `k ∈ {shr, mut}`, and `depth`
  is the block depth at which the loan ends. Loans are pushed on `&x` /
  `&mut x` / scoped-returning calls and popped strictly at `block` exit—no
  NLL forgetting is needed.
- **Conflict.** `conflict(Λ, x, act)` holds when any `(x, k, _) ∈ Λ` is
  incompatible with `act` (`read` conflicts with `mut`; `write`, `move`,
  `borrow-mut`, and `destroy` conflict with any loan).
- **Scoped-return provenance (7.10 rule 1).** In `return e` of a function
  returning a scoped type, every reference root in `e` must be a scoped
  parameter of the function (including a desugared `self` / `mut self`
  receiver) or immutable module storage—never a local, `move` parameter, or
  non-scoped non-receiver parameter.
- **Conservative call loans (7.10 rule 3).** A call returning a scoped type
  must directly initialize a local binding, an `if let` statement scrutinee
  (desugared to a nested block), or `return`, outside restricted contexts.
  Every `&T` / `&mut T` argument (including `self` / `mut self`) must name a
  place (no temporaries) and pushes `(root, k, current_depth)` onto `Λ`.

### 3.3 Run-time configurations

```text
C   = ⟨ F, H, out ⟩
F   = frames: [ (fn, slots: x ↦ (depth, v | ⊥), continuation, open blocks) ]
H   = boxes/buffers  d ↦ { live, [v] }   and   shared  a ↦ { rc, τ, val }
v   ::= n | b | () | (v,…) | S{…} | E.v{…} | none | some v
      | list(d, len) | box(d) | shared(a)
      | ptr(loc) | slice(loc, lo, hi) | clo(f, env) | sclo(a)
loc ::= (frame_id, slot x, projections) | (buffer d, projections)
```

No runtime borrow marks and no cycle collector exist in Core-K. Destruction
runs in strict reverse declaration order at block exit (`storage_dead` /
`destroy`), freeing `Box` and `List` buffers and decrementing immutable
`shared` refcounts.

### 3.4 Where the hard cases are

1. **Declaration-order outlives across calls.** Showing that a returned
   scoped value only contains `ptr(loc)` whose `frame_id` / `slot` is
   strictly older than the caller's receiving binding—proved by combining
   rule 1 (callee provenance) with rule 3 (caller conservative loans on all
   scoped inputs).
2. **Reborrowing (`&mut *r`, `&*r`).** An exclusive reborrow suspends `r`
   until the inner block exits without invalidating `r`'s outer loan.
3. **Call-scoped exclusivity (7.3) interacting with `*r`.** Dereferencing
   `*r` produces a place rooted at `r`, so `f(mut *r, mut *r)` is rejected as
   `overlapping-arguments`.
4. **Destruction and `drop`.** Scoped types cannot define `drop`, and a
   `drop` on an owned value runs only when no lexical loan covers it, so
   `drop` cannot invalidate any live reference.
5. **Closures and `do` blocks.** `fn` closures borrow their captures like
   lexical loans; `shared fn` cannot capture or return scoped values.

---

## 4. Desugaring map and printing

### 4.1 Surface to core

| Surface (spec) | Core |
|---|---|
| nested calls, operators, composite literals (5.1) | ANF temporaries in left-to-right order |
| `p.m(args)` with `self` / `mut self` returning a scoped type (7.10) | `call T.m(&p, …)` / `call T.m(&mut p, …)` |
| `p.m(args)` with `self` / `mut self` returning a non-scoped type (4.3, 7.3) | `call T.m(place(brw/mut, p), …)` |
| `if let (v = m.get_mut(k)) { body }` (6.4, 7.10) | `block β { let tmp = call get_mut(&mut m, k); match tmp { some(v) => body, none => {} } }` |
| `&xs[i]` / `&mut xs[i]` / `&opt!` (7.10) | `&k xs[*]` / `&k opt!` (locks owning local `xs` / `opt` for the block) |
| `&xs[lo..hi]` / `&mut xs[lo..hi]` (7.10) | `slice k xs (lo, hi)` (locks `xs` for the block) |
| `a?.b.c(args)`, `a ?? b` (5.5) | `match` on optional |
| `T ! E`, `try`, `catch`, `fail` (ch. 9) | `enum Result_T_E { Ok{v}; Err{e}; }` plus `match` and `return` |
| `for (x in xs)` (6.5) | `loop` with index over `xs` (disallowing inner lexical loans) |
| `defer s` (6.8) | `s` copied to each exit of the block, interleaved with `destroy` in reverse order |
| `fn` / `shared fn` literals (5.11) | `closure⟨fn | shared fn⟩` with explicit capture list |
| generic code | monomorphized instances (until Core-G) |

### 4.2 Core to surface

Generated programs are Core-S trees, and Core-S is BunnyHopper, so printing is a
straight pretty-printer validated by `python3 tools/grammar/check.py`. A
fragment parser also lets the reference checker read in-fragment tests from
`tests/conformance/07-memory/` directly.

---

## 5. Stage 2: reference checker, interpreter and oracles

A small Python reference checker and small-step interpreter under
`formal/oracle/` (invoked by `tests/oracle/core_diff.py`) tests:

- **P1 (spec self-check):** generated well-typed and near-miss Core-S
  programs must never reach a stuck state in the interpreter.
- **P2 (differential against `bhopc`):** `bhopc check` agrees with the
  reference checker on accept/reject and diagnostic class; when both accept,
  `bhopc build` agrees with the interpreter on output, exit status, and
  panics.
- **P3 (`bhopc` memory safety):** every accepted program built with
  `--sanitize` runs cleanly under ASan/UBSan.

---

## 6. Stage 3: Lean 4 (spec proofs only)

Lean 4 is strictly a **proof-only** development of the specification's core
calculi—no parser, no codegen, no compiler runtime.

### 6.1 Layout

```text
formal/lean/
  lakefile.lean, lean-toolchain        -- pinned toolchain; Batteries only (no Mathlib)
  BunnyHopper/CoreT/                          -- Core-T: types, coercions, D, A, T1–T6
  BunnyHopper/CoreO/
    Syntax.lean                        -- Core-K syntax
    Types.lean                         -- kinds (Plain, Owned, Scoped, ParamOnly)
    Places.lean                        -- paths, root local, overlap
    Loans.lean                         -- lexical loan stack Λ, conflict
    Typing.lean                        -- declarative judgment (moves, 7.3, 7.10)
    Store.lean                         -- stack-ordered frames, Box/List buffers, shared
    Semantics.lean                     -- small-step relation, reverse-order destroy, panics
    Safety/Invariant.lean              -- store typing + declaration-order outlives + exclusivity
    Safety/Progress.lean               -- Progress (O1)
    Safety/Preservation.lean           -- Preservation (O1)
    Safety/Soundness.lean              -- Theorem O1 + corollaries (1a), (1b)
    Checker.lean                       -- algorithmic checker & Theorem O2
  BunnyHopper/Trace.lean                      -- rule name ↦ spec anchor
```

### 6.2 Proof structure (Core-O)

- **No binders / no substitution:** Core-K locals are unique IDs per body
  with explicit lexical block depths; functions are closed and global.
- **Declaration-order outlives invariant:** Every live `ptr(frame_id, slot, …)`
  in frame `f` at binding depth `d` satisfies `(frame_id, slot.depth) < (f, d)`
  in strict stack order, and `Λ` holds an active loan `(slot, k, depth')`
  covering every live pointer into the current frame.
- **Exclusivity invariant:** No two live `&mut` pointers overlap, and no live
  `&mut` pointer overlaps any other live pointer or active write/move/drop.
- **Progress & Preservation:** Every step preserves both invariants; `block`
  exit pops `Λ` entries at that depth and destroys locals of that block in
  reverse declaration order, which by declaration-order outlives cannot
  invalidate any surviving pointer in an outer block.

### 6.3 Staging (Core-O in Lean)

| Stage | Contents | Note |
|---|---|---|
| L1 | `Plain`, `Owned` (`Box`, `List`), `shared`, structs, tuples, optionals, flow-sensitive moves, 7.3 call exclusivity, reverse-order `drop` | foundation |
| L2 | §7.10 lexical scoped references (`&T`, `&mut T`), reborrows, scoped structs, scoped returns (including desugared `self`/`mut self` methods), `if let` blocks, whole-owner index/unwrap borrows | declaration-order outlives |
| L3 | `fn`, `do`, and `shared fn` closures | closure capture/escape rules |
| L4 | Core-G ownership substitution (assuming Core-T T5) + algorithmic checker (Theorem O2) | full Core-O |

---

## 7. Process

- **Trusted base review:** Because Lean's kernel checks every proof, review
  focuses on the definitions (`Typing.lean`, `Semantics.lean`) and theorem
  statements, kept traceable to `spec/` via `tools/formal/trace.py`.
- **Differential testing against `bhopc`:** `bhopc` stays in C11 and is
  checked against the proved spec via conformance tests, `roundtrip.py`, and
  the Python oracles (`O3`).
- **Drift control:** Changes to chapter 7 or 8.2/9.3 update `formal/` in the
  same commit; `tools/formal/trace.py` runs alongside `tools/grammar/check.py`.

---

# Shared

## 8. Milestones

Effort is in focused agent-weeks and is rough. Each milestone has an exit
criterion. **Core-T milestones (FT) come first.** The Core-O milestones (F)
follow unchanged, except F9, which now assumes T5.

| # | Milestone | Effort | Exit criterion |
|---|---|---|---|
| FT0 | `formal/core-t.md`: the T.4 calculus written out (syntax, D with the decision table, coercion function, A), the deviation inventory with citations, spec anchors on 2.7, 3.1, 3.10, 5.4, 5.5, 5.8, 5.11, 5.12, 8.2–8.4, 9.3, 9.5; gaps GT1 to GT8 filed as spec questions | 1–1.5 | owner review of core-t.md; `trace.py` passes on 8.2 and 9.3; owner decisions DT2 to DT4 taken |
| FT1 | bhopc `--dump-types=json` (implementer, about a day) plus the T6 instance-edge assertion; `tools/formal/annotate.py`; round-trip runner (T.5 a) over the conformance suite and oracle corpora | 1 | full run in under 15 minutes; every round-trip failure classified (K1, Lemma U, printer, nameability); GT1 reproduced as a failing case, and passing once DT2 lands |
| FT2 | Python D checker and A inferencer (`formal/oracle/infer.py`), generator of annotated programs, erasure and permutation oracles, `tests/oracle/infer_diff.py` (T.5 b, c, e) | 2–3 | agrees with every in-fragment conformance test of 02, 05, 08, 09; nightly erasure run; GT2 and GT3 reproduced |
| FT3 | instance-vs-definition differential (T.5 d) | 0.5–1 | zero decision differences between definitions and bhopc instances; the list of rigid-parameter sites where `D(b[σ])` differs is generated and matches T5's statement |
| FT4 | Lean: types, coercion function, D, Core-T-E, the kind bridge (T.7); T1, T3 (Lemmas C and U), T5 | 3–5 | no `sorry`; statements reviewed by the owner |
| FT5 | Lean: algorithm A with deferred items and knowledge points; T2 (K1) and T4 (a); T4 (c) on paper | 3–5 | no `sorry` for T2 and T4 (a); T4 (c) written in core-t.md |
| FT6 | Lean graph lemma for T6; bhopc instance-edge assertion run over corpora | 1–2 | lemma proved; assertion silent on all corpora and generated generics |
| F0 | `formal/core-o.md`: Core-O syntax, judgments and §7.1–7.3 / §7.8 / §7.10 rules written out on paper with spec citations | 1 | owner review; `trace.py` passes on chapter 7 |
| F1 | Lean Core-O L1: moves, reverse-order `drop`, `Box`/`List`/`shared`, 7.3 call exclusivity (O1) | 2–3 | progress & preservation with no `sorry` |
| F2 | Lean Core-O L2: §7.10 lexical scoped references, reborrows, scoped structs, scoped returns & `self`/`mut self` desugaring, `if let` blocks (O1 + 1b) | 2–4 | progress, preservation & declaration-order outlives with no `sorry` |
| F3 | Lean Core-O L3: `fn`, `do`, and `shared fn` closures | 1–2 | L3 proved with no `sorry` |
| F4 | Lean Core-O L4: Core-G ownership substitution (assuming Core-T T5) + algorithmic checker (Theorem O2) | 2–4 | Theorem O2 proved with no `sorry` |
| F5 | Python reference checker/interpreter & differential oracle `tests/oracle/core_diff.py` (P1, P2, P3) against `bhopc` | 2 | agrees with in-fragment `07-memory/` tests; clean under `--sanitize` |

**Ordering and overlap.** FT0 to FT3 (about 5 agent-weeks) deliver the
empirical results before any proof. FT4 and FT5 can overlap F0 to F3,
since they share only `Kinds.lean` (written in FT4 and reused by F5).
G1 and G2 (Appendix A) are confirmed memory-safety holes, and should still
be filed now, independent of the strand order (decision DO10).

**In parallel with compiler milestone 9 (full C interop).** None of FT0 to
FT6 touches chapter 13 or bhopc's C paths. FT1's bhopc change is one flag
in `main.c` plus a dump over `CheckedBody`. F0 to F4 do not touch chapter
13 either. Their fixes land in `borrow.c` and the mark pass, which
milestone 9 does not touch, apart from the "marks kept around C calls"
rule, which stays out of the core. Fixes for GT1 and GT2 land in
`check_expr.c` (`check_chain`, `try_unwrap`), and GT3's in the
argument-pass loop (`check_call`), away from milestone 9's files. The
Lean milestones are independent of the compiler entirely.

---

## 9. Open decisions for the owner

### Core-T

- **DT1. Strand order.** Recommendation: **Core-T first** (FT0 to FT3,
  then FT4 and FT5), as the owner proposed. It is cheaper, it is where
  the confirmed changes of meaning are, and Core-O's proofs need its
  output anyway.
- **DT2. "Stuck or decided" at every decision site** (fixes GT1 and GT2).
  Recommendation: **adopt it.** When the type that a decision reads is
  still an inference variable at that point, the program is
  `cannot-infer-type`. It is never decided as "not a union" or "not
  optional". For chains this changes 5.5's "as known at the chain … never
  flattened afterwards" (OC15) to "the last operation's type must be known
  at the chain". For `try` it adds the same rule to 9.3 for positions
  whose type is still open. Generic definitions keep their parametric
  rule. With DT2, T2 and T3 hold, and the annotation round trip becomes a
  real test. The alternative, deciding on final types after inference,
  is circular: the decision changes the types of later expressions.
- **DT3. Close the choice points of D** (GT5, GT6, GT8). Recommendation:
  - state that `b` in `a ?? b` is checked with expected type `T` (bhopc's
    behaviour);
  - list the compositions of 3.10 conversions as a closed set, and decide
    whether `ref T` to `?ref dyn I` is one;
  - state that strict arguments are decided before any argument, from
    explicit type arguments and the rule-1 equation only.
- **DT4. Conformance at a site** (GT4, GT7). Recommendation:
  - say that the conformance of an inferred or written instantiation is
    checked at the instantiating call, with that site's visibility;
  - say that a generic method never satisfies an interface method.
- **DT5. Replace 8.2's last sentence** by T4 (b) and (c): results never
  depend on order; acceptance may, only at the listed knowledge points,
  and then with `cannot-infer-type`. Recommendation: **yes**, after FT2
  has confirmed the list.
- **DT6. `--dump-types=json`** as an informative flag in
  `docs/test-contract.md`. Recommendation: **yes.** It is also useful for
  editor tooling later.

### Core-O (revision 1, renumbered)

- **DO1. Python or a Lean-executable oracle for stage 2?**
  Recommendation: **Python now**, plus a Lean-extracted algorithmic
  checker as a third differential once it exists (F8) (5.1). The same
  applies to Core-T (`infer.py`).
- **DO2. Generics in the first Core-O?** Recommendation: **no**. Core-O is
  monomorphic through F8. Revision 2 moves the type-level substitution
  lemma to Core-T (T5), so Core-G (F9) is smaller.
- **DO3. Lean toolchain: done.** Installed on 2026-10-27 at the owner's
  suggestion with `brew install elan-init` and `elan default stable`
  (Lean 4.35.0, Lake 5.0.0). Pin the version in `lean-toolchain` when
  `formal/lean/` is created. Lean fails under `ulimit -v` (it reserves
  address space up front), so cap Lean and Lake runs with
  `systemd-run --user --scope -p MemoryMax=8G` instead.
- **DO4. Mathlib?** Recommendation: **no**. Use Batteries only, with
  simple finite maps of our own. Mathlib's cache download and build
  memory are large on a shared 62 GB machine, and neither strand needs
  much mathematics. Core-T's unification proofs need only first-order
  terms.
- **DO5. Proof assistant.** Recommendation: **confirm Lean 4**. The proofs
  are syntactic: progress and preservation, and syntactic coherence. They
  need no Iris-style separation logic and no logical relations. Rocq
  with Iris would only pay off for RustBelt-style semantic proofs of
  `unsafe` libraries such as the prelude's `List`, which are out of scope.
- **DO6. Marks in the semantics.** Recommendation: **explicit mark
  instructions inserted by a specified elaboration** (3.7). The
  alternative, a semantics that consults static liveness at run time, is
  harder to state and to prove.
- **DO7. The collector in the model.** Recommendation: **yes, as a
  nondeterministic step, from F6.** G1 shows that leaving it out hides
  real holes.
- **DO8. `List` as a primitive.** Recommendation: **primitive with stated
  semantics**, trusted. Verifying the prelude's `unsafe` implementation
  is RustBelt territory and out of scope. Its contract (reallocation on
  `push`, destruction order) is written in `core.md`.
- **DO9. Normative status of `core.md` and `core-t.md`.** Recommendation:
  **informative until proved** (L2 for Core-O; FT4 for Core-T), then
  revisit.
- **DO10. Gaps G1 and G2 (confirmed memory-safety holes).**
  Recommendation: file them now through the normal spec, test and
  implementation workflow, independent of this plan. G3 to G5 are
  spec-text fixes.
- **DO11. Location.** Recommendation: **`formal/` at the repository
  root**, with the runners in `tests/oracle/`.

---

## 10. Risks

### Core-T

- **The declarative system is not clean.** Some decisions feed equations
  back into θ (`??`, rule 1, unwraps that change a binding's type). If two
  outcomes both give consistent equations, D has two typings, and "at
  most one typing" is false as stated.
  - *Mitigation:* that is a finding, not a failure. Lemma U names each
    such feedback site, and DT3 closes it with a rule. The bounded search
    in `infer.py` finds them before the proof does.
- **Annotation round trip is limited by what is writable.** Private types
  of other modules, payload types and closure types may not be nameable at
  the site, and nested optionals need `? ?T`.
  - *Mitigation:* count the skips. Erasure (b) starts from generated
    programs where everything is nameable.
- **Fixing GT1 and GT2 breaks existing tests.** Some conformance tests
  (OC15's) encode "never flattened afterwards".
  - *Mitigation:* those tests change only through a spec change (DT2), as
    AGENTS.md requires. The change turns a meaning into an error, so no
    accepted program changes behaviour silently.
- **Conformance as a Lean parameter hides visibility bugs.** GT4 is a
  visibility bug.
  - *Mitigation:* the parameter's axiom ("at most one visible method per
    name per site") is tested on bhopc through the dump of method
    resolutions, by checking the same instantiation from two modules.
- **Effort.** Coherence proofs with deferred closures (T2's termination
  and K1) may take longer than the estimate.
  - *Fallback:* prove T1, T3 and T5 (FT4) and leave T2 tested. The
    empirical side (FT1 to FT3) is useful on its own.

### Core-O (revision 1)

- **Correlated misreadings.** The model and bhopc are both written by
  agents reading the same prose, so they can share a misreading.
  - *Mitigations:* P1 does not involve bhopc; the conformance suite (by
    other authors) checks the model; independent agents; Lean proofs
    catch rules that are wrong rather than misread.
- **The trusted base is wrong.** The Lean definitions may not say what
  the spec says, and then the proofs prove the wrong thing.
  - *Mitigations:* owner review of `Typing.lean`, `Semantics.lean` and
    Core-T's `Decl.lean`; the Python against Lean differential (F8);
    traceability anchors.
- **Proof effort grows.** Marks, drops and the collector together may
  take far longer than estimated.
  - *Mitigation:* staging L1 to L4. Each stage is a useful result on its
    own, and the oracle work (F0 to F4) delivers value before any proof
    completes.
- **Declarative liveness is awkward** (`T-Forget` plus mark pops).
  - *Fallback:* prove safety of the algorithmic system directly, and
    drop Theorem O2.
- **Generator bias.** Random programs find shallow combinations.
  - *Mitigations:* hand-weighted menus aimed at 3.6; near-miss mutation;
    exhaustive small sizes; seeding the generator from conformance
    tests.
- **Spec churn in chapters 7, 8 and 9** while the models are being
  written.
  - *Mitigations:* traceability hashes make drift visible at once; the
    models start with the most stable parts (7.1 to 7.3; 8.2 rules 1 to
    3).
- **Cost on the shared machine.** Lean builds and many bhopc builds use
  memory.
  - *Mitigations:* `ulimit -v` for Python and bhopc, `systemd-run`
    MemoryMax scopes for Lean, `lake build -j` limits, nightly runs only,
    and the memwatch watchdog.
- **The fragment drifts from BunnyHopper syntax.** *Mitigation:* every
  printed program passes `tools/grammar/check.py`'s parser.
- **The core's scope hides holes outside it** (tasks, `shared`, C).
  - *Mitigations:* the out-of-scope list is explicit (2.2); each
    exclusion names the argument that covers it instead; widen later.
- **The strands disagree on kinds.** Core-T and Core-O could each encode
  `κ` slightly differently.
  - *Mitigation:* one `Kinds.lean`, one `kinds.py`, shared (T.7).

---


## Appendix A. Core-O: suspected gaps found while drafting revision 1

Probes were built with the current `bootstrap/build/bhopc` in a scratch
directory, outside the repository, under `ulimit -v 4000000`.

### G1. Mark omission ignores drops run by the cycle collector (confirmed: use after free)

**Spec.** 7.6 "Making and omitting marks" says:

> Code can reach managed objects only through its parameters and captured
> variables … So the compiler omits the mark when none of the following
> can reach a `ref` to the borrowed object's type.

7.9 says the collector runs "when a per-task threshold of tracked
decrements is reached, or when requested with `runtime.collect()`", and
phase 1 runs the `drop`s of garbage. Garbage may refer to *live* objects,
so a collector-run `drop` reaches objects through no parameter or capture
of the code that is running. DESIGN 5.10 omission (`stmt_needs`) counts
calls whose operand types reach the type, drops, freezes and stores that
release non-plain values. A call such as `runtime.collect()`, or a
threshold-triggered collector run at an unrelated release, is not counted.

**Program** (accepted by `bhopc check`; `bhopc build` runs it):

```text
import "std/runtime";
struct A { items: List[i64]; }
struct G { a: ref A; me: ?ref G; }
fn G.drop(mut self) { self.a.items = .new(); }      // frees the old buffer
fn mk(a: ref A) { let g = new(G{ a = a, me = null }); g.me = g; }   // a garbage cycle reaching a
fn total(s: []i64) i64 { var t: i64 = 0; for (x in s) { t += x; } return t; }
pub fn main() {
    let a = new(A{ items = .new() });
    for (i in 0..1000) { a.items.push(i as i64); }
    mk(a);
    {
        let s = a.items[..];          // access to a's field items; mark omitted
        runtime.collect();            // G.drop replaces a.items under s
        kprint("{} {}\n", s.len(), total(s));
    }
}
```

The output is `1000 246994841498806`; the expected sum is 499500. The
slice reads freed memory. Adding a call `noop(a)` after the collector run,
which forces the mark to be kept, makes the `drop` trap with
`exclusivity-violation`, as the spec intends.

**Fix direction.**

- Either: any point where the collector can run (any release of a
  tracked value, `runtime.collect()`) is code that reaches every type
  that a tracked type with a `drop` can reach;
- or: the collector defers phase 1 while marks were omitted, for
  example by only running at statement boundaries where the frame has
  no omitted live access.

The omission premise in 7.6 should name collector-run drops.

### G2. A call through a `ref fn` read from a field does not keep the closure alive (confirmed: use after free, segfault)

**Spec.** 7.6 "A call through a function value is an access whenever a
named call with the same sources would be, whatever the value is: … a
value taken from a field". That makes the *arguments* accesses. 7.6
"Keeping the object alive" retains the `ref`s on an access path. 7.8 says
passing a `ref` to a borrow parameter does not touch the count. No rule
retains the **callee** value, the `ref fn` environment object, for the
duration of the call. A `ref dyn` receiver is safe, because the receiver
is an access with keep-alive. The probe confirms this: a `ref dyn I`
field replaced inside its own method gives the right answer.

**Program** (accepted; built and run):

```text
struct H { cb: ref fn(ref H) i64; }
fn other(h: ref H) i64 { return 0; }
fn mk_cb() ref fn(ref H) i64 {
    let big = new(List[i64].new());
    for (i in 0..1000) { big.push(i as i64); }
    return fn(h) {
        h.cb = other;                         // releases the running closure's environment
        var junk = List[ref List[i64]].new();
        for (i in 0..200) { junk.push(new(List[i64].from([_]{ 7, 7, 7, 7, 7, 7, 7, 7 }))); }
        var t: i64 = 0;
        for (x in big) { t += x; }            // reads a capture of the freed environment
        return t;
    };
}
pub fn main() {
    let h = new(H{ cb = mk_cb() });
    let t = h.cb(h);
    kprint("{}\n", t);
}
```

This prints `56` instead of 499500. A variant that reuses the freed
memory more aggressively segfaults (exit 139). With `cb: ?ref fn …` and
`h.cb!(h)`, the hold on the optional traps correctly
(`exclusivity-violation`). Only the non-optional field is unprotected.

**Fix direction.** The callee of a call through a function value read
from a place that crosses a `ref`, or from any non-local place, is
retained (or held, as for `!`) until the call returns. Equivalently, a
`ref fn` callee is a receiver-like access. The spec should say so in 7.6
and 7.8.

### G3. The left place of an assignment during its right side is unspecified

**Spec.** The ordering text conflicts:

- 5.1: "In an assignment, the place on the left is evaluated first,
  including its index expressions and bounds checks, then the right
  side".
- 6.2: "The right side is evaluated first. Then the old value is moved
  out".

They can be reconciled (6.2 orders the right side before the move-out),
but the wording conflicts. More important: neither 7.3 nor 7.6 says that
the evaluated left place is *borrowed or reserved* while the right side
runs. The two-phase text covers only call receivers, arguments and
`if let`. Without such a rule, `h.l[0] = shrink(h)` (bounds checked,
then `shrink` clears `h.l` through an alias) writes out of bounds, and
`h.o!.v = clear(h)` writes into the payload of a `null`.

**bhopc already implements a reservation:**

| Program | bhopc |
|---|---|
| `xs[0] = xs.pop() ?? 0;` | rejected, `borrow-conflict` |
| `o!.v = clear(mut o);` | rejected, `borrow-conflict` |
| `h.l[0] = shrink(h);` | traps, `exclusivity-violation` |
| `h.l[0] += shrink(h);` | traps, `exclusivity-violation` |
| `h.o!.v = clear(h);` | traps, `exclusivity-violation` |
| `h.l[0] = h.l.len() as i32;` | allowed, prints 1 |

This is exactly a two-phase reservation that becomes a write at the
store. The spec should state it (7.3 two phases: "an assignment reserves
its left place when it is evaluated, and writes it after the right
side"; 7.6 likewise), and fix the 5.1 and 6.2 wording.

### G4. Plain borrowed arguments: 7.6's exception against generic sources, and 4.2's "indistinguishable"

- 7.6 exempts "a borrowed one of a plain type (7.3)" from argument
  accesses.
- 7.3 says such an argument is a value "unless the call's result may
  borrow from it (7.5)".
- 7.5 makes a borrowed parameter of an unconstrained type parameter a
  source "in every instantiation, even one with a plain type argument".

So for `fn first[T](x: T) &T`, is `first(h.child.n)` an access (marked,
keeping `h.child` alive)? bhopc appears to keep it alive (probe output
correct), but the text of 7.6 reads as if it were exempt. Suggested
wording for 7.6: "except a borrowed argument of a plain type that is not
a source of the call's result".

Separately, 4.2 still says "For plain types, borrow is indistinguishable
from pass-by-value. The compiler chooses whichever is faster". Through a
`ref`, passing by reference would let the callee observe writes made
through an alias, which 7.6 does not mark. 7.3 now fixes the meaning (a
value read when evaluated). 4.2 should say the same, so that the "faster"
choice cannot change behaviour.

### G5. Block exit: the end of accesses against deferred statements and destruction

7.6 says an access ends "at the latest, at the end of the innermost
block". 6.8 runs the block's deferred statements and destroys its locals
in one reverse order at exit. It is not said whether a deferred statement
that names a holder of an access made in the block is a use "after that
block" (`borrow-outlives-access`) or inside it. If it is inside it, the
access's mark must stay pushed until the defer has run. 7.2 lists
deferred statements among the *uses* for last-use moves, but 7.3's
liveness ("some path reaches a use") does not mention them explicitly.
Suggested fix: state that a block's deferred statements are inside the
block for 7.6, and are uses for 7.3 liveness at every exit.

### G6. Drift to watch, not a hole: generic bodies checked once

8.4 says move and borrow checks run once on the generic body. DESIGN 5.8
says bhopc checks instances, and reports instance-only errors as "not
implemented". A program that is valid by 8.4 but fails an instance check
(or the reverse) is a disagreement waiting to happen. Core-G (F9) is
where it would show.

---

## Appendix B. Core-T: suspected gaps found while drafting revision 2

The probes are in `scratchpad/formal/tprobes/`. They were checked and run
with a copy of the current `bootstrap/build/bhopc`, with `BHOPC_STD`,
`BHOPC_RUNTIME` and `TMPDIR` set and `ulimit -v 4000000` (`env.sh` there).
The order follows the inventory's risk. GT1 and GT2 are the order-dependence
and incoherence examples the owner asked for.

### GT1. Writing in the types inference found changes a chain's value (confirmed; spec-level, OC15)

**Spec.** 5.5: flattening "is decided on the type of the last operation as
it is known at the chain: when that type is still to be inferred from later
uses, the chain gives an optional of it, never flattened afterwards."
DESIGN 4.7 implements exactly this.

**Probe** `gt1_chain_round_trip.bhop`:

```text
struct H { k: i32; }
fn H.at[T: Plain](self, xs: []T) T { return xs[0]; }

fn inferred(h: ?H) {
    var xs = List.new();
    let c = h?.at(xs);                 // T open here: c is ?T, later ? ?i32
    let v: ?i32 = null;
    xs.push(v);                        // fixes T = ?i32
    kprint("inferred:  c == null is {}\n", c == null);
}
fn annotated(h: ?H) {                  // the same body, inferred types written in
    var xs: List[?i32] = List.new();
    let c: ? ?i32 = h?.at(xs);         // T known: chain is ?i32, then wrapped
    let v: ?i32 = null;
    xs.push(v);
    kprint("annotated: c == null is {}\n", c == null);
}
```

With `h = null`, this prints `inferred:  c == null is true` and
`annotated: c == null is false`. Both bodies are accepted, have the same
binding types, and behave differently. That breaks T3 under any
declarative reading that uses ground types, and it breaks the
annotation round trip (T.5 a) by construction.

**Fix direction** (DT2): stuck or decided. A chain whose last operation's
type is an unresolved inference variable at the chain is
`cannot-infer-type`, reported at the chain. The generic-definition rule
(`?T` for a rigid `T`) stays, since it is parametric and coherent.

### GT2. Moving the statement that fixes a type below a `try` changes the result (confirmed; bhopc, with a 9.3 gap)

**Spec.** 9.3 lists the positions whose error unions are unwrapped. It says
"an expected type that is a type parameter is not an error union either"
(`try idt(f(-1))` unwraps the argument). Its "decided … with types as they
are written there, before inference" sentence is about *generic
definitions*. Nothing says what happens in an ordinary body when a
position's type is an inference variable at the `try`. bhopc treats such a
position as "not a union" (DESIGN 4.7: unwrapping is decided "at the end of
`check_expr`" on the type as known then).

**Probe** `gt2_try_order.bhop` (the loop only makes the list non-empty at
run time):

```text
enum E: Format { Bad; }
fn f(n: i32) i32 ! E { if (n < 0) { fail .Bad; } return n; }
fn first[T: Plain](xs: []T) T { return xs[0]; }
fn pair[A](x: move A, y: i32) A { return x; }

fn known_first() i32 ! E {
    var xs = List.new();
    xs.push(f(-1));                         // T = i32 ! E before the try
    for (i in 0..2) {
        if (i == 1) { let a = try pair(first(xs), f(1)); _ = a; return 7; }
    }
    return 8;
}
fn known_later() i32 ! E {
    var xs = List.new();
    for (i in 0..2) {
        if (i == 1) { let a = try pair(first(xs), f(1)); _ = a; return 7; }   // T still open
        xs.push(f(-1));                     // T = i32 ! E, textually after
    }
    return 8;
}
```

Output: `known first: -100  known later: 7`. In `known_first`, `first(xs)`
is unwrapped (as 9.3 requires for an argument whose parameter type is a
type parameter), so its error propagates. In `known_later`, the same
expression with the same final types is not unwrapped: `A = i32 ! E`, the
error value is silently discarded, and the function succeeds.

A sibling, `gt2b_try_rejected.bhop` (`let a = try first(xs);` followed by
the push), is rejected with `try-without-error`, although its unique
ground typing unwraps the operand. That is incompleteness, which is
acceptable, but it comes with a misleading diagnostic.

**Fix direction** (DT2): in an ordinary body, a candidate position of a
`try` whose type is still an inference variable when the `try` is checked
is `cannot-infer-type` ("write the type"). 9.3 should say so next to the
generic-definition sentence. bhopc's `try_unwrap` reports it instead of
skipping.

### GT3. bhopc fixes a waiting closure's parameter to `void` (confirmed; bhopc)

**Spec.** 8.2 rule 2: a function literal "whose parameter types depend on a
type parameter not yet known waits until it is known". 8.2: every type must
be determined by the end of the body, otherwise `cannot-infer-type`.

**bhopc.** The argument loop (`check_call` in `check_expr.c`, "Other
arguments first, then function literals") checks the literal in its second
pass whether or not its parameter types are known. The parameter gets the
open variable, which is later fixed to `void`.

**Probe** `gt3_closure_void.bhop`:

```text
fn app[A: Plain, B](f: fn(A) B, a: A) B { return f(a); }
fn first[T: Plain](xs: []T) T { return xs[0]; }
fn guessed()  { var xs = List.new(); let n = app(fn(x) => x, first(xs)); _ = n; }
fn rejected() { var xs = List.new(); let n = app(fn(x) => x, first(xs)); xs.push(3); kprint("{}\n", n); }
```

`guessed` is **accepted**, with `xs: List[void]`, where the spec requires
`cannot-infer-type`. `rejected`, whose unique typing is
`A = B = T = i64`, is rejected with `type-mismatch: expected void, found
integer constant`. A literal whose body calls a method on its parameter
gets "not implemented yet: a method call on a value whose type is not
inferred yet" instead.

This is the one probe where bhopc *chose a type* that nothing determined,
against 8.2's "never chooses". It needs the waiting queue of T.4 (A,
step 2), or at least `cannot-infer-type` at the literal.

### GT4. A private method satisfies a constraint from outside its module (confirmed; bhopc)

**Spec.** 8.3: "Only methods visible where conformance is checked count:
outside the type's module, that means its `pub` methods."

**Probe** `gt4_private_conformance/` (a program directory). Module `m`
declares `pub struct S: Eq { pub v: i32; }` with a **private**
hand-written `pure fn S.eq` (parity), and
`pub fn generic_eq[T: Eq](a: T, b: T) bool`. In `main`:

- `a == b` is `invalid-operand-type`;
- `a.eq(b)` is `not-public`;
- `m.generic_eq(a, b)` is **accepted** and prints `true` (1 and 3 compare
  equal by parity), so it calls the private method.

The risk is instance-dependent meaning. The instance `generic_eq[S]` is
legitimate when instantiated inside `m` and illegitimate from `main`, but
there is only one instance. Lean models conformance as a site-indexed
parameter (T.6). This probe shows bhopc does not index by site.

**Fix direction** (DT4): the spec should say *where* the conformance of an
inferred instantiation is checked: at the instantiating call, with that
site's visibility. bhopc's `satisfies` should take the call site's file.

### GT5. The expected type of `b` in `a ?? b` is unstated, so a choice point is left to bhopc (spec gap)

5.5 allows `b: T` (result `T`) or `b: ?T` (result `?T`). It does not say
what expected type `b` is checked with. bhopc gives it `T` (DESIGN 4.7).
With a generic `b`, rule 1 then equates the result with `T`, so the `?T`
form is unreachable. `gt5_coalesce.bhop`: `o ?? first(xs)` with
`xs: List[?i32]` is rejected (`expected []i32, found List[?i32]`). A
declarative D without a stated expected type has **two** typings here when
`xs` is otherwise unconstrained, which is a Lemma U failure. Fix (DT3):
state `T` as the expected type, and that the `?T` form applies only to a
`b` whose type is `?T` without it.

### GT6. Composition of conversions is not a closed list (spec gap)

3.10 composes rule 5 then rule 1 for closures (`let o: ?ref fn() u8 =
one;`), and DESIGN 4.7 composes `T → ?T → ?T ! E`. 8.2 rule 1 promises that
when `X = ?ref dyn I` is peeled to `ref dyn I`, "the result converts to it
after the arguments have decided". For `new(c)` that is `ref C →
?ref dyn I`, rule 4 then rule 1, which 3.10 never states. bhopc rejects
both `let a: ?ref dyn Shape = rc;` and `= new(c)` (`gt6_compose.bhop`). The
effect is error-only, but Lemma C needs the coercion relation to be a
stated partial function. Fix (DT3): list the compositions.

### GT7. Rule 4 against a generic method (low; bhopc message shows a scope leak)

8.1 allows generic methods on concrete types, and 8.3 does not say whether
one can match a (non-generic) interface method. For `fn S.next[U](mut self)
?U` and `count[I: Iterator[T], T]`, bhopc reports `S does not satisfy
Iterator[U]` (`gt7_rule4_generic_method.bhop`). The method's own `U` was
unified into the caller's `T`. The result is an error, so no meaning
changes, but improvement must never bind to another declaration's rigid
parameter. Fix (DT4): a generic method satisfies no interface method.

### GT8. Which arguments are strict is decided before any argument (spec ambiguity)

8.2 rule 2 says "conversions apply after the match", and gives `pick(o, v)`
as an error "unless T is already fixed, as by an expected type or an
explicit `pick[?i32]`". bhopc decides strictness per parameter **before**
the arguments (`strict[]` in `check_call`), so `g2(v, v)` for `fn g2[T](b:
T, a: ?T)` is rejected although `b` fixes `T` (`gt8_strict.bhop`), and so
is `f2(v, v)` for `fn f2[T](a: ?T, b: T)`. This is order-free (good), and
error-only. The probe also shows why D must encode strictness: `h(o)` for
`fn h[T](a: ?T) ?T` and `o: ?i32` gives `T = i32`, while `T = ?i32` with a
wrap would also typecheck and returns a different value. Fix (DT3): state
bhopc's rule in 8.2.

### Checked and found consistent

- **Literal defaulting against waiting closures.** `app(fn(x) => x, 5)`
  with a later `let s: u8 = r;` gives `u8`, in either argument order.
  bhopc keeps the literal's class variable instead of defaulting at the
  call, which matches 2.7 and 8.2.
- **Receiver defaulting (2.7)** is order-dependent by design, and
  error-only in every probe tried: a later conflicting use is
  `type-mismatch`, and never a different typing. It belongs in T4 (c)'s
  list of knowledge points.
