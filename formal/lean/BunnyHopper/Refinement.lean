import BunnyHopper.CoreT
import BunnyHopper.CoreO
import BunnyHopper.Parallel

/-! Experiment: checked nominal integer intervals. Storage is erased only after
    checking; the interval and declaration identity remain static information. -/
namespace BunnyHopper.Refinement
open CoreT CoreO Parallel

structure Range where
  lo : Int
  hi : Int
  ordered : lo ≤ hi

def Valid (r : Range) (n : Int) : Prop := r.lo ≤ n ∧ n ≤ r.hi

def check (r : Range) (n : Int) : Option Int :=
  if r.lo ≤ n ∧ n ≤ r.hi then some n else none

theorem check_iff {r n m} : check r n = some m ↔ n = m ∧ Valid r n := by
  unfold check Valid
  split <;> simp_all <;> omega

-- Composition on inclusive mathematical endpoints. The compiler uses a
-- base-aware integer representation; this is not a proof of its encoding.
def intersect (a b : Range) : Option Range :=
  if h : max a.lo b.lo ≤ min a.hi b.hi then
    some ⟨max a.lo b.lo, min a.hi b.hi, h⟩
  else none

theorem intersect_valid {a b c : Range} (h : intersect a b = some c) (n : Int) :
    Valid c n ↔ Valid a n ∧ Valid b n := by
  unfold intersect at h
  split at h
  · cases h
    simp only [Valid]
    omega
  · contradiction

theorem intersect_empty (a b : Range) :
    intersect a b = none ↔ ¬ ∃ n, Valid a n ∧ Valid b n := by
  unfold intersect Valid
  split
  · rename_i h
    have witness : ∃ n, (a.lo ≤ n ∧ n ≤ a.hi) ∧ b.lo ≤ n ∧ n ≤ b.hi := by
      exact ⟨max a.lo b.lo, by omega⟩
    simp [witness]
  · constructor
    · rintro _ ⟨n, hn⟩
      omega
    · intro _
      rfl

theorem widen {a b : Range} {n : Int} (lo : b.lo ≤ a.lo) (hi : a.hi ≤ b.hi)
    (h : Valid a n) : Valid b n := by
  unfold Valid at *
  omega

-- Given a fixed declaration table, model a fresh nominal id over u16.
def tag (id : Nat) : Ty := .named id (.prim .u16)

theorem no_implicit_pack (C : Conforms) (id : Nat) :
    conv C (.prim .u16) (tag id) = none ∧
    conv C (.prim .u16) (.opt (tag id)) = none := by
  constructor <;> rfl

/-- Lower R.check(x) to an ordinary call; no new coercion or inference rule. -/
theorem checked_call {C : Conforms} {F : FnEnv} {Γ : Env} {f x id : Nat}
    (sig : F f = some ⟨0, .prim .u16, .opt (tag id)⟩)
    (arg : Γ x = some (.prim .u16)) :
    Check C F Γ none (.call f [] (.var x)) none
      (.call f [] (.var x (.prim .u16)) (.opt (tag id))) (.opt (tag id)) := by
  apply algo_sound
  simp [checkExpr, sig, arg, adaptExec, tag, Ty.subst]

theorem stable_tag (σ : Nat → Ty) (id : Nat) : (tag id).subst σ = tag id := rfl

-- A limitation of the current abstract nominal encoding, not a Plain proof.
theorem nominal_kind (Δ : Nat → Kind) (id : Nat) :
    (tag id).kindOf Δ = .owned := rfl

def Holds (s : Store) (x : Nat) (r : Range) : Prop :=
  ∃ slot n, s.lookupSlot x = some slot ∧ slot.ty = .int ∧
    slot.val = some (.int n) ∧ Valid r n

def write (s : Store) (x : Nat) (n : Int) : Store :=
  s.updateSlot x (fun slot => { slot with val := some (.int n) })

/-- An already authorized whole-slot replacement preserves both the existing
    ownership invariant and every tracked interval. No permission is granted. -/
theorem replace_checked {d Γ Λ s x n m} {ranges : Nat → Option Range} {r}
    (ok : StoreOk d Γ Λ s)
    (inv : ∀ y q, ranges y = some q → Holds s y q)
    (target : ranges x = some r) (accepted : check r n = some m) :
    StoreOk d Γ Λ (write s x m) ∧
    ∀ y q, ranges y = some q → Holds (write s x m) y q := by
  obtain ⟨slot, old, found, ty, val, _⟩ := inv x r target
  obtain ⟨rfl, valid⟩ := check_iff.mp accepted
  constructor
  · have h := updateSlot_int_preserves (n := n) ok found (.inl ⟨ty, old, val⟩)
    simpa [write, ty] using h
  intro y q hq
  by_cases eq : y = x
  · subst y
    have := Option.some.inj (hq.symm.trans target)
    subst q
    exact ⟨_, n, Store.lookupSlot_updateSlot_eq found, ty, rfl, valid⟩
  · unfold Holds write
    rw [Store.lookupSlot_updateSlot_ne eq]
    exact inv y q hq

