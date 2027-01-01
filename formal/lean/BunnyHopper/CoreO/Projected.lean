import BunnyHopper.CoreO.ProjectedStore

/-!
# Core-O: projected loans in a live frame

The existing Core-O stack machine establishes declaration order. Here the
owning slots are already in scope, and reference fields are constructed in a
later lexical block. This layer checks access to resolved places, not names.
`get` at acquisition is the dynamic bounds/presence check, not an alias test.
Only the checker inspects the loan stack; `get` and `put` do not.
-/
namespace BunnyHopper.CoreO.Projected

def route (p : Place) : Path := .field p.root :: p.path

theorem overlap_route (p q : Place) :
    Path.overlap (route p) (route q) = p.overlap q := by
  rw [Bool.eq_iff_iff]
  simp [route, Path.overlap, Projection.key, Place.overlap]

def Compatible (l r : Loan) : Prop :=
  l.isMut = true ∨ r.isMut = true → l.place.overlap r.place = false

/-- Each reference denotes a present subobject, mutable only through an
    unbroken chain of exclusive ownership. No alias of a writer is live. -/
structure Valid (H : Pool) (v : Obj) (Λ : LoanStack) : Prop where
  live : ∀ l ∈ Λ, ∃ x, get H v (route l.place) = some x
  writable : ∀ l ∈ Λ, l.isMut = true → Projection.shared ∉ l.path
  exclusive : Λ.Pairwise Compatible

namespace Valid

theorem empty (H : Pool) (v : Obj) : Valid H v [] :=
  ⟨by simp, by simp, .nil⟩

theorem pop {H v Λ} (h : Valid H v Λ) (d : Nat) : Valid H v (Λ.popAt d) :=
  ⟨fun l m => h.live l (LoanStack.mem_popAt_iff.mp m).1,
   fun l m => h.writable l (LoanStack.mem_popAt_iff.mp m).1,
   h.exclusive.filter _⟩

/-- Structural replacement includes a buffer reallocation, a handle drop,
    or the source-side invalidation of a move. -/
theorem replace {H v Λ p w v'} (h : Valid H v Λ)
    (ok : Λ.permits p true = true) (step : put v (route p) w = some v') :
    Valid H v' Λ := by
  refine ⟨?_, h.writable, h.exclusive⟩
  intro l hl
  have dis := LoanStack.permits_iff.mp ok l hl (.inl rfl)
  rw [Place.overlap_symm] at dis
  rw [disjoint_write H step (by rw [overlap_route]; exact dis)]
  exact h.live l hl

/-- A write through a reference is authorized by *its own* exclusive loan.
    Applying `permits` to the owner here would reject every such write. -/
theorem store_ref {H v Λ l} (h : Valid H v Λ) (mem : l ∈ Λ)
    (hmut : l.isMut = true) (w : Obj) :
    ∃ v', put v (route l.place) w = some v' ∧ get H v' (route l.place) = some w ∧
      Valid H v' Λ ∧ ∀ r ∈ Λ, r ≠ l → get H v' (route r.place) = get H v (route r.place) := by
  obtain ⟨x, hx⟩ := h.live l mem
  have hw : Projection.shared ∉ route l.place := by
    simp [route, Loan.place, h.writable l mem hmut]
  obtain ⟨v', step, after⟩ := write_through hx hw w
  have frame : ∀ r ∈ Λ, r ≠ l → get H v' (route r.place) = get H v (route r.place) := by
    intro r hr ne
    apply disjoint_write H step
    rw [overlap_route]
    have pairs := List.pairwise_iff_getElem.mp h.exclusive
    obtain ⟨i, hi, rfl⟩ := List.getElem_of_mem mem
    obtain ⟨j, hj, rfl⟩ := List.getElem_of_mem hr
    rcases Nat.lt_trichotomy i j with lt | eq | gt
    · exact pairs i j hi hj lt (.inl hmut)
    · subst j; exact (ne rfl).elim
    · rw [Place.overlap_symm]; exact pairs j i hj hi gt (.inr hmut)
  refine ⟨v', step, after, ⟨?_, h.writable, h.exclusive⟩, frame⟩
  intro r hr
  by_cases eq : r = l
  · subst r; exact ⟨w, after⟩
  · rw [frame r hr eq]; exact h.live r hr

end Valid

/-- One reference field of a scoped result or local. Root mutability comes
    from the declaring environment, not from the requested access mode. -/
structure Field where
  place : Place
  isMut : Bool
  deriving Repr

def Field.loan (f : Field) (d : Nat) : Loan :=
  ⟨f.place.root, f.isMut, d, f.place.path⟩

/-- Acquire fields left to right. There is no operation to rebind an
    individual reference. Ordinary data lives in the separate owning frame. -/
def capture (writable : Nat → Bool) (d : Nat) : LoanStack → List Field → Option LoanStack
  | Λ, [] => some Λ
  | Λ, f :: fs =>
    if Λ.permits f.place f.isMut &&
       (!f.isMut || (writable f.place.root && !f.place.path.contains .shared)) then
      capture writable d (f.loan d :: Λ) fs
    else none

theorem capture_valid {writable d Λ fs Λ' H v} (h : Valid H v Λ)
    (ok : capture writable d Λ fs = some Λ')
    (present : ∀ f ∈ fs, ∃ x, get H v (route f.place) = some x) : Valid H v Λ' := by
  induction fs generalizing Λ with
  | nil => simp [capture] at ok; subst Λ'; exact h
  | cons f fs ih =>
    simp only [capture] at ok
    split at ok
    · rename_i guard
      simp only [Bool.and_eq_true, Bool.or_eq_true, Bool.not_eq_true'] at guard
      refine ih ?_ ok (fun g hg => present g (List.mem_cons_of_mem _ hg))
      constructor
      · intro l hl
        rcases List.mem_cons.mp hl with rfl | old
        · exact present f (List.mem_cons_self ..)
        · exact h.live l old
      · intro l hl m
        rcases List.mem_cons.mp hl with rfl | old
        · change f.isMut = true at m
          simp [Field.loan, m] at guard ⊢
          exact guard.2.2
        · exact h.writable l old m
      · apply List.pairwise_cons.mpr
        refine ⟨?_, h.exclusive⟩
        intro l hl clash
        rw [Place.overlap_symm]
        exact LoanStack.permits_iff.mp guard.1 l hl clash
    · contradiction

/-- No constructor extends its result's permission past the block, and
    every pre-existing permission survives exactly as it was. -/
theorem capture_pop {writable d Λ fs Λ'} (bounded : Λ.BoundedBy d)
    (ok : capture writable (d+1) Λ fs = some Λ') : Λ'.popAt (d+1) = Λ := by
  suffices ∀ (ls : LoanStack) (xs : List Field), capture writable (d+1) ls xs = some Λ' →
      Λ'.popAt (d+1) = ls.popAt (d+1) by
    rw [this Λ fs ok, LoanStack.popAt_of_bounded bounded]
  intro ls xs
  induction xs generalizing ls with
  | nil => simp [capture]; rintro rfl; rfl
  | cons f fs ih =>
    intro acc
    simp only [capture] at acc
    split at acc
    · rw [ih _ acc]; simp [LoanStack.popAt, Field.loan]
    · contradiction

end BunnyHopper.CoreO.Projected
