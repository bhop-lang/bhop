import BunnyHopper.CoreO.Loans

/-!
# Core-O: the frame rule for projected storage

This is the ownership-tree view of a frame, not its ABI. Unique boxes and
buffers are represented by their owned children. A shared allocation is an
immutable entry identified by address; multiple handles can name that entry.
A frame is a record whose fields are the owning slots. The layout is concrete:
invalid projections, empty optionals and missing elements fail lookup.
-/
namespace BunnyHopper.CoreO.Projected

inductive Layout where
  | fields | buffer | box | optional
  deriving Repr

inductive Obj where
  | scalar (n : Int)
  | node (kind : Layout) (children : List Obj)
  | handle (addr : Nat)
  deriving Repr

/-- Immutable contents; addresses are never reused in this model. -/
abbrev Pool := Nat → Obj

def slot : Layout → Projection → Option Nat
  | .fields, .field i | .buffer, .element i => some i
  | .box, .box | .optional, .unwrap => some 0
  | _, _ => none

private theorem same_slot {k a b i} (ha : slot k a = some i) (hb : slot k b = some i) :
    a = b := by
  cases k <;> cases a <;> cases b <;> simp_all [slot]

def get (H : Pool) : Obj → Path → Option Obj
  | v, [] => some v
  | .node k xs, a :: p => do
      let i ← slot k a
      let v ← xs[i]?
      get H v p
  | .handle addr, .shared :: p => get H (H addr) p
  | _, _ => none

/-- No branch follows a shared handle, even if its payload contains boxes. -/
def put : Obj → Path → Obj → Option Obj
  | _, [], w => some w
  | .node k xs, a :: p, w => do
      let i ← slot k a
      let v ← xs[i]?
      let v' ← put v p w
      return .node k (xs.set i v')
  | _, _, _ => none

/-- Frame rule, also preserving the identity of an intermediate handle.
    A successful write cannot go *inside* that handle, even if the remaining
    path would diverge. -/
theorem frame_write {v v' w : Obj} {p q tail : Path} (H : Pool)
    (step : put v p w = some v') (apart : Path.overlap p (q ++ tail) = false)
    (stop : tail = [] ∨ ∃ a, get H v q = some (.handle a)) :
    get H v' q = get H v q := by
  induction p generalizing v v' q with
  | nil => simp [Path.overlap] at apart
  | cons a p ih =>
    cases q with
    | nil =>
      rcases stop with rfl | ⟨addr, found⟩
      · simp [Path.overlap] at apart
      · simp [get] at found; subst v; contradiction
    | cons b q =>
      cases v with
      | scalar | handle => simp [put] at step
      | node k xs =>
        simp only [put, Option.bind_eq_bind, Option.bind_eq_some_iff, pure, Option.some.injEq] at step
        obtain ⟨i, hi, x, hx, y, hy, rfl⟩ := step
        cases hj : slot k b with
        | none => simp [get, hj]
        | some j =>
          by_cases eq : i = j
          · subst j
            have ab := same_slot hi hj
            subst b
            simp [Path.overlap] at apart
            have hlt := (List.getElem?_eq_some_iff.mp hx).choose
            simp [get, hi, hx] at stop
            simp [get, hi, List.getElem?_set_self hlt, hx, ih hy apart stop]
          · simp [get, hj, List.getElem?_set_ne eq]

/-- Even wholesale replacement of an owned subtree leaves the exact value
    at every disjoint path unchanged, not merely its type. -/
theorem disjoint_write {v v' w : Obj} {p q : Path} (H : Pool)
    (step : put v p w = some v') (apart : Path.overlap p q = false) :
    get H v' q = get H v q :=
  frame_write H step (tail := []) (by simpa using apart) (.inl rfl)

/-- Progress and readback for an exclusive reference. Bounds and presence
    have already been checked when the reference was created. -/
theorem write_through {H : Pool} {v x : Obj} {p : Path}
    (live : get H v p = some x) (mutable : Projection.shared ∉ p) (w : Obj) :
    ∃ v', put v p w = some v' ∧ get H v' p = some w := by
  induction p generalizing v with
  | nil => exact ⟨w, rfl, rfl⟩
  | cons a p ih =>
    cases v with
    | scalar => simp [get] at live
    | handle => cases a <;> simp_all [get]
    | node k xs =>
      simp only [get, Option.bind_eq_bind, Option.bind_eq_some_iff] at live
      obtain ⟨i, hi, y, hy, rest⟩ := live
      obtain ⟨z, hz, read⟩ := ih rest (fun h => mutable (List.mem_cons_of_mem _ h))
      have hlt := (List.getElem?_eq_some_iff.mp hy).choose
      exact ⟨.node k (xs.set i z), by simp [put, hi, hy, hz],
        by simp [get, hi, List.getElem?_set_self hlt, read]⟩

/-- Deep immutability also holds for operations outside the checker. -/
theorem shared_read_only {p : Path} {v w : Obj} (h : Projection.shared ∈ p) :
    put v p w = none := by
  induction p generalizing v with
  | nil => simp at h
  | cons a p ih =>
    cases v with
    | scalar | handle => rfl
    | node k xs =>
      rcases List.mem_cons.mp h with rfl | hm
      · cases k <;> rfl
      · simp [put, ih hm]

end BunnyHopper.CoreO.Projected
