# BunnyHopper Formal Core (Lean 4)

Proof-only Lean 4 formalization of BunnyHopper's specification core calculi
(`docs/formal-core.md`, Revision 3). No parser, codegen, or compiler
implementation lives here; `bhopc` is validated differentially against the
specification.

## Building & auditing axioms

```sh
cd formal/lean
lake build
```

## Disjoint-chunk parallel loops

`BunnyHopper/Parallel.lean` models the mutable chunk bindings in spec §11.6.
`preflight_ok` checks agreement of chunk counts across all bindings.
`dispatch_bounds` bounds the count and element endpoints by the input length
or its machine limit. `covers` assigns each element to its quotient-indexed
chunk. `chunks_disjoint`, `outputs_disjoint`, and `capture_disjoint` prove
byte separation within a target and across already-disjoint targets or reads,
using allocation identity and the base offset of each view.

The main permission theorem, `parallel_no_mutable_alias`, takes the ordinary
loop-entry exclusivity rule as its premise. Distinct output bindings are
disjoint and each is disjoint from every shared capture. For any writable
byte, the theorem identifies a unique (binding position, chunk index) and
excludes every captured read of that byte. Shared reads may alias one another.
This is a permission-splitting rule: the controller lends its output views
for the duration of the loop, and dispatch issues each logical grant once.

The formulas follow `lower_parallel` in `bootstrap/src/lower.c`. The model
assumes valid input views, accurate capture and target regions, and workers
that access only their permitted storage. Lowering correctness, structural
`Send`, and publication at join remain separate obligations. The existing
differential oracle covers Core-T and Core-O. Run the compiler fixtures for
this rule with `python3 tests/run.py tests/conformance/11-concurrency/parallel-*.bhop`
from the repository root (the shell expands the pattern).

## Differential oracle against `bhopc`

`bhop_oracle` compiles the **exact Lean-proved** executable checkers and
evaluators (`BunnyHopper.CoreO.checkBlock` / `evalBlock`, `BunnyHopper.CoreT.checkExpr`,
`BunnyHopper.KernelTile.transferFitsU64` / `transferFitsSplit32`, and
`BunnyHopper.KernelUniform.checkProg`) into a native binary
(`formal/lean/.lake/build/bin/bhop_oracle`).

Run the Core-O / Core-T differential suite (targeted adversarial tests +
seeded random fuzzer + ASan/UBSan runtime verification) against `bhopc` with:

```sh
python3 tools/formal/diff_oracle.py --fuzz 200 --sanitize-limit 25
```

Run the Kernel Tile Bounds & Uniformity differential suite (targeted edge
cases + seeded random fuzzers against `bhopc` C/native execution and
`bhopc check --diagnostics=json`) with:

```sh
python3 tools/formal/diff_kernel_oracle.py --tile-fuzz 100 --uniform-fuzz 100
```

Every `SOUNDNESS_BUG` (Lean rejects/traps, `bhopc` accepts/succeeds),
`STUCK_BUG`, `SANITIZER_BUG`, or `VALUE_MISMATCH` fails with exit code 1.

Verify zero `sorry` / non-standard axioms:

```sh
lake env lean --stdin <<'EOF'
import BunnyHopper
#print axioms BunnyHopper.Parallel.parallel_no_mutable_alias
#print axioms BunnyHopper.Parallel.dispatch_bounds
#print axioms BunnyHopper.Parallel.covers
#print axioms BunnyHopper.Parallel.chunks_disjoint
#print axioms BunnyHopper.Parallel.outputs_disjoint
#print axioms BunnyHopper.Parallel.capture_disjoint
#print axioms BunnyHopper.KernelTile.rectangleFits
#print axioms BunnyHopper.KernelTile.transferFitsU64_iff_pointwise
#print axioms BunnyHopper.KernelTile.transferFitsSplit32_eq
#print axioms BunnyHopper.KernelUniform.checkExpr_sg_sound
#print axioms BunnyHopper.KernelUniform.checkExpr_wg_sound
#print axioms BunnyHopper.KernelUniform.checkProg_trace_sound
#print axioms BunnyHopper.CoreT.Ty.kind_subst_refines
#print axioms BunnyHopper.CoreT.coerce_unique
#print axioms BunnyHopper.CoreT.coreTE_sound
#print axioms BunnyHopper.CoreT.decl_coherence
#print axioms BunnyHopper.CoreT.algo_iff_decl
#print axioms BunnyHopper.CoreT.check_once_subst
#print axioms BunnyHopper.CoreO.coreO_algo_sound
#print axioms BunnyHopper.CoreO.evalRVal_progress
#print axioms BunnyHopper.CoreO.decl_order_outlives
#print axioms BunnyHopper.CoreO.loan_prevents_move
#print axioms BunnyHopper.CoreO.loan_prevents_assign
#print axioms BunnyHopper.CoreO.scoped_no_reassign
#print axioms BunnyHopper.CoreO.scoped_no_heap
#print axioms BunnyHopper.CoreO.popAt_preserves_outer_valOk
#print axioms BunnyHopper.CoreO.popDepth_preserves_storeOk
#print axioms BunnyHopper.CoreO.evalRVal_sound
#print axioms BunnyHopper.CoreO.coreO_stmt_sound
#print axioms BunnyHopper.CoreO.coreO_block_sound
#print axioms BunnyHopper.CoreO.coreO_e2e_sound
EOF
```

