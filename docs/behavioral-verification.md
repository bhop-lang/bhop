# Behavioral verification: proving properties of BunnyHopper code in Lean

**Status:** future direction building on the completed Lean 4 metatheory in
[`formal/lean/`](../formal/lean/README.md) (`Core-T` and `Core-O`).

## Goal

Allow BunnyHopper users (and coding agents) to prove functional correctness
properties of selected `.bhop` functions and standard-library components in
Lean 4, resting directly on BunnyHopper's proved type and ownership foundations
without writing separation-logic proofs for ordinary code.

Examples of intended user-level proofs:

- A data-structure implementation (such as `Deque[T]` or `Map[K, V]`) refines
  its abstract mathematical model (sequence, finite map) while preserving
  bounds and ownership invariants.
- A sorting or parsing routine returns an ordered permutation or valid AST,
  never trapping on checked arithmetic or out-of-bounds indexing.
- Application state transitions preserve domain invariants (e.g.,
  authorization, accounting, protocol state machines), composing with
  standard-library lemmas rather than reasoning about raw buffers.

Ordinary BunnyHopper code and selectively verified modules coexist; verification is
opt-in per function or module.

## What is already proved (and what it gives a user)

The proof-only Lean 4 formalization in [`formal/lean/`](../formal/lean/README.md)
establishes the language's core metatheory with zero `sorry` and zero external
dependencies (see [`docs/formal-core.md`](formal-core.md)):

- **Core-T ([`BunnyHopper/CoreT/`](../formal/lean/BunnyHopper/CoreT/)):** type soundness
  (`coreTE_sound`), unique closed implicit coercions (`coerce_unique`),
  algorithmic-vs-declarative checker equivalence (`algo_iff_decl`), kind
  refinement under substitution (`kind_subst_refines`), and check-once generic
  substitution (`check_once_subst`).
- **Core-O ([`BunnyHopper/CoreO/`](../formal/lean/BunnyHopper/CoreO/)):** end-to-end
  statement and block progress + preservation (`coreO_e2e_sound`), single-drop
  of `Box` (`drop_at_most_once`), declaration-order outlives
  (`decl_order_outlives`), call exclusivity, and no-escape/no-reassignment of
  scoped references (`&T` / `&mut T`).
- **Differential oracle ([`BunnyHopperOracle.lean`](../formal/lean/BunnyHopperOracle.lean),
  [`tools/formal/diff_oracle.py`](../tools/formal/diff_oracle.py)):** compiles
  the exact Lean-proved checkers and evaluators into `bhop_oracle` and tests
  them differentially against `bhopc check` and `bhopc build --sanitize`
  (ASan/UBSan).

### Why BunnyHopper fits pure functional proofs unusually well

Because safe BunnyHopper has **no interior mutability, no shared mutable aliasing,
explicit `mut`/`move` parameter modes, strictly scoped lexical references, and
`pure`/`hermetic` functions**, Core-O's aliasing guarantees mean an ordinary
BunnyHopper function `fn step(state: mut State, input: Input) Output` has a **direct
pure functional semantics** `State × Input → Result (State × Output)`
(where `Result` models checked traps and error unions). Unlike C or general
Rust with `RefCell`/`unsafe`, users do not need separation logic or prophecy
variables to reason about ordinary sequential BunnyHopper code.

## What is still missing

Core-T and Core-O prove language metatheory on small core calculi; they do not
yet support verifying arbitrary `.bhop` source files directly:

1. **No `.bhop` → Lean extraction yet:** today a user would have to manually
   transcribe `.bhop` code into Lean.
2. **Surface semantics & stdlib models:** fixed-width integer arithmetic with
   checked-overflow traps (`+`, `-`, `*`) vs. wrapping (`+%`, `-%`, `*%`),
   `while`/`for` loops, `match` on user enums, recursion/termination, and
   functional Lean specifications for `List`, `Deque`, `Map`, and `str`.
3. **Contract bridge:** connecting chapter 14 `pure`/`hermetic`/`requires`/
   `ensures` annotations to Lean theorem obligations.

## Planned architecture (3 steps)

Rather than re-implementing a BunnyHopper parser or compiler in Lean, user-program
verification will extract Lean definitions directly from `bhopc`'s typed,
ownership-checked **KIR** ([`bootstrap/src/kir.h`](../bootstrap/src/kir.h)) —
an [Aeneas](https://lean-lang.org/use-cases/aeneas/)-style pure functional
translation:

1. **`BunnyHopper.Verify` Lean prelude:** define BunnyHopper's fixed-width machine
   integers with `Except Trap` checked operations and wrapping operators,
   `Option`/`Result`, functional models of core containers (`List`, `Deque`,
   `Map`), and loop/invariant combinators.
2. **`bhopc emit-lean` (from checked KIR):** translate monomorphized,
   ownership-checked KIR functions (starting with `pure fn` over `struct`,
   `enum`, `if`, `match`, `mut` parameters threaded as state return values, and
   loops) into plain Lean `def`s.
3. **Contract obligations:** emit a Lean `theorem <fn>_spec` obligation for
   each `requires`/`ensures` contract on an extracted function so the user
   proves the contract in Lean against the emitted `def`.

## Trust boundary

`bhopc` (the C11 compiler) and `runtime/bhop_rt.c` remain outside Lean's
trusted kernel and are validated by the conformance test suite, ASan/UBSan/TSan
runs, and the Lean-executed differential oracle (`diff_oracle.py`). This is the
same source-level trust model used by Aeneas, Dafny, and Verus. Concurrency
(`scope`/`spawn`/`select`, `std/sync` SPSC rings), FFI (`extern fn`), and
floating-point operations are outside the initial sequential verification
fragment and will require explicit contracts when added.
