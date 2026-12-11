import BunnyHopper.CoreT.Types
import BunnyHopper.CoreT.Coerce
import BunnyHopper.CoreT.Syntax
import BunnyHopper.CoreT.Elab
import BunnyHopper.CoreT.Decl
import BunnyHopper.CoreT.Algo
import BunnyHopper.CoreT.Subst

/-!
# BunnyHopper.CoreT — Core-T Formalization Umbrella

Exports all Core-T definitions and theorems:
- `Ty.kind_subst_refines` (Kind Bridge Lemma, `docs/formal-core.md §T.7`)
- `coerce_unique` (Lemma C: closed coercion coherence, `docs/formal-core.md §T.3`)
- `coreTE_sound` (Theorem T1: Core-T-E value soundness)
- `algo_sound`, `algo_complete`, `algo_iff_decl` (Theorem T2: one-pass algorithm A)
- `decl_coherence` (Theorem T3: syntactic coherence / uniqueness of typing & elaboration)
- `check_once_subst` (Theorem T5: generic check-once substitution)
-/
