import BunnyHopper.CoreO.Syntax

/-!
# Core-O: Lexical Loan Stack and Conflict Rules

Models the lexical loan stack `Λ` of `spec/07-memory.md 7.10` and
`docs/formal-core.md` Part II §3.2.
-/

namespace BunnyHopper.CoreO

/-- An active lexical loan created at lexical block depth `depth`. -/
structure Loan where
  owner : Nat
  isMut : Bool
  depth : Nat
  deriving DecidableEq, Repr

/-- Stack of active lexical loans (`Λ`). -/
abbrev LoanStack := List Loan

namespace LoanStack

/-- Whether `x` currently has an active exclusive (`&mut`) loan. -/
def hasMutLoan (Λ : LoanStack) (x : Nat) : Bool :=
  Λ.any (fun l => l.owner == x && l.isMut)

/-- Whether `x` currently has any active loan (`&` or `&mut`). -/
def hasAnyLoan (Λ : LoanStack) (x : Nat) : Bool :=
  Λ.any (fun l => l.owner == x)

/-- Read access is permitted iff no exclusive loan covers `x` (`spec 7.10`). -/
def canRead (Λ : LoanStack) (x : Nat) : Bool := !hasMutLoan Λ x

/-- Write / move / `&mut` / destroy is permitted iff no loan covers `x` (`spec 7.10`). -/
def canWrite (Λ : LoanStack) (x : Nat) : Bool := !hasAnyLoan Λ x

/-- Pop all loans created at depth `≥ d` when exiting a lexical block of depth `d`. -/
def popAt (d : Nat) (Λ : LoanStack) : LoanStack :=
  Λ.filter (fun l => l.depth < d)

/-- Every loan in `Λ` has `depth ≤ d`. -/
def BoundedBy (d : Nat) (Λ : LoanStack) : Prop :=
  ∀ l ∈ Λ, l.depth ≤ d

theorem hasMutLoan_implies_hasAnyLoan {Λ : LoanStack} {x : Nat}
    (h : hasMutLoan Λ x = true) : hasAnyLoan Λ x = true := by
  simp only [hasMutLoan, hasAnyLoan, List.any_eq_true, Bool.and_eq_true] at h ⊢
  obtain ⟨l, hl, hown, _⟩ := h
  exact ⟨l, hl, hown⟩

theorem canWrite_implies_canRead {Λ : LoanStack} {x : Nat}
    (h : canWrite Λ x = true) : canRead Λ x = true := by
  unfold canWrite at h
  unfold canRead
  cases hm : hasMutLoan Λ x
  · rfl
  · have ha := hasMutLoan_implies_hasAnyLoan hm
    simp [ha] at h

theorem popAt_bounded {d : Nat} {Λ : LoanStack} :
    BoundedBy d (popAt (d + 1) Λ) := by
  intro l hl
  simp only [popAt, List.mem_filter, decide_eq_true_eq] at hl
  exact Nat.le_of_lt_succ hl.2

theorem popAt_of_bounded {d : Nat} {Λ : LoanStack} (hb : BoundedBy d Λ) :
    popAt (d + 1) Λ = Λ := by
  unfold popAt
  induction Λ with
  | nil => rfl
  | cons l ls ih =>
      have hl : l.depth < d + 1 := Nat.lt_succ_of_le (hb l (List.mem_cons_self ..))
      have hls : BoundedBy d ls := fun l' hm => hb l' (List.mem_cons_of_mem _ hm)
      simp [hl, ih hls]

theorem mem_popAt_iff {d : Nat} {Λ : LoanStack} {l : Loan} :
    l ∈ popAt d Λ ↔ l ∈ Λ ∧ l.depth < d := by
  simp [popAt]

theorem push_bounded {d : Nat} {Λ : LoanStack} {owner : Nat} {isMut : Bool}
    (hb : BoundedBy d Λ) :
    BoundedBy d ({ owner, isMut, depth := d } :: Λ) := by
  intro l hl
  rcases List.mem_cons.mp hl with rfl | hmem
  · exact Nat.le_refl d
  · exact hb l hmem

end LoanStack

end BunnyHopper.CoreO
