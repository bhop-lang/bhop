import BunnyHopper.CoreO.Shared

/-!
# Core-O: counting ownership changes

A frame contributes one strong count per owning occurrence, including
occurrences inside unique boxes. Whole-subtree replacement transfers the
incoming contribution and removes the outgoing one. This is a local balance
law; it does not license forging an incoming handle from a dead address.
-/
namespace BunnyHopper.CoreO.Projected

private theorem set_balance (xs : List Obj) (i a : Nat) (x y : Obj)
    (hx : xs[i]? = some x) :
    ((xs.set i y).flatMap handles).count a + strong x a =
      (xs.flatMap handles).count a + strong y a := by
  induction xs generalizing i with
  | nil => simp at hx
  | cons z zs ih =>
    cases i with
    | zero =>
      simp at hx; subst z
      simp only [List.set_cons_zero, List.flatMap_cons, List.count_append, strong]
      omega
    | succ i =>
      have tail := ih i (by simpa using hx)
      simp only [List.set_cons_succ, List.flatMap_cons, List.count_append]
      omega

/-- Exact change at *each* address, even for nested aggregate replacement. -/
theorem put_balance {H : Pool} {v v' x y : Obj} {p : Path}
    (before : get H v p = some x) (step : put v p y = some v') (a : Nat) :
    strong v' a + strong x a = strong v a + strong y a := by
  induction p generalizing v v' with
  | nil =>
    simp [get] at before; simp [put] at step
    subst v; subst v'; exact Nat.add_comm ..
  | cons b p ih =>
    cases v with
    | scalar | handle => simp [put] at step
    | node k xs =>
      simp only [put, Option.bind_eq_bind, Option.bind_eq_some_iff, pure, Option.some.injEq] at step
      obtain ⟨i, hi, u, hu, w, hw, rfl⟩ := step
      simp [get, hi, hu] at before
      have inner := ih before hw
      have outer := set_balance xs i a u w hu
      simp only [strong, handles] at inner outer ⊢
      omega

/-- Releasing one alias removes exactly one count. Even if every external
    owner releases, a permitted release cannot be the final one when a
    captured access goes through another handle to the same allocation. -/
theorem release_alias {H v v' Λ l p rest q a} (valid : Valid H v Λ) (hl : l ∈ Λ)
    (path : l.path = p ++ .shared :: rest) (first : Projection.shared ∉ p)
    (anchor : get H v (.field l.owner :: p) = some (.handle a))
    (alias : get H v (route q) = some (.handle a))
    (allowed : Λ.permits q true = true) (release : put v (route q) (.scalar 0) = some v') :
    strong v a = strong v' a + 1 ∧ 0 < strong v' a ∧ Valid H v' Λ := by
  have dis := LoanStack.permits_iff.mp allowed l hl (.inl rfl)
  rw [Place.overlap_symm, ← overlap_route] at dis
  simp only [route, Loan.place, path] at dis
  have same := frame_write H release (q := .field l.owner :: p) (tail := .shared :: rest)
    dis (.inr ⟨a, anchor⟩)
  have live := handle_live (H := H) (p := .field l.owner :: p) (by simp [first])
    (same.trans anchor)
  have balance := put_balance alias release a
  simp [strong, handles] at balance
  exact ⟨balance.symm, live, valid.replace allowed release⟩

end BunnyHopper.CoreO.Projected
