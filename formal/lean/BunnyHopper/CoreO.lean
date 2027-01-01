import BunnyHopper.CoreO.Syntax
import BunnyHopper.CoreO.Loans
import BunnyHopper.CoreO.Store
import BunnyHopper.CoreO.Typing
import BunnyHopper.CoreO.Checker
import BunnyHopper.CoreO.Safety
import BunnyHopper.CoreO.Preservation
import BunnyHopper.CoreO.Soundness
import BunnyHopper.CoreO.Bridge
import BunnyHopper.CoreO.ReadStability

/-!
# BunnyHopper.CoreO — Core-O Formalization Umbrella

Exports all Core-O definitions and theorems (`docs/formal-core.md` Part II, Rev 3):
- `OTy.plain_not_scoped` (kind hierarchy)
- `LoanStack.canWrite_implies_canRead`, `LoanStack.popAt_bounded` (lexical loan stack)
- `coreO_algo_sound`, `coreO_block_algo_sound` (**Theorem O2**: algorithmic checker soundness)
- `evalRVal_progress` (Progress for rvalues under `StoreOk`)
- `drop_at_most_once` (**Corollary 1a**: every `Box` heap cell is dropped at most once)
- `decl_order_outlives` (**Corollary 1b**: every live `&T`/`&mut T` points to a live,
  initialized slot declared at depth `≤ holder.depth`, covered by an active loan in `Λ`)
- `loan_prevents_move`, `loan_prevents_assign` (active scoped loans prevent move/overwrite)
- `scoped_no_reassign`, `scoped_no_heap` (§7.10 rules 2 & 3: no reassignment or heap escape)
- `popAt_preserves_outer_valOk` (block-exit loan pop preserves all outer scoped references)
- `popDepth_preserves_storeOk`, `evalRVal_sound` (block-exit & rvalue preservation)
- `coreO_stmt_sound`, `coreO_block_sound` (**Theorem O1**: full statement & block progress + preservation)
- `coreO_e2e_sound` (**End-to-End Core-O Soundness**: Theorems O1 + O2 composed from empty store)

Separate projected fragment (see `formal/core-o-projected.md` for assumptions):
- `Projected.block_sound`, `Projected.projected_e2e_sound` (fixed frame, resolved paths)
- `Projected.reserve_storeOk`, `Projected.input_outlives` (typed acquisition boundary)
- `Projected.HeapView.write_ref`, `move_root`, `exit_scope` (concrete typed store)
- `Projected.Counted.loan_backed`, `drain_exact` (nested handles and final release)
- `Projected.Forwarding.sound` (named return lowering and parent restoration)
- `Projected.Bridge.named_sound` (combined typed write and RC simulation)
-/
