import BunnyHopper.CoreO.Syntax
import BunnyHopper.CoreO.Places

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
  path : Path := []
  deriving DecidableEq, Repr

def Loan.place (l : Loan) : Place := ⟨l.owner, l.path⟩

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

/-- Direct access through the owner. For an access through a reference the
    parent permission must instead be used, not acquired a second time. -/
def permits (Λ : LoanStack) (p : Place) (write : Bool) : Bool :=
  !Λ.any (fun l => l.place.overlap p && (write || l.isMut))

theorem permits_iff {Λ : LoanStack} {p : Place} {write : Bool} :
    permits Λ p write = true ↔ ∀ l ∈ Λ, write = true ∨ l.isMut = true →
      l.place.overlap p = false := by
  simp [permits, List.any_eq_false]
  grind

@[simp] theorem permits_root_write (Λ : LoanStack) (x : Nat) :
    Λ.permits ⟨x, []⟩ true = Λ.canWrite x := by
  unfold permits canWrite hasAnyLoan
  congr 2
  funext l
  simp [Loan.place, Place.overlap, show Path.overlap l.path [] = true by cases l.path <;> rfl]

@[simp] theorem permits_root_read (Λ : LoanStack) (x : Nat) :
    Λ.permits ⟨x, []⟩ false = Λ.canRead x := by
  unfold permits canRead hasMutLoan
  congr 2
  funext l
  simp [Loan.place, Place.overlap, show Path.overlap l.path [] = true by cases l.path <;> rfl]

/-- Moves, destruction, reallocation and assignment at any owning ancestor
    are writes. In particular a counted last use cannot consume the root. -/
theorem protects_ancestor {Λ : LoanStack} {l : Loan} (hl : l ∈ Λ)
    {p rest : Path} (hp : l.path = p ++ rest) :
    Λ.permits ⟨l.owner, p⟩ true = false := by
  apply Bool.eq_false_iff.mpr
  intro h
  have hdis := permits_iff.mp h l hl (.inl rfl)
  rw [Place.overlap_symm] at hdis
  simp [Place.overlap, Loan.place, hp] at hdis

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
