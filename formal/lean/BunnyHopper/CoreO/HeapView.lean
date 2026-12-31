import BunnyHopper.CoreO.ProjectedCall

/-! A concrete observation relation on the original typed Core-O store.
Only owning data is observable. A reference slot is opaque: it never becomes
another owning root for its target. The original heap only boxes plain data. -/
namespace BunnyHopper.CoreO.Projected.HeapView

private def plain : Val → Obj
  | .int n => .scalar n
  | .bool b => .scalar (if b then 1 else 0)
  | .pair x y => .node .fields [plain x, plain y]
  | .optSome x => .node .optional [plain x]
  | _ => .node .optional []

def image (heap : List HeapCell) : Val → Obj
  | .boxPtr a => .node .box (((heap[a]?.map HeapCell.val).map plain).toList)
  | .pair x y => .node .fields [image heap x, image heap y]
  | .optSome x => .node .optional [image heap x]
  | v => plain v

/-- Root numbers are source slot identifiers, not indices in the reverse
    declaration stack. Popped and moved-out slots impose no obligations. -/
def Models (H : Pool) (σ : Store) (frame : Obj) : Prop :=
  ∀ x s v, (x, s) ∈ σ.slots → s.val = some v →
    get H frame [.field x] = some (image σ.heap v)

/-- Typed projection through products and present optionals to a Box[int]. -/
inductive Target : OTy → Val → Path → Nat → Prop where
  | box (a) : Target (.box .int) (.boxPtr a) [.box] a
  | left {t u x y p a} : Target t x p a → Target (.pair t u) (.pair x y) (.field 0 :: p) a
  | right {t u x y p a} : Target u y p a → Target (.pair t u) (.pair x y) (.field 1 :: p) a
  | unwrap {t x p a} : Target t x p a → Target (.opt t) (.optSome x) (.unwrap :: p) a

theorem Target.owned {t x p a} (target : Target t x p a) : a ∈ Store.ownedAddrs x := by
  induction target <;> simp_all [Store.ownedAddrs]

theorem Target.live {σ Γ Λ d t x p a} (target : Target t x p a) (ok : ValOk σ Γ Λ d x t) :
    ∃ c, σ.lookupHeap a = some c ∧ c.live = true ∧ c.ty = .int := by
  induction target with
  | box => obtain ⟨c, hit, live, _, ty, _⟩ := ok; exact ⟨c, hit, live, ty⟩
  | left _ ih => exact ih ok.1
  | right _ ih => exact ih ok.2
  | unwrap _ ih => exact ih ok

private theorem Target.read {σ Γ Λ d t x p a} (target : Target t x p a)
    (ok : ValOk σ Γ Λ d x t) (H : Pool) : ∃ n, get H (image σ.heap x) p = some (.scalar n) := by
  induction target with
  | box =>
    obtain ⟨c, hit, _, _, _, _, cv⟩ := ok
    unfold Store.lookupHeap at hit
    cases hv : c.val <;> rw [hv] at cv <;> try contradiction
    simp [image, hit, hv, plain, get, slot]
  | left _ ih => simpa [image, get, slot] using ih ok.1
  | right _ ih => simpa [image, get, slot] using ih ok.2
  | unwrap _ ih => simpa [image, get, slot] using ih ok

private theorem root_read {H frame x old p w}
    (atRoot : get H frame [.field x] = some old) (inner : get H old p = some w) :
    get H frame (.field x :: p) = some w := by
  cases frame with
  | scalar | handle => contradiction
  | node k xs =>
    cases k <;> simp [get, slot] at atRoot
    simp [get, slot, atRoot, inner]

