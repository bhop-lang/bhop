/-!
# Core-O places (§7.3, §7.10)

Paths here start at an owning slot. Reborrows must first be resolved through
reference provenance; `box` and `shared` are owning projections, not reborrows.
Element indices are concrete for evaluation but erased for checking overlap.
-/
namespace BunnyHopper.CoreO

inductive Projection where
  | field (i : Nat)
  | element (i : Nat)
  | unwrap
  | box
  | shared
  deriving DecidableEq, Repr

abbrev Path := List Projection

/-- The static path does not rely on an index being constant or distinct. -/
def Projection.key : Projection → Projection
  | .element _ => .element 0
  | s => s

/-- An empty suffix contains every subplace. -/
def Path.overlap : Path → Path → Bool
  | [], _ | _, [] => true
  | a :: as, b :: bs => decide (a.key = b.key) && overlap as bs

/-- The static overlap check is exactly prefix comparability after erasure. -/
theorem Path.overlap_iff (p q : Path) :
    overlap p q = true ↔ (p.map Projection.key <+: q.map Projection.key) ∨
      (q.map Projection.key <+: p.map Projection.key) := by
  induction p generalizing q with
  | nil => simp [overlap]
  | cons a p ih =>
    cases q with
    | nil => simp [overlap]
    | cons b q =>
      simp only [overlap, Bool.and_eq_true, decide_eq_true_eq, ih, List.map_cons,
        List.cons_prefix_cons]
      constructor
      · rintro ⟨h, h₁ | h₂⟩
        · exact .inl ⟨h, h₁⟩
        · exact .inr ⟨h.symm, h₂⟩
      · rintro (⟨h, h₁⟩ | ⟨h, h₂⟩)
        · exact ⟨h, .inl h₁⟩
        · exact ⟨h.symm, .inr h₂⟩

theorem Path.overlap_symm (p q : Path) : overlap p q = overlap q p := by
  rw [Bool.eq_iff_iff, overlap_iff, overlap_iff, or_comm]

@[simp] theorem Path.overlap_prefix (p rest : Path) : overlap p (p ++ rest) = true := by
  induction p <;> simp_all [overlap]

structure Place where
  root : Nat
  path : Path := []
  deriving DecidableEq, Repr

def Place.overlap (p q : Place) : Bool :=
  p.root == q.root && Path.overlap p.path q.path

theorem Place.overlap_symm (p q : Place) : p.overlap q = q.overlap p := by
  rw [Bool.eq_iff_iff]
  simp only [Place.overlap, Bool.and_eq_true, beq_iff_eq]
  rw [Path.overlap_symm p.path q.path, eq_comm (a := p.root)]

@[simp] theorem Place.overlap_self (p : Place) : p.overlap p = true := by
  simp [Place.overlap, Path.overlap_iff]

end BunnyHopper.CoreO