/-- Pointwise worker postcondition. A worker cannot corrupt another chunk's
    cells, and its own replacements satisfy the interval. -/
theorem worker_step {t : Target} {i j : Nat} {r : Range}
    {before after : Nat → Int} (lt : i < j)
    (writes : ∀ p, after p ≠ before p →
      (t.chunk i).Contains t.alloc p ∧ check r (after p) = some (after p))
    (valid : ∀ p, Valid r (before p)) :
    (∀ p, Valid r (after p)) ∧
    ∀ p, (t.chunk j).Contains t.alloc p → after p = before p := by
  constructor
  · intro p
    by_cases h : after p = before p
    · rw [h]; exact valid p
    exact (check_iff.mp (writes p h).2).2
  · intro p hj
    apply Classical.byContradiction
    intro h
    exact chunks_disjoint t lt _ _ (writes p h).1 hj

/- The private draft carries no proof. Closing it is independent of
    the caller's policy for a rejected or abandoned edit. -/
namespace Edit
variable {B : Type} {P : B → Prop} [DecidablePred P]

def close (P : B → Prop) [DecidablePred P] (draft : B) : Option (Subtype P) :=
  if h : P draft then some ⟨draft, h⟩ else none

theorem close_success {draft : B} {v : Subtype P}
    (h : close P draft = some v) : v.val = draft ∧ P draft := by
  unfold close at h
  split at h
  · cases h; exact ⟨rfl, by assumption⟩
  · contradiction

/-- Model the destination only, not rollback of unrelated effects.
    `none` as input denotes control leaving before commit. -/
def destination (old : Subtype P) (candidate : Option B) : Subtype P :=
  (candidate.bind (close P)).getD old

theorem cancelled (old : Subtype P) : destination old none = old := rfl

theorem rejected (old : Subtype P) (draft : B) (h : ¬P draft) :
    destination old (some draft) = old := by
  simp [destination, close, h]

theorem committed (old : Subtype P) (draft : B) (h : P draft) :
    (destination old (some draft)).val = draft := by
  simp [destination, close, h]

end Edit

/-- A nonnegative partial reduction of any subset of the terms fits the
    accumulator. This models the arithmetic guard, not instruction selection. -/
theorem guarded_sum {seed cap term count : Nat} (xs : List Nat)
    (init : seed ≤ cap) (bounded : ∀ x ∈ xs, x ≤ term)
    (size : xs.length ≤ count)
    (guard : term = 0 ∨ count ≤ (cap - seed) / term) :
    seed + xs.sum ≤ cap := by
  have partialBound : ∀ ys : List Nat, (∀ y ∈ ys, y ≤ term) → ys.sum ≤ ys.length * term := by
    intro ys
    induction ys with
    | nil => simp
    | cons x ys ih =>
      intro h
      have hx := h x (by simp)
      have rest := ih (fun y hy => h y (by simp [hy]))
      simp only [List.sum_cons, List.length_cons, Nat.succ_mul]
      omega
  have total : count * term ≤ cap - seed := by
    by_cases hz : term = 0
    · simp [hz]
    · exact (Nat.le_div_iff_mul_le (Nat.pos_of_ne_zero hz)).mp (guard.resolve_left hz)
  have h := Nat.le_trans (partialBound xs bounded) (Nat.le_trans (Nat.mul_le_mul_right term size) total)
  omega

/-- Lower an offset contract without computing `i + width` in machine arithmetic. -/
theorem offset_guard (i width len : Nat) (positive : 0 < width) :
    i + width ≤ len ↔ width - 1 < len ∧ i < len - (width - 1) := by
  omega

theorem offset_read {i slack len k : Nat} (h : i + slack < len) (hk : k ≤ slack) :
    i + k + (slack - k) < len := by
  omega

/-- The SIMD prefix consumes the entire reduction exactly for whole chunks. -/
theorem no_tail (n chunk : Nat) :
    n - chunk * (n / chunk) = 0 ↔ n % chunk = 0 := by
  have h := Nat.mod_add_div n chunk
  omega

/-- A nonempty divisible trip count needs neither a zero-vector guard
    nor a scalar remainder. The loop entry test handles the empty case. -/
theorem whole_chunks {n chunk : Nat} (pos : 0 < n) (multiple : n % chunk = 0) :
    0 < n / chunk ∧ chunk * (n / chunk) = n := by
  have h := Nat.mod_add_div n chunk
  rw [multiple, Nat.zero_add] at h
  refine ⟨?_, h⟩
  apply Nat.pos_of_ne_zero
  intro zero
  rw [zero, Nat.mul_zero] at h
  omega

end BunnyHopper.Refinement