## Modules

### Core-T (`BunnyHopper/CoreT/`)
- `BunnyHopper/CoreT/Types.lean` — Core-T types, substitution, structural kinds (`Plain`, `Owned`, `Scoped`, `ParamOnly`), and the **Kind Bridge Lemma** (`Ty.kind_subst_refines`, §T.7).
- `BunnyHopper/CoreT/Coerce.lean` — Closed implicit conversions (§3.10), **Lemma C** (`coerce_unique`), executable `conv` equivalence (`conv_iff_rel`), and substitution preservation (`baseCoerce_subst`).
- `BunnyHopper/CoreT/Syntax.lean` — Core-T-S surface and Core-T-E elaborated syntax.
- `BunnyHopper/CoreT/Elab.lean` — Core-T-E typing, value semantics, and **Theorem T1** (`coreTE_sound`).
- `BunnyHopper/CoreT/Decl.lean` — Declarative bidirectional system D, **Theorem T3** (`decl_coherence`), and elaboration soundness (`decl_well_typed`).
- `BunnyHopper/CoreT/Algo.lean` — Executable one-pass bidirectional checker `checkExpr`, **Theorem T2** (`algo_sound`, `algo_complete`, `algo_iff_decl`).
- `BunnyHopper/CoreT/Subst.lean` — **Theorem T5** (`check_once_subst`, generic check-once substitution).

### Core-O (`BunnyHopper/CoreO/`)
- `BunnyHopper/CoreO/Syntax.lean` — Core-O ownership types (`Plain`, `Box`, `Scoped`), rvalues, and statements (§7.1–7.3, §7.8, §7.10).
- `BunnyHopper/CoreO/Loans.lean` — Lexical loan stack `Λ`, read/write conflict predicates, and depth-bounded block pops.
- `BunnyHopper/CoreO/Store.lean` — Stack-ordered frame store, `Box` heap cells with drop counters (`DropAtMostOnce`), and reverse-declaration-order destruction.
- `BunnyHopper/CoreO/Typing.lean` — Declarative ownership, 7.3 call-exclusivity, and 7.10 lexical-lifetime judgment (`RValOk`, `StmtOk`, `BlockOk`).
- `BunnyHopper/CoreO/Checker.lean` — Executable algorithmic checker (`checkRVal`, `checkStmt`, `checkBlock`) and **Theorem O2** (`coreO_algo_sound`, `coreO_block_algo_sound`).
- `BunnyHopper/CoreO/Safety.lean` — Operational semantics, `StoreOk` invariant, `evalRVal_progress`, **Corollary 1a** (`drop_at_most_once`), **Corollary 1b** (`decl_order_outlives`), loan/escape prevention (`loan_prevents_move`, `loan_prevents_assign`, `scoped_no_reassign`, `scoped_no_heap`), and block-exit preservation (`popAt_preserves_outer_valOk`).
- `BunnyHopper/CoreO/Preservation.lean` — `emptyStoreOk`, `dropVal` preservation (`dropVal_preserves`), block-exit preservation (`popDepth_preserves_storeOk`), and rvalue evaluation preservation (`evalRVal_sound`).
- `BunnyHopper/CoreO/Soundness.lean` — Outer-effect analysis (`stmtOk_outer_effect`, `blockOk_outer_effect`), slot mutation preservation (`updateSlot_storable_preserves`, `updateSlot_int_preserves`), **Theorem O1** (`coreO_stmt_sound`, `coreO_block_sound`), and **End-to-End Core-O Soundness** (`coreO_e2e_sound`, composing O1 + O2 from the empty store).

### Kernel Verification (`BunnyHopper/KernelTile.lean`, `BunnyHopper/KernelUniform.lean`)
- `BunnyHopper/KernelTile.lean` — Whole-rectangle tile transfer bounds (§12.5): `rectangleFits` (natural-number last-element equivalence), `transferFitsU64` + `transferFitsU64_iff_pointwise` (exact fixed-width `UInt64` overflow, empty-rectangle, and transpose equivalence), and `transferFitsSplit32` + `transferFitsSplit32_eq` (equivalence of the division-free 32-bit split precondition emitted by the Metal backend).
- `BunnyHopper/KernelUniform.lean` — Workgroup/subgroup uniformity analysis (§12.5): two-level taint lattice (`wgVary`, `sgVary`), separated slice descriptor vs. element taint, subgroup broadcast transfer rule, multi-lane concrete semantics, and soundness theorems (`checkExpr_sg_sound`, `checkExpr_wg_sound`, `checkProg_trace_sound`).