private theorem image_eq {heap heap' : List HeapCell} {x : Val}
    (eq : ∀ a ∈ Store.ownedAddrs x, heap'[a]?.map HeapCell.val = heap[a]?.map HeapCell.val) :
    image heap' x = image heap x := by
  induction x with
  | boxPtr a => simp [image, eq a (by simp [Store.ownedAddrs])]
  | pair x y ix iy =>
    rw [image, image, ix (fun a ha => eq a (List.mem_append_left _ ha)),
      iy (fun a ha => eq a (List.mem_append_right _ ha))]
  | optSome x ih => rw [image, image, ih eq]
  | _ => rfl

private theorem image_other {σ : Store} {a n v} (dis : a ∉ Store.ownedAddrs v) :
    image (σ.writeHeap a (.int n)).heap v = image σ.heap v := by
  apply image_eq
  intro b hb
  have ne : a ≠ b := fun he => dis (he ▸ hb)
  simp [Store.writeHeap, List.getElem?_modify_ne _ _ ne]

/-- Concrete heap write and functional subtree replacement commute. The two
    sibling cases need unique ownership, not just distinct field numbers. -/
theorem Target.put_image {σ : Store} {t v p a c} (target : Target t v p a)
    (hit : σ.lookupHeap a = some c) (uniq : (Store.ownedAddrs v).Nodup) (n : Int) :
    put (image σ.heap v) p (.scalar n) = some (image (σ.writeHeap a (.int n)).heap v) := by
  induction target with
  | box =>
    unfold Store.lookupHeap at hit
    simp [image, put, slot, Store.writeHeap, hit, plain]
  | @left t u x y p a sub ih =>
    have nd := List.nodup_append.mp uniq
    have dis : a ∉ Store.ownedAddrs y := fun m => nd.2.2 _ sub.owned _ m rfl
    simp [image, put, slot, ih hit nd.1, image_other (σ := σ) (n := n) dis]
  | @right t u x y p a sub ih =>
    have nd := List.nodup_append.mp uniq
    have dis : a ∉ Store.ownedAddrs x := fun m => nd.2.2 _ m _ sub.owned rfl
    simp [image, put, slot, ih hit nd.2.1, image_other (σ := σ) (n := n) dis]
  | unwrap _ ih => simp [image, put, slot, ih hit uniq]

private theorem heap_ok {d Γ Λ σ a c} (ok : StoreOk d Γ Λ σ)
    (hit : σ.lookupHeap a = some c) (ty : c.ty = .int) (n : Int) :
    StoreOk d Γ Λ (σ.writeHeap a (.int n)) := by
  refine ⟨ok.aligned, writeHeap_dropOnce ok.dropOnce, ok.uniqueBoxes, ?_, ok.loansOk⟩
  suffices ∀ g sl, AllValsOk σ.heap g sl Λ →
      AllValsOk (σ.writeHeap a (.int n)).heap g sl Λ from this Γ σ.slots ok.valsOk
  intro g
  induction g with
  | nil => intro sl h; cases sl <;> exact h
  | cons _ gr ih =>
    intro sl h
    cases sl with
    | nil => exact h
    | cons _ sr => exact ⟨fun w hw => ValOk.mono_writeHeap (σ := ⟨sr, σ.heap⟩)
        ⟨c, hit, ty⟩ (h.1 w hw), ih sr h.2⟩

private theorem mem_addrs {slots x s v a} (mem : (x, s) ∈ slots) (val : s.val = some v)
    (ha : a ∈ Store.ownedAddrs v) : a ∈ slotAddrs slots := by
  induction slots with
  | nil => contradiction
  | cons q qs ih =>
    rcases List.mem_cons.mp mem with rfl | m
    · simp [slotAddrs, val, ha]
    · cases h : q.2.val <;> simp [slotAddrs, h, ih m]

private theorem root_put {H frame x old p w new frame'}
    (atRoot : get H frame [.field x] = some old) (localStep : put old p w = some new)
    (step : put frame (.field x :: p) w = some frame') : get H frame' [.field x] = some new := by
  cases frame with
  | scalar | handle => contradiction
  | node k xs =>
    cases k <;> simp [get, slot] at atRoot
    have lt := (List.getElem?_eq_some_iff.mp atRoot).choose
    simp [put, slot, atRoot, localStep] at step
    subst frame'; simp [get, slot, List.getElem?_set_self lt]

private theorem slot_lookup {d Γ sl x s} (al : SlotsAligned d Γ sl) (m : (x, s) ∈ sl) :
    ∃ info, Γ.lookup x = some info ∧ (sl.find? (fun p => p.1 == x)).map Prod.snd = some s := by
  induction Γ generalizing sl d with
  | nil => cases sl <;> simp_all [SlotsAligned]
  | cons g gs ih =>
    cases sl with
    | nil => contradiction
    | cons q qs =>
      obtain ⟨y, i⟩ := g
      obtain ⟨z, r⟩ := q
      obtain ⟨eq, _, _, _, fresh, _, rest⟩ := al
      subst z
      rcases List.mem_cons.mp m with h | h
      · cases h; exact ⟨i, by simp [OEnv.lookup], by simp⟩
      · obtain ⟨info, hl, hs⟩ := ih rest h
        have ne : y ≠ x := fun e => fresh info (e ▸ hl)
        exact ⟨info, by simpa [OEnv.lookup, ne] using hl, by simpa [ne] using hs⟩

private theorem slot_unique {d Γ sl x s r} (al : SlotsAligned d Γ sl) (m : (x, s) ∈ sl)
    (n : (x, r) ∈ sl) : s = r := by
  obtain ⟨_, _, a⟩ := slot_lookup al m
  obtain ⟨_, _, b⟩ := slot_lookup al n
  exact Option.some.inj (a.symm.trans b)

/-- One write through an exclusive reference, on the very same heap and
    stack as `coreO_e2e_sound`. Both invariants and the observation relation
    survive, including slots and subtrees unrelated to the writer. `Ω` is
    the parked typed stack; `Λ` contains active projected capabilities.
    This is storage preservation, not authorization to substitute stacks:
    the forwarding theorem checks that substitution and restores `Ω`. -/
theorem write_ref {H frame d Γ Ω Λ σ l info s v a} (ok : StoreOk d Γ Ω σ)
    (model : Models H σ frame) (valid : Valid H frame Λ) (mem : l ∈ Λ) (ex : l.isMut = true)
    (look : Γ.lookup l.owner = some info) (find : σ.lookupSlot l.owner = some s)
    (val : s.val = some v) (target : Target s.ty v l.path a) (n : Int) :
    ∃ frame', put frame (route l.place) (.scalar n) = some frame' ∧
      StoreOk d Γ Ω (σ.writeHeap a (.int n)) ∧ Valid H frame' Λ ∧
      Models H (σ.writeHeap a (.int n)) frame' ∧
      (∃ old, get H frame (route l.place) = some (.scalar old)) := by
  obtain ⟨s0, hs, _, _, _, member⟩ := aligned_lookup ok.aligned look
  unfold Store.lookupSlot at find
  rw [find] at hs; cases hs
  obtain ⟨c, hit, _, ty⟩ := target.live (allValsOk_mem ok.aligned ok.valsOk member val)
  obtain ⟨_, fresh, uniq⟩ := setMoved_uniqueBoxes ok.aligned look find val ok.uniqueBoxes
  obtain ⟨frame', step, _, good, _⟩ := valid.store_ref mem ex (.scalar n)
  obtain ⟨old, read⟩ := target.read (allValsOk_mem ok.aligned ok.valsOk member val) H
  refine ⟨frame', step, heap_ok ok hit ty n, good, ?_,
    old, root_read (model _ _ _ member val) read⟩
  intro x r w hr hw
  change (x, r) ∈ σ.slots at hr
  by_cases eq : x = l.owner
  · subst x
    have same : r = s := slot_unique ok.aligned hr member
    subst r; rw [val] at hw; cases hw
    exact root_put (model _ _ _ member val) (target.put_image hit uniq n) step
  · have other : a ∉ Store.ownedAddrs w := by
      intro ha
      apply fresh a target.owned
      apply mem_addrs (x := x) (s := r) _ hw ha
      exact List.mem_map.mpr ⟨(x, r), hr, by simp [eq]⟩
    have apart : Path.overlap (route l.place) [.field x] = false := by
      simp [route, Loan.place, Path.overlap, Projection.key, Ne.symm eq]
    rw [disjoint_write H step apart, model _ _ _ hr hw]
    exact congrArg some (image_other (σ := σ) (n := n) other).symm

/-- Moving the whole owning root transfers its unique heap footprint out of
    the store; the projected machine invalidates exactly that root. -/
theorem move_root {H frame d Γ Λ σ x info} (ok : StoreOk d Γ Λ σ)
    (model : Models H σ frame) (valid : Valid H frame Λ) (look : Γ.lookup x = some info)
    (init : info.init = true) (own : info.ty.isScoped = false) (permit : Λ.canWrite x = true) :
    ∃ v σ' frame', evalRVal σ (.moveVar x) = .ok v σ' ∧
      put frame [.field x] (.node .optional []) = some frame' ∧
      StoreOk d (Γ.setMoved x) Λ σ' ∧ Valid H frame' Λ ∧ Models H σ' frame' ∧
      ∀ a ∈ Store.ownedAddrs v, a ∉ slotAddrs σ'.slots := by
  obtain ⟨s, hs, _, _, live, member⟩ := aligned_lookup ok.aligned look
  obtain ⟨w, hw⟩ := Option.isSome_iff_exists.mp (live init)
  obtain ⟨v, σ', run, after, _, fresh, _⟩ := evalRVal_sound ok
    (.moveVar look init own permit)
  obtain ⟨frame', step, _⟩ := write_through (model _ _ _ member hw) (by simp) (.node .optional [])
  refine ⟨v, σ', frame', run, step, after, valid.replace (p := ⟨x, []⟩)
    (by simpa using permit) step, ?_, fresh⟩
  simp [evalRVal, Store.lookupSlot, hs, hw] at run
  obtain ⟨_, rfl⟩ := run
  intro y r z hr hz
  obtain ⟨⟨k, t⟩, hk, eq⟩ := List.mem_map.mp hr
  by_cases same : k = x
  · simp [same] at eq; obtain ⟨rfl, rfl⟩ := eq; contradiction
  · simp [same] at eq; obtain ⟨rfl, rfl⟩ := eq
    rw [disjoint_write H step (by simp [Path.overlap, Projection.key, Ne.symm same])]
    exact model _ _ _ hk hz

private theorem drop_payload (σ : Store) (v : Val) (a : Nat) :
    (σ.dropVal v).heap[a]?.map HeapCell.val = σ.heap[a]?.map HeapCell.val := by
  induction v generalizing σ with
  | pair x y ix iy => rw [Store.dropVal, ix, iy]
  | optSome _ ih => exact ih σ
  | boxPtr b =>
    by_cases same : b = a
    · subst b; simp [Store.dropVal, Store.freeHeapCell, Option.map_map, Function.comp_def]
    · simp [Store.dropVal, Store.freeHeapCell, List.getElem?_modify_ne _ _ same]
  | _ => rfl

/-- `dropVal` marks cells dead. Only use the payload equality for surviving
    slots; their *liveness* follows separately from the preserved StoreOk. -/
private theorem pop_observations (d : Nat) (σ : Store) :
    (∀ q ∈ (σ.popDepth d).slots, q ∈ σ.slots) ∧
    ∀ a : Nat, (σ.popDepth d).heap[a]?.map HeapCell.val = σ.heap[a]?.map HeapCell.val := by
  obtain ⟨slots, heap⟩ := σ
  cases slots with
  | nil => rw [Store.popDepth]; exact ⟨fun _ h => h, fun _ => rfl⟩
  | cons q rest =>
    obtain ⟨x, s⟩ := q
    rw [Store.popDepth]
    by_cases remove : s.depth ≥ d
    · simp only [remove, ↓reduceIte]
      let tail : Store := ⟨rest, heap⟩
      let next := match s.val with | some v => tail.dropVal v | none => tail
      have shorter : next.slots = rest := by
        unfold next; split <;> simp [dropVal_slots_eq, tail]
      have ih := pop_observations d next
      refine ⟨fun q hq => List.mem_cons_of_mem _ (shorter ▸ ih.1 q hq), ?_⟩
      intro a
      apply (ih.2 a).trans
      unfold next; split <;> simp [drop_payload, tail]
    · simp [remove]
termination_by σ.slots.length
decreasing_by cases hv : s.val <;> simp [dropVal_slots_eq]

/-- Reverse destruction preserves both views for all surviving roots. The
    shadow frame may keep garbage at popped indices; lookup must be typed. -/
theorem exit_scope {H frame d Γ Λ σ} (ok : StoreOk (d+1) Γ Λ σ)
    (model : Models H σ frame) (valid : Valid H frame Λ) :
    StoreOk d (Γ.popDepth (d+1)) (Λ.popAt (d+1)) (σ.popDepth (d+1)) ∧
    Valid H frame (Λ.popAt (d+1)) ∧ Models H (σ.popDepth (d+1)) frame := by
  refine ⟨popDepth_preserves_storeOk ok, valid.pop _, ?_⟩
  intro x s v m val
  obtain ⟨sub, same⟩ := pop_observations (d+1) σ
  rw [image_eq (x := v) (heap := σ.heap) (fun a _ => same a)]
  exact model x s v (sub _ m) val

end BunnyHopper.CoreO.Projected.HeapView
