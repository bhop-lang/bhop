import BunnyHopper.CoreO.HeapView
import BunnyHopper.CoreO.Counted
import BunnyHopper.CoreO.Forwarding

/-! Compose the three machines for straight-line result continuations. A
`Plan` witnesses the concrete integer-cell writes of the lowered program;
only the heap changes, so the same slot layout types every continuation.
Fresh projection failure is distinguished from failure of an existing loan. -/
namespace BunnyHopper.CoreO.Projected.Bridge

abbrev Updates := List (Nat × Int)

def applyUpdates (σ : Store) (us : Updates) : Store :=
  us.foldl (fun s u => s.writeHeap u.1 (.int u.2)) σ

private theorem slots_same (σ : Store) (us : Updates) : (applyUpdates σ us).slots = σ.slots := by
  induction us generalizing σ with
  | nil => rfl
  | cons u us ih => exact ih (σ.writeHeap u.1 (.int u.2))

inductive Plan (Γ : OEnv) (slots : List (Nat × Slot)) (ls : LoanStack) : Block → Updates → Prop where
  | done : Plan Γ slots ls .done []
  | read (i) : Plan Γ slots ls (.read i) []
  | write {i l info s v a n} : ls[i]? = some l → Γ.lookup l.owner = some info →
      (slots.find? (fun p => p.1 == l.owner)).map Prod.snd = some s →
      s.val = some v → HeapView.Target s.ty v l.path a →
      Plan Γ slots ls (.write i (.scalar n)) [(a, n)]
  | seq {a b u w} : Plan Γ slots ls a u → Plan Γ slots ls b w → Plan Γ slots ls (.seq a b) (u ++ w)

/-- The input slot layout is fixed but the heap is threaded through all
    updates. No incoming typed value or post-state invariant is assumed. -/
private theorem simulate {H frame d Γ Ω σ ls body us wr}
    (ok : StoreOk d Γ Ω σ) (model : HeapView.Models H σ frame) (valid : Valid H frame ls)
    (typed : Plan Γ σ.slots ls body us) (checked : check wr 1 ls [] body = true) :
    ∃ frame', run H frame (ls.map Loan.place) body = .ok frame' ∧
      StoreOk d Γ Ω (applyUpdates σ us) ∧ HeapView.Models H (applyUpdates σ us) frame' ∧
      Valid H frame' ls ∧ ∀ a, strong frame' a = strong frame a := by
  generalize hs : σ.slots = slots at typed
  induction typed generalizing σ frame with
  | done => exact ⟨frame, rfl, ok, model, valid, fun _ => rfl⟩
  | read i =>
    simp only [check, Option.isSome_iff_exists] at checked
    obtain ⟨l, hit⟩ := checked
    obtain ⟨x, hx⟩ := valid.live _ (List.mem_of_getElem? hit)
    exact ⟨frame, by simp [run, List.getElem?_map, hit, hx], ok, model, valid, fun _ => rfl⟩
  | @write i l info s v a n hit look find val target =>
    rw [← hs] at find
    simp [check, hit] at checked
    obtain ⟨frame', step, after, live, models, old, read⟩ := HeapView.write_ref ok model valid
      (List.mem_of_getElem? hit) checked look find val target n
    refine ⟨frame', by simp [run, List.getElem?_map, hit, step], after, models, live, ?_⟩
    intro b
    simpa [strong, handles] using put_balance read step b
  | @seq a b u w _ _ ia ib =>
    simp only [check, Bool.and_eq_true] at checked
    obtain ⟨mid, ran, mok, mm, mv, count⟩ := ia ok model valid checked.1 hs
    obtain ⟨final, rest, fok, fm, fv, last⟩ := ib mok mm mv checked.2 ((slots_same σ u).trans hs)
    have cat : applyUpdates σ (u ++ w) = applyUpdates (applyUpdates σ u) w := by
      simp [applyUpdates, List.foldl_append]
    rw [cat]
    exact ⟨final, by simp [run, ran, rest], fok, fm, fv, fun a => (last a).trans (count a)⟩

/-- Type evidence is for the lowered result bindings in their actual runtime
    order. A reference can occur in the return without being written. -/
def Typed (Γ : OEnv) (σ : Store) (us : Updates) : Block → Prop
  | .scope fs body => Plan Γ σ.slots ((fs.map (fun f => f.loan 1)).reverse) body us
  | _ => False

/-- Resolve a concrete box address only through matching types and present
    constructors. No heap is read here; its liveness follows from StoreOk. -/
def locate : OTy → Val → Path → Option Nat
  | .box .int, .boxPtr a, [.box] => some a
  | .pair t _, .pair x _, .field 0 :: p => locate t x p
  | .pair _ u, .pair _ y, .field 1 :: p => locate u y p
  | .opt t, .optSome x, .unwrap :: p => locate t x p
  | _, _, _ => none

