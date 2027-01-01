import BunnyHopper.CoreO.Projected

/-!
# Core-O: projected block soundness

A checked continuation over already declared owners. References are numbered
from the most recent field, with no operation to assign to a reference slot.
Bodies use a lexical extension of the input environment. In particular no
reference index or scoped result can escape its scope by being put into Obj.
The evaluator takes paths, not loans or access modes. The only possible trap
is an invalid *fresh* projection (e.g. bounds); loss of a captured place is
stuck, not a trap. The theorem below excludes stuck.
-/
namespace BunnyHopper.CoreO.Projected

inductive Block where
  | done
  | seq (a b : Block)
  | scope (fields : List Field) (body : Block)
  | read (i : Nat)
  | write (i : Nat) (value : Obj)
  | replace (p : Place) (value : Obj)
  | reborrow (i : Nat) (exclusive : Bool) (body : Block)
  deriving Repr

/-- `frozen` is a static mask, indexed by reference position. A same-target
    reborrow renames its parent's slot for the body, rather than duplicating
    the capability. A read reborrow freezes it even if it was exclusive. -/
def check (writable : Nat → Bool) (d : Nat) (Λ : LoanStack) (frozen : List Nat) : Block → Bool
  | .done => true
  | .seq a b => check writable d Λ frozen a && check writable d Λ frozen b
  | .scope fs body =>
    match capture writable (d+1) Λ fs with
    | none => false
    | some ls => check writable (d+1) ls (frozen.map (· + fs.length)) body
  | .read i => Λ[i]?.isSome
  | .write i _ => (Λ[i]?.map Loan.isMut).getD false && !frozen.contains i
  | .replace p _ => writable p.root && !p.path.contains .shared && Λ.permits p true
  | .reborrow i excl body =>
    match Λ[i]? with
    | none => false
    | some l => (!excl || (l.isMut && !frozen.contains i)) &&
        check writable d Λ (if excl then frozen else i :: frozen) body

inductive Result where
  | ok (frame : Obj)
  | trap
  | stuck
  deriving Repr

def run (H : Pool) (v : Obj) (refs : List Place) : Block → Result
  | .done => .ok v
  | .seq a b => match run H v refs a with
    | .ok v' => run H v' refs b
    | .trap => .trap
    | .stuck => .stuck
  | .scope fs body =>
    if fs.all (fun f => (get H v (route f.place)).isSome) then
      run H v ((fs.map Field.place).reverse ++ refs) body
    else .trap
  | .read i =>
    match refs[i]?.bind (fun p => get H v (route p)) with
    | some _ => .ok v
    | none => .stuck
  | .write i w =>
    match refs[i]?.bind (fun p => put v (route p) w) with
    | some v' => .ok v'
    | none => .stuck
  | .replace p w =>
    match get H v (route p) with
    | none => .trap
    | some _ => match put v (route p) w with
      | none => .stuck
      | some v' => .ok v'
  | .reborrow _ _ body => run H v refs body

theorem capture_layout {wr d Λ fs ls} (ok : capture wr d Λ fs = some ls) :
    ls = (fs.map (fun f => f.loan d)).reverse ++ Λ := by
  induction fs generalizing Λ with
  | nil => simp [capture] at ok; simp [ok]
  | cons f fs ih =>
    simp only [capture] at ok
    split at ok
    · rw [ih ok]; simp
    · contradiction

/-- All input places are reserved, including a desugared receiver, even
    when a callee selects just one of them for its result. -/
theorem capture_covers {wr d Λ fs ls} (ok : capture wr d Λ fs = some ls) {f}
    (hf : f ∈ fs) : f.loan d ∈ ls := by
  rw [capture_layout ok]
  exact List.mem_append_left _ (List.mem_reverse.mpr (List.mem_map.mpr ⟨f, hf, rfl⟩))

theorem capture_refs {wr d Λ fs ls} (ok : capture wr d Λ fs = some ls) :
    ls.map Loan.place = (fs.map Field.place).reverse ++ Λ.map Loan.place := by
  rw [capture_layout ok, List.map_append, List.map_reverse, List.map_map]
  rfl

inductive Safe (H : Pool) (Λ : LoanStack) : Result → Prop where
  | ok {v} : Valid H v Λ → Safe H Λ (.ok v)
  | trap : Safe H Λ .trap

/-- Progress + preservation. No dynamic borrow or alias check is assumed. -/
theorem block_sound {H v Λ wr d frozen body} (valid : Valid H v Λ)
    (accepted : check wr d Λ frozen body = true) :
    Safe H Λ (run H v (Λ.map Loan.place) body) := by
  induction body generalizing v Λ d frozen with
  | done => exact .ok valid
  | seq a b ia ib =>
    simp only [check, Bool.and_eq_true] at accepted
    rw [run]
    have ha := ia valid accepted.1
    generalize run H v (Λ.map Loan.place) a = result at ha ⊢
    cases ha with
    | trap => exact .trap
    | ok hv => exact ib hv accepted.2
  | scope fs body ih =>
    simp only [check] at accepted
    cases acq : capture wr (d+1) Λ fs with
    | none => simp [acq] at accepted
    | some ls =>
      rw [acq] at accepted
      rw [run]; split
      · rename_i present
        simp only [List.all_eq_true, Option.isSome_iff_exists] at present
        have inner := ih (capture_valid valid acq present) accepted
        rw [← capture_refs acq]
        generalize run H v (ls.map Loan.place) body = result at inner ⊢
        cases inner with
        | trap => exact .trap
        | ok hv =>
          apply Safe.ok
          rw [capture_layout acq] at hv
          exact ⟨fun l m => hv.live l (List.mem_append_right _ m),
            fun l m => hv.writable l (List.mem_append_right _ m),
            (List.pairwise_append.mp hv.exclusive).2.1⟩
      · exact .trap
  | read i =>
    simp only [check, Option.isSome_iff_exists] at accepted
    obtain ⟨l, hl⟩ := accepted
    obtain ⟨x, hx⟩ := valid.live l (List.mem_of_getElem? hl)
    simp [run, List.getElem?_map, hl, hx]
    exact .ok valid
  | write i w =>
    cases hl : Λ[i]? with
    | none => simp [check, hl] at accepted
    | some l =>
      simp [check, hl] at accepted
      obtain ⟨v', step, _, hv, _⟩ := valid.store_ref (List.mem_of_getElem? hl) accepted.1 w
      simp [run, List.getElem?_map, hl, step]
      exact .ok hv
  | replace p w =>
    simp [check] at accepted
    rw [run]
    cases hg : get H v (route p) with
    | none => exact .trap
    | some x =>
      have hw : Projection.shared ∉ route p := by simp [route, accepted.1.2]
      obtain ⟨v', step, _⟩ := write_through hg hw w
      simp only [step]
      exact .ok (valid.replace accepted.2 step)
  | reborrow i excl body ih =>
    simp only [check] at accepted
    split at accepted
    · contradiction
    · exact ih valid (Bool.and_eq_true_iff.mp accepted).2

theorem projected_e2e_sound {wr body} (accepted : check wr 0 [] [] body = true)
    (H : Pool) (v : Obj) : run H v [] body ≠ .stuck := by
  have safe := block_sound (Valid.empty H v) accepted
  intro h; change Safe H [] (run H v [] body) at safe
  rw [h] at safe; cases safe

end BunnyHopper.CoreO.Projected
