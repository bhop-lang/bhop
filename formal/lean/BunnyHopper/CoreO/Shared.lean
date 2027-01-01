import BunnyHopper.CoreO.ProjectedBlock

/-!
# Core-O: immutable sharing at the frame boundary

Count direct strong handles in the ownership tree, not paths in the loan
stack. This is the frame's contribution to a count, not a tracing GC and not
a model of atomic updates. The immutable pool is a ghost snapshot. A positive
contribution witnesses liveness regardless of releases by other frames.
-/
namespace BunnyHopper.CoreO.Projected

def handles : Obj → List Nat
  | .handle a => [a]
  | .scalar _ => []
  | .node _ xs => xs.flatMap handles

def strong (v : Obj) (a : Nat) : Nat := (handles v).count a

/-- Before the first shared edge, every projection is an owning edge. -/
theorem handle_live {H : Pool} {v : Obj} {p : Path} {a : Nat}
    (owned : Projection.shared ∉ p) (h : get H v p = some (.handle a)) :
    0 < strong v a := by
  simp only [strong, List.count_pos_iff]
  induction p generalizing v with
  | nil => simp only [get, Option.some.injEq] at h; subst v; simp [handles]
  | cons b p ih =>
    cases v with
    | scalar => simp [get] at h
    | handle => cases b <;> simp_all [get]
    | node k xs =>
      simp only [get, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨i, _, x, hx, rest⟩ := h
      rw [handles]
      exact List.mem_flatMap.mpr ⟨x, List.mem_of_getElem? hx,
        ih (fun m => owned (List.mem_cons_of_mem _ m)) rest⟩

/-- Given any successful access across a shared edge, exhibit the actual
    address at the first such edge and a strong owner of that allocation. -/
theorem first_shared_live {H : Pool} {v x : Obj} {p rest : Path}
    (owned : Projection.shared ∉ p)
    (h : get H v (p ++ .shared :: rest) = some x) :
    ∃ a, get H v p = some (.handle a) ∧ 0 < strong v a ∧ get H (H a) rest = some x := by
  suffices ∃ a, get H v p = some (.handle a) ∧ get H (H a) rest = some x by
    obtain ⟨a, ha, hx⟩ := this
    exact ⟨a, ha, handle_live owned ha, hx⟩
  induction p generalizing v with
  | nil =>
    cases v with
    | handle a => exact ⟨a, rfl, h⟩
    | scalar => simp [get] at h
    | node k xs => cases k <;> simp [get, slot] at h
  | cons b p ih =>
    cases v with
    | scalar => simp [get] at h
    | handle => cases b <;> simp_all [get]
    | node k xs =>
      simp only [List.cons_append, get, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨i, hi, y, hy, rest'⟩ := h
      obtain ⟨a, ha, end'⟩ := ih (fun m => owned (List.mem_cons_of_mem _ m)) rest'
      exact ⟨a, by simp [get, hi, hy, ha], end'⟩

/-- Independent of which other handles have been dropped. Unlike `ValOk`
    for boxes this does not assert uniqueness of a shared address. -/
theorem Valid.shared_live {H v Λ l p rest} (h : Valid H v Λ) (hl : l ∈ Λ)
    (path : l.path = p ++ .shared :: rest) (first : Projection.shared ∉ p) :
    ∃ a, get H v (.field l.owner :: p) = some (.handle a) ∧ 0 < strong v a := by
  obtain ⟨x, hx⟩ := h.live l hl
  simp only [route, Loan.place, path] at hx
  obtain ⟨a, ha, live, _⟩ := first_shared_live (p := .field l.owner :: p)
    (rest := rest) (by simp [first]) hx
  exact ⟨a, ha, live⟩

/-- The destructive handoff at a counted last use is an owner write, not
    just a read of the handle. False means keep the owner or reject the move. -/
def mayTransfer (Λ : LoanStack) (p : Place) (lastUse : Bool) : Bool :=
  lastUse && Λ.permits p true

theorem loan_blocks_transfer {Λ : LoanStack} {l : Loan} (hl : l ∈ Λ)
    {p rest : Path} (path : l.path = p ++ rest) (lastUse : Bool) :
    mayTransfer Λ ⟨l.owner, p⟩ lastUse = false := by
  simp [mayTransfer, LoanStack.protects_ancestor hl path]

/-- Borrow-only computations include nested field construction and reborrows.
    Count preservation is at the abstract machine level, not a codegen claim. -/
def borrowOnly : Block → Bool
  | .done | .read _ => true
  | .seq a b => borrowOnly a && borrowOnly b
  | .scope _ b | .reborrow _ _ b => borrowOnly b
  | .replace _ _ | .write _ _ => false

theorem borrow_preserves_counts {H v refs body v'} (pureBorrow : borrowOnly body = true)
    (ran : run H v refs body = .ok v') : v' = v ∧ ∀ a, strong v' a = strong v a := by
  suffices v' = v by simp [this]
  induction body generalizing v refs v' with
  | done => exact Result.ok.inj ran.symm
  | read => simp only [run] at ran; split at ran <;> simp_all
  | write | replace => contradiction
  | scope fs body ih =>
    rw [run] at ran; split at ran
    · exact ih pureBorrow ran
    · contradiction
  | reborrow _ _ _ ih => exact ih pureBorrow ran
  | seq a b ia ib =>
    simp only [borrowOnly, Bool.and_eq_true] at pureBorrow
    rw [run] at ran; split at ran
    · rename_i mid first
      exact (ib pureBorrow.2 ran).trans (ia pureBorrow.1 first)
    · contradiction
    · contradiction

end BunnyHopper.CoreO.Projected