theorem locate_sound {t v p a} (hit : locate t v p = some a) : HeapView.Target t v p a := by
  induction t, v, p using locate.induct with
  | case1 => simp [locate] at hit; subst a; exact .box _
  | case2 _ _ _ _ _ ih => exact .left (ih hit)
  | case3 _ _ _ _ _ ih => exact .right (ih hit)
  | case4 _ _ _ ih => exact .unwrap (ih hit)
  | case5 => rw [locate] at hit <;> first | assumption | contradiction

/-- Construct the plan from the entry slot layout. The forwarding check
    separately establishes the read permissions and write exclusivity. -/
def plan (Γ : OEnv) (σ : Store) (ls : LoanStack) : Block → Option Updates
  | .read _ | .done => some []
  | .write i (.scalar n) => do
    let l ← ls[i]?
    let _info ← Γ.lookup l.owner
    let s ← σ.lookupSlot l.owner
    let v ← s.val
    let a ← locate s.ty v l.path
    return [(a, n)]
  | .seq a b => do return (← plan Γ σ ls a) ++ (← plan Γ σ ls b)
  | _ => none

theorem plan_sound {Γ σ ls body us} (ok : plan Γ σ ls body = some us) :
    Plan Γ σ.slots ls body us := by
  induction body generalizing us with
  | done => simp [plan] at ok; subst us; exact .done
  | read => simp [plan] at ok; subst us; exact .read _
  | seq a b ia ib =>
    simp only [plan, Option.bind_eq_bind, Option.bind_eq_some_iff, pure, Option.some.injEq] at ok
    obtain ⟨_, ha, _, hb, rfl⟩ := ok
    exact .seq (ia ha) (ib hb)
  | write i w =>
    cases w with
    | scalar n =>
      simp only [plan, Option.bind_eq_bind, Option.bind_eq_some_iff, pure, Option.some.injEq] at ok
      obtain ⟨l, hl, info, hi, s, hs, v, hv, a, hit, rfl⟩ := ok
      exact .write hl hi hs hv (locate_sound hit)
    | _ => contradiction
  | _ => contradiction

def prepare (Γ : OEnv) (σ : Store) : Block → Option Updates
  | .scope fs body => plan Γ σ ((fs.map (fun f => f.loan 1)).reverse) body
  | _ => none

theorem prepare_sound {Γ σ code us} (ok : prepare Γ σ code = some us) : Typed Γ σ us code := by
  cases code with
  | scope => exact plan_sound ok
  | _ => contradiction

/-- Successful name resolution plus typed write targets imply that either
    acquisition traps, or the concrete heap and projected machine agree.
    Caller permissions are restored; every shared edge is still backed by
    the very same counted heap. In particular no RC transition is needed. -/
theorem named_sound {H frame d Γ Λ σ s wr names args rs src code us}
    (ok : StoreOk d Γ Λ σ) (model : HeapView.Models H σ frame) (valid : Valid H frame Λ)
    (rc : Counted.Reachable H s) (cover : ∀ a, strong frame a ≤ s.roots.count a)
    (compiled : Forwarding.compile wr names Λ args rs src = some code)
    (prepared : prepare Γ σ code = some us) :
    run H frame [] code = .trap ∨
    ∃ frame', run H frame [] code = .ok frame' ∧ StoreOk d Γ Λ (applyUpdates σ us) ∧
      HeapView.Models H (applyUpdates σ us) frame' ∧ Valid H frame' Λ ∧
      (∀ a, strong frame' a = strong frame a) ∧
      ∀ l ∈ Λ, Counted.backed H s frame' (route l.place) := by
  have typed := prepare_sound prepared
  have safe := Forwarding.sound valid compiled
  simp only [Forwarding.compile, Option.bind_eq_bind, Option.bind_eq_some_iff] at compiled
  obtain ⟨_, _, fs, _, ls, acq, body, _, accepted⟩ := compiled
  split at accepted
  · rename_i checked
    cases accepted
    rw [run] at safe ⊢
    by_cases present : fs.reverse.all (fun f => (get H frame (route f.place)).isSome) = true
    · simp only [present, ↓reduceIte] at safe ⊢
      simp only [List.all_eq_true, Option.isSome_iff_exists] at present
      have inner := capture_valid (Valid.empty H frame) acq present
      have layout := capture_refs acq
      simp only [List.map_nil] at layout
      rw [← layout] at safe ⊢
      have plan : Plan Γ σ.slots ls body us := by
        rw [capture_layout acq, List.append_nil]; exact typed
      obtain ⟨frame', ran, post, rel, _, counts⟩ := simulate ok model inner plan checked
      rw [ran] at safe
      cases safe with
      | ok outer =>
        refine .inr ⟨frame', ran, post, rel, outer, counts, ?_⟩
        exact fun _ m => Counted.loan_backed rc outer (fun a => (counts a) ▸ cover a) m
    · exact .inl (by simp [present])
  · contradiction

end BunnyHopper.CoreO.Projected.Bridge
