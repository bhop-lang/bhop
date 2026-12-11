import BunnyHopper.CoreO.Safety

/-!
# Core-O: Full Statement & Block Preservation (Theorem O1)

Proves **Theorem O1** end-to-end (`coreO_stmt_sound`, `coreO_block_sound`, and
`coreO_e2e_sound`):
starting from any well-formed store `StoreOk d Γ Λ σ` (in particular the empty
initial store `emptyStoreOk`), executing any well-typed Core-O statement or
block never reaches `stuck` and preserves `StoreOk` (including **Corollary 1a:
`DropAtMostOnce`** and **Corollary 1b: `DeclOrderOutlives`**).
-/

namespace BunnyHopper.CoreO

/-! ### 1. Environment, Store, and Plain-Value Helpers -/

theorem emptyStoreOk : StoreOk 0 [] [] { slots := [], heap := [] } := by
  refine ⟨trivial, ?_, List.nodup_nil, trivial, ?_⟩
  · intro i c h; simp at h
  · constructor
    · intro _ hm; cases hm
    · intro _ hm; cases hm

/-- Plain values contain no `boxPtr` and no `refPtr`, so `ValOk` is completely
    independent of `σ`, `Γ`, `Λ`, and `holderDepth`. -/
theorem plain_valOk_indep {σ σ' Γ Γ' Λ Λ' d1 d2 v t}
    (hp : t.isPlain = true) (hv : ValOk σ Γ Λ d1 v t) :
    ValOk σ' Γ' Λ' d2 v t := by
  induction v generalizing t with
  | int _ => cases t <;> exact hv
  | bool _ => cases t <;> exact hv
  | boxPtr _ => cases t <;> simp [OTy.isPlain] at hp <;> cases hv
  | optNone => cases t <;> exact hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih (t := inner) hp hv
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb =>
          simp [OTy.isPlain] at hp
          exact ⟨iha hp.1 hv.1, ihb hp.2 hv.2⟩
      | _ => cases hv
  | refPtr _ _ => cases t <;> simp [OTy.isPlain] at hp <;> cases hv

/-- Storable (non-scoped) values contain no `refPtr`, so `ValOk` is independent
    of `slots`, `Γ`, `Λ`, and `holderDepth` (it depends only on `heap`). -/
theorem storable_valOk_indep_slots {heap slots1 slots2 Γ1 Γ2 Λ1 Λ2 d1 d2 v t}
    (hns : t.isScoped = false) (hv : ValOk { slots := slots1, heap } Γ1 Λ1 d1 v t) :
    ValOk { slots := slots2, heap } Γ2 Λ2 d2 v t := by
  induction v generalizing t with
  | int _ => cases t <;> exact hv
  | bool _ => cases t <;> exact hv
  | boxPtr addr =>
      cases t with
      | box inner =>
          obtain ⟨c, hh, hl, hd, ht, hp, hcv⟩ := hv
          exact ⟨c, hh, hl, hd, ht, hp, plain_valOk_indep hp hcv⟩
      | _ => cases hv
  | optNone => cases t <;> exact hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih (t := inner) hns hv
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb =>
          simp [OTy.isScoped] at hns
          exact ⟨iha hns.1 hv.1, ihb hns.2 hv.2⟩
      | _ => cases hv
  | refPtr _ _ => cases t <;> simp [OTy.isScoped] at hns <;> cases hv

theorem SlotsAligned.weakenDepth {d d' Γ slots}
    (ha : SlotsAligned d Γ slots) (hle : d ≤ d') :
    SlotsAligned d' Γ slots := by
  cases Γ with
  | nil => cases slots <;> exact ha
  | cons p grest =>
      cases slots with
      | nil => cases ha
      | cons q srest =>
          rcases ha with ⟨h1, h2, h3, h4, h5, h6, h7⟩
          exact ⟨h1, h2, h3, Nat.le_trans h4 hle, h5, h6, h7⟩

theorem slotsAligned_depth_le {d Γ slots x info}
    (ha : SlotsAligned d Γ slots) (hl : Γ.lookup x = some info) :
    info.depth ≤ d := by
  induction Γ generalizing d slots with
  | nil => simp [OEnv.lookup] at hl
  | cons p grest ih =>
      cases slots with
      | nil => cases ha
      | cons q srest =>
          rcases p with ⟨x0, info0⟩
          rcases q with ⟨y0, s0⟩
          rcases ha with ⟨_, _, _, hle, _, _, hrest⟩
          simp only [OEnv.lookup, List.find?] at hl
          by_cases hx : (x0 == x) = true
          · rw [hx] at hl; simp only [Option.map_some, Option.some.injEq] at hl
            subst hl; exact hle
          · have hxf : (x0 == x) = false := Bool.eq_false_iff.mpr hx
            rw [hxf] at hl
            exact Nat.le_trans (ih hrest hl) hle

theorem OEnv.lookup_setMoved_ne {Γ : OEnv} {x y : Nat} (hne : y ≠ x) :
    (Γ.setMoved x).lookup y = Γ.lookup y := by
  induction Γ with
  | nil => rfl
  | cons p rest ih =>
      rcases p with ⟨k, info⟩
      simp only [OEnv.setMoved, List.map_cons, OEnv.lookup, List.find?]
      by_cases hkx : (k == x) = true
      · have hkx' : k = x := beq_iff_eq.mp hkx
        subst hkx'
        have hky : (k == y) = false := beq_eq_false_iff_ne.mpr (Ne.symm hne)
        simp only [hkx, ↓reduceIte, hky]; exact ih
      · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
        simp only [hkxf, Bool.false_eq_true, ↓reduceIte]
        by_cases hky : (k == y) = true
        · simp only [hky]
        · have hkyf : (k == y) = false := Bool.eq_false_iff.mpr hky
          simp only [hkyf]; exact ih

theorem OEnv.lookup_setInit_ne {Γ : OEnv} {x y : Nat} (hne : y ≠ x) :
    (Γ.setInit x).lookup y = Γ.lookup y := by
  induction Γ with
  | nil => rfl
  | cons p rest ih =>
      rcases p with ⟨k, info⟩
      simp only [OEnv.setInit, List.map_cons, OEnv.lookup, List.find?]
      by_cases hkx : (k == x) = true
      · have hkx' : k = x := beq_iff_eq.mp hkx
        subst hkx'
        have hky : (k == y) = false := beq_eq_false_iff_ne.mpr (Ne.symm hne)
        simp only [hkx, ↓reduceIte, hky]; exact ih
      · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
        simp only [hkxf, Bool.false_eq_true, ↓reduceIte]
        by_cases hky : (k == y) = true
        · simp only [hky]
        · have hkyf : (k == y) = false := Bool.eq_false_iff.mpr hky
          simp only [hkyf]; exact ih

theorem Store.lookupSlot_updateSlot_ne {σ : Store} {x y : Nat} {f : Slot → Slot} (hne : y ≠ x) :
    (σ.updateSlot x f).lookupSlot y = σ.lookupSlot y := by
  unfold Store.lookupSlot Store.updateSlot
  dsimp only
  induction σ.slots with
  | nil => rfl
  | cons p rest ih =>
      rcases p with ⟨k, s0⟩
      simp only [List.map_cons, List.find?]
      by_cases hkx : (k == x) = true
      · have hkx' : k = x := beq_iff_eq.mp hkx
        subst hkx'
        have hky : (k == y) = false := beq_eq_false_iff_ne.mpr (Ne.symm hne)
        simp only [hkx, ↓reduceIte, hky]; exact ih
      · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
        simp only [hkxf, Bool.false_eq_true, ↓reduceIte]
        by_cases hky : (k == y) = true
        · simp only [hky]
        · have hkyf : (k == y) = false := Bool.eq_false_iff.mpr hky
          simp only [hkyf]; exact ih

theorem Store.lookupSlot_updateSlot_eq {σ : Store} {x : Nat} {s : Slot} {f : Slot → Slot}
    (hl : σ.lookupSlot x = some s) :
    (σ.updateSlot x f).lookupSlot x = some (f s) := by
  cases σ with | mk slots heap =>
  unfold Store.lookupSlot at hl ⊢
  unfold Store.updateSlot
  dsimp only at hl ⊢
  induction slots with
  | nil => simp at hl
  | cons p rest ih =>
      rcases p with ⟨k, s0⟩
      simp only [List.find?] at hl
      simp only [List.map_cons, List.find?]
      by_cases hkx : (k == x) = true
      · rw [hkx] at hl; simp only [Option.map_some, Option.some.injEq] at hl
        subst hl; simp only [hkx, ↓reduceIte, Option.map_some]
      · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
        rw [hkxf] at hl; simp only [hkxf, Bool.false_eq_true, ↓reduceIte]
        exact ih hl

/-! ### 2. `ValOk` and `AllValsOk` Monotonicity Lemmas -/

theorem ValOk.mono_depth {σ Γ Λ d1 d2 v t} (hle : d1 ≤ d2)
    (hv : ValOk σ Γ Λ d1 v t) : ValOk σ Γ Λ d2 v t := by
  induction v generalizing t with
  | int _ | bool _ | optNone | boxPtr _ => cases t <;> exact hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih hv
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb => exact ⟨iha hv.1, ihb hv.2⟩
      | _ => cases hv
  | refPtr loc isMut =>
      cases t with
      | ref isMut' inner =>
          obtain ⟨hm, ⟨l, hl, hown, hld⟩, locInfo, hloc, hinit, hdep, hty, hopt, hmut⟩ := hv
          exact ⟨hm, ⟨l, hl, hown, Nat.le_trans hld hle⟩, locInfo, hloc, hinit,
                 Nat.le_trans hdep hle, hty, hopt, hmut⟩
      | _ => cases hv

theorem ValOk.mono_loans {σ Γ Λ Λ' d v t}
    (hsub : ∀ l ∈ Λ, l ∈ Λ') (hv : ValOk σ Γ Λ d v t) :
    ValOk σ Γ Λ' d v t := by
  induction v generalizing t with
  | int _ | bool _ | optNone => cases t <;> exact hv
  | boxPtr _ =>
      cases t with
      | box inner =>
          obtain ⟨c, hh, hl, hd, ht, hp, hcv⟩ := hv
          exact ⟨c, hh, hl, hd, ht, hp, plain_valOk_indep hp hcv⟩
      | _ => cases hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih hv
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb => exact ⟨iha hv.1, ihb hv.2⟩
      | _ => cases hv
  | refPtr loc isMut =>
      cases t with
      | ref isMut' inner =>
          obtain ⟨hm, ⟨l, hl, hown, hld⟩, hrest⟩ := hv
          exact ⟨hm, ⟨l, hsub l hl, hown, hld⟩, hrest⟩
      | _ => cases hv

theorem AllValsOk.mono_loans {heap Γ slots Λ Λ'}
    (hsub : ∀ l ∈ Λ, l ∈ Λ') (ha : AllValsOk heap Γ slots Λ) :
    AllValsOk heap Γ slots Λ' := by
  induction Γ generalizing slots with
  | nil => cases slots <;> exact ha
  | cons p grest ih =>
      cases slots with
      | nil => exact ha
      | cons q srest =>
          exact ⟨fun v hv => ValOk.mono_loans hsub (ha.1 v hv), ih ha.2⟩

theorem ValOk.mono_alloc {σ Γ Λ d ty val v t}
    (hv : ValOk σ Γ Λ d v t) :
    ValOk (σ.allocHeap ty val).2 Γ Λ d v t := by
  induction v generalizing t with
  | int _ | bool _ | optNone => cases t <;> exact hv
  | boxPtr addr =>
      cases t with
      | box inner =>
          obtain ⟨c, hh, hl, hd, ht, hp, hcv⟩ := hv
          have hlt : addr < σ.heap.length := by
            unfold Store.lookupHeap at hh
            exact (List.getElem?_eq_some_iff.mp hh).1
          exact ⟨c, by rw [Store.lookupHeap_alloc_old σ ty val hlt]; exact hh,
                 hl, hd, ht, hp, plain_valOk_indep hp hcv⟩
      | _ => cases hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih hv
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb => exact ⟨iha hv.1, ihb hv.2⟩
      | _ => cases hv
  | refPtr loc isMut =>
      cases t with
      | ref isMut' inner => exact hv
      | _ => cases hv

theorem AllValsOk.mono_alloc {heap Γ slots Λ ty val}
    (ha : AllValsOk heap Γ slots Λ) :
    AllValsOk (heap ++ [{ ty, live := true, drops := 0, val := val }]) Γ slots Λ := by
  induction Γ generalizing slots with
  | nil => cases slots <;> exact ha
  | cons p grest ih =>
      cases slots with
      | nil => exact ha
      | cons q srest =>
          exact ⟨fun v hv => ValOk.mono_alloc (σ := { slots := srest, heap }) (ha.1 v hv), ih ha.2⟩

theorem ValOk.mono_freeHeap {σ Γ Λ d addr v t}
    (hnotin : addr ∉ Store.ownedAddrs v)
    (hv : ValOk σ Γ Λ d v t) :
    ValOk (σ.freeHeapCell addr) Γ Λ d v t := by
  induction v generalizing t with
  | int _ | bool _ | optNone => cases t <;> exact hv
  | boxPtr a =>
      cases t with
      | box inner =>
          have hne : a ≠ addr := by
            intro heq; subst heq; exact hnotin (List.mem_cons_self ..)
          obtain ⟨c, hh, hl, hd, ht, hp, hcv⟩ := hv
          simp only [ValOk, Store.lookupHeap, Store.freeHeapCell]
          unfold Store.lookupHeap at hh
          refine ⟨c, ?_, hl, hd, ht, hp, plain_valOk_indep hp hcv⟩
          simp [Ne.symm hne, hh]
      | _ => cases hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih hnotin hv
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb =>
          simp only [Store.ownedAddrs, List.mem_append, not_or] at hnotin
          exact ⟨iha hnotin.1 hv.1, ihb hnotin.2 hv.2⟩
      | _ => cases hv
  | refPtr loc isMut =>
      cases t with
      | ref isMut' inner => exact hv
      | _ => cases hv

theorem ValOk.mono_writeHeap {σ Γ Λ d addr n v t}
    (hcell : ∃ c, σ.lookupHeap addr = some c ∧ c.ty = .int)
    (hv : ValOk σ Γ Λ d v t) :
    ValOk (σ.writeHeap addr (.int n)) Γ Λ d v t := by
  induction v generalizing t with
  | int _ | bool _ | optNone => cases t <;> exact hv
  | boxPtr a =>
      cases t with
      | box inner =>
          obtain ⟨c, hh, hl, hd, ht, hp, hcv⟩ := hv
          simp only [ValOk, Store.lookupHeap, Store.writeHeap]
          unfold Store.lookupHeap at hh
          by_cases ha : a = addr
          · subst ha
            obtain ⟨c0, hh0, hty0⟩ := hcell
            unfold Store.lookupHeap at hh0
            rw [hh] at hh0; cases hh0
            refine ⟨{ c with val := .int n }, ?_, hl, hd, ht, hp, ?_⟩
            · simp [hh]
            · rw [← ht, hty0]; trivial
          · refine ⟨c, ?_, hl, hd, ht, hp, plain_valOk_indep hp hcv⟩
            simp [Ne.symm ha, hh]
      | _ => cases hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih hv
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb => exact ⟨iha hv.1, ihb hv.2⟩
      | _ => cases hv
  | refPtr loc isMut =>
      cases t with
      | ref isMut' inner => exact hv
      | _ => cases hv

theorem valOk_ownedAddrs_lt_heap {σ Γ Λ d v t} (hv : ValOk σ Γ Λ d v t) :
    ∀ a ∈ Store.ownedAddrs v, a < σ.heap.length := by
  induction v generalizing t with
  | int _ | bool _ | optNone | refPtr _ _ => intro a ha; cases ha
  | boxPtr addr =>
      cases t with
      | box inner =>
          intro a ha
          simp only [Store.ownedAddrs, List.mem_singleton] at ha
          subst ha
          obtain ⟨c, hh, _, _, _, _, _⟩ := hv
          unfold Store.lookupHeap at hh
          exact (List.getElem?_eq_some_iff.mp hh).1
      | _ => cases hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih hv
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb =>
          intro addr hm
          simp only [Store.ownedAddrs, List.mem_append] at hm
          rcases hm with h1 | h2
          · exact iha hv.1 addr h1
          · exact ihb hv.2 addr h2
      | _ => cases hv

theorem plain_ownedAddrs_nil {σ Γ Λ d v t} (hp : t.isPlain = true) (hv : ValOk σ Γ Λ d v t) :
    Store.ownedAddrs v = [] := by
  induction v generalizing t with
  | int _ | bool _ | optNone | refPtr _ _ => rfl
  | boxPtr _ => cases t <;> simp [OTy.isPlain] at hp <;> cases hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih (t := inner) hp hv
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb =>
          simp [OTy.isPlain] at hp
          simp [Store.ownedAddrs, iha hp.1 hv.1, ihb hp.2 hv.2]
      | _ => cases hv

theorem allValsOk_slotAddrs_lt_heap {heap Γ slots Λ} (ha : AllValsOk heap Γ slots Λ) :
    ∀ a ∈ slotAddrs slots, a < heap.length := by
  induction Γ generalizing slots with
  | nil =>
      cases slots with
      | nil => intro a hm; cases hm
      | cons _ _ => cases ha
  | cons p grest ih =>
      cases slots with
      | nil => cases ha
      | cons q srest =>
          rcases q with ⟨x, s⟩
          intro a hm
          simp only [slotAddrs] at hm
          cases hv : s.val with
          | none => rw [hv] at hm; exact ih ha.2 a hm
          | some v =>
              rw [hv] at hm
              rcases List.mem_append.mp hm with h1 | h2
              · exact valOk_ownedAddrs_lt_heap (ha.1 v hv) a h1
              · exact ih ha.2 a h2

/-! ### 3. `DropAtMostOnce` & `dropVal` Preservation -/

theorem allocHeap_dropOnce {σ : Store} {ty : OTy} {v : Val}
    (hd : σ.DropAtMostOnce) : (σ.allocHeap ty v).2.DropAtMostOnce := by
  intro i c hc
  unfold Store.allocHeap at hc
  dsimp only at hc
  by_cases hlt : i < σ.heap.length
  · rw [List.getElem?_append_left hlt] at hc
    exact hd i c hc
  · have hge : σ.heap.length ≤ i := Nat.le_of_not_lt hlt
    rw [List.getElem?_append_right hge] at hc
    cases hi : i - σ.heap.length with
    | zero =>
        rw [hi] at hc; simp at hc; subst hc
        exact ⟨Nat.zero_le 1, by simp⟩
    | succ k => rw [hi] at hc; simp at hc

theorem writeHeap_dropOnce {σ : Store} {addr : Nat} {v : Val}
    (hd : σ.DropAtMostOnce) : (σ.writeHeap addr v).DropAtMostOnce := by
  intro i c hc
  unfold Store.writeHeap at hc
  dsimp only at hc
  rw [List.getElem?_modify] at hc
  by_cases heq : addr = i
  · subst heq
    simp only [↓reduceIte] at hc
    cases h0 : σ.heap[addr]? with
    | none => rw [h0] at hc; cases hc
    | some c0 =>
        rw [h0] at hc; simp at hc; subst hc
        exact hd addr c0 h0
  · simp [heq] at hc
    exact hd i c hc

theorem freeHeapCell_dropOnce {σ : Store} {addr : Nat} {c0 : HeapCell}
    (hd : σ.DropAtMostOnce) (hcell : σ.lookupHeap addr = some c0) (hdrops : c0.drops = 0) :
    (σ.freeHeapCell addr).DropAtMostOnce := by
  intro i c hc
  unfold Store.freeHeapCell at hc
  dsimp only at hc
  rw [List.getElem?_modify] at hc
  by_cases heq : addr = i
  · subst heq
    unfold Store.lookupHeap at hcell
    simp [hcell] at hc
    subst hc
    simp [hdrops]
  · simp [heq] at hc
    exact hd i c hc

theorem dropVal_slots_eq (σ : Store) (v : Val) : (σ.dropVal v).slots = σ.slots := by
  induction v generalizing σ with
  | int _ | bool _ | optNone | refPtr _ _ | boxPtr _ => rfl
  | optSome _ ih => exact ih σ
  | pair _ _ iha ihb => rw [Store.dropVal, iha, ihb]

theorem dropVal_preserves_valOk {σ Γ Λ d a ta b}
    (hdisj : ∀ z ∈ Store.ownedAddrs a, ∀ w ∈ Store.ownedAddrs b, z ≠ w)
    (hva : ValOk σ Γ Λ d a ta) :
    ValOk (σ.dropVal b) Γ Λ d a ta := by
  induction b generalizing σ with
  | int _ | bool _ | optNone | refPtr _ _ => exact hva
  | boxPtr addr =>
      have hnotA : addr ∉ Store.ownedAddrs a :=
        fun hm => hdisj addr hm addr (List.mem_cons_self ..) rfl
      exact ValOk.mono_freeHeap hnotA hva
  | optSome u ih => exact ih hdisj hva
  | pair x y ihx ihy =>
      have h1 : ∀ z ∈ Store.ownedAddrs a, ∀ w ∈ Store.ownedAddrs y, z ≠ w :=
        fun z hz w hw => hdisj z hz w (List.mem_append_right _ hw)
      have h2 : ∀ z ∈ Store.ownedAddrs a, ∀ w ∈ Store.ownedAddrs x, z ≠ w :=
        fun z hz w hw => hdisj z hz w (List.mem_append_left _ hw)
      exact ihx h2 (ihy h1 hva)

theorem dropVal_preserves {σ Γ Λ d v t}
    (hd : σ.DropAtMostOnce)
    (hv : ValOk σ Γ Λ d v t)
    (hnodup : (Store.ownedAddrs v).Nodup)
    (hdisj : ∀ a ∈ Store.ownedAddrs v, a ∉ slotAddrs σ.slots)
    (halls : AllValsOk σ.heap Γ σ.slots Λ) :
    (σ.dropVal v).DropAtMostOnce ∧ AllValsOk (σ.dropVal v).heap Γ σ.slots Λ := by
  induction v generalizing σ t with
  | int _ | bool _ | optNone | refPtr _ _ => exact ⟨hd, halls⟩
  | boxPtr addr =>
      cases t with
      | box inner =>
          obtain ⟨c, hh, hl, hdrops, ht, hp, hcv⟩ := hv
          have hnot : addr ∉ slotAddrs σ.slots := hdisj addr (List.mem_cons_self ..)
          refine ⟨freeHeapCell_dropOnce hd hh hdrops, ?_⟩
          clear hl ht hp hcv hh hdrops hnodup hdisj hd c
          cases σ with | mk slots heap =>
          induction Γ generalizing slots with
          | nil => cases slots <;> exact halls
          | cons p grest ih =>
              cases slots with
              | nil => exact halls
              | cons q srest =>
                  rcases q with ⟨x, s⟩
                  simp only [slotAddrs] at hnot
                  refine ⟨?_, ?_⟩
                  · intro w hw
                    rw [hw] at hnot
                    have hnotW : addr ∉ Store.ownedAddrs w :=
                      fun hm => hnot (List.mem_append_left _ hm)
                    exact ValOk.mono_freeHeap (σ := { slots := srest, heap }) hnotW (halls.1 w hw)
                  · apply ih (slots := srest) halls.2
                    cases hs : s.val with
                    | none => rw [hs] at hnot; exact hnot
                    | some w => rw [hs] at hnot; exact fun hm => hnot (List.mem_append_right _ hm)
      | _ => cases hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih hd hv hnodup hdisj halls
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb =>
          simp only [Store.ownedAddrs, List.nodup_append] at hnodup
          rcases hnodup with ⟨hna, hnb, hab⟩
          have hdisjA : ∀ x ∈ Store.ownedAddrs a, x ∉ slotAddrs σ.slots :=
            fun x hx => hdisj x (List.mem_append_left _ hx)
          have hdisjB : ∀ x ∈ Store.ownedAddrs b, x ∉ slotAddrs σ.slots :=
            fun x hx => hdisj x (List.mem_append_right _ hx)
          obtain ⟨hd1, halls1⟩ := ihb hd hv.2 hnb hdisjB halls
          have hva1 : ValOk (σ.dropVal b) Γ Λ d a ta := dropVal_preserves_valOk hab hv.1
          have hdisjA' : ∀ x ∈ Store.ownedAddrs a, x ∉ slotAddrs (σ.dropVal b).slots := by
            rw [dropVal_slots_eq]; exact hdisjA
          have halls1' : AllValsOk (σ.dropVal b).heap Γ (σ.dropVal b).slots Λ := by
            rw [dropVal_slots_eq]; exact halls1
          obtain ⟨hd2, halls2⟩ := iha hd1 hva1 hna hdisjA' halls1'
          rw [dropVal_slots_eq] at halls2
          exact ⟨hd2, halls2⟩
      | _ => cases hv

/-! ### 4. Lexical Block Exit (`popDepth` + `popAt`) Preservation -/

theorem allValsOk_popAt {d heap Γ slots Λ}
    (ha : SlotsAligned d Γ slots)
    (halls : AllValsOk heap Γ slots Λ) :
    AllValsOk heap Γ slots (Λ.popAt (d + 1)) := by
  induction Γ generalizing d slots with
  | nil => cases slots <;> exact halls
  | cons p grest ih =>
      cases slots with
      | nil => exact halls
      | cons q srest =>
          rcases p with ⟨x, info⟩
          rcases q with ⟨y, s⟩
          rcases ha with ⟨_, _, hdep, hle, _, _, hrest⟩
          refine ⟨fun v hv => popAt_preserves_outer_valOk (by rw [← hdep]; exact hle) (halls.1 v hv), ?_⟩
          exact ih (SlotsAligned.weakenDepth hrest hle) halls.2

private theorem popDepth_aux {d Γ slots heap Λ}
    (halign : SlotsAligned (d + 1) Γ slots)
    (hdrop : ({ slots, heap } : Store).DropAtMostOnce)
    (huniq : UniqueBoxes { slots, heap })
    (hvals : AllValsOk heap Γ slots Λ)
    (hloansPop : LoansOk d Γ (Λ.popAt (d + 1))) :
    StoreOk d (Γ.popDepth (d + 1)) (Λ.popAt (d + 1)) (({ slots, heap } : Store).popDepth (d + 1)) := by
  induction Γ generalizing slots heap with
  | nil =>
      cases slots with
      | nil =>
          simp only [OEnv.popDepth, Store.popDepth]
          exact ⟨trivial, hdrop, List.nodup_nil, trivial, hloansPop⟩
      | cons _ _ => exact False.elim halign
  | cons p grest ih =>
      cases slots with
      | nil => exact False.elim halign
      | cons q srest =>
          rcases p with ⟨x, info⟩
          rcases q with ⟨y, s⟩
          rcases halign with ⟨hxy, hty, hdep, hle, hfresh, hinit, hrest⟩
          subst hxy
          by_cases hge : info.depth ≥ d + 1
          · have hsge : s.depth ≥ d + 1 := by rw [← hdep]; exact hge
            simp only [OEnv.popDepth, hge, ↓reduceIte]
            rw [Store.popDepth]
            simp only [hsge, ↓reduceIte]
            have hloansRest : LoansOk d grest (Λ.popAt (d + 1)) := by
              refine ⟨LoanStack.popAt_bounded, ?_⟩
              intro l hl
              obtain ⟨lInfo, hlLook, hlInit, hlDep⟩ := hloansPop.2 l hl
              have hlLe : l.depth ≤ d := hloansPop.1 l hl
              have hne : x ≠ l.owner := by
                intro heq; subst heq
                simp only [OEnv.lookup, List.find?, beq_self_eq_true, Option.map_some,
                           Option.some.injEq] at hlLook
                subst hlLook; omega
              simp only [OEnv.lookup, List.find?, beq_eq_false_iff_ne.mpr hne] at hlLook
              exact ⟨lInfo, hlLook, hlInit, hlDep⟩
            have halignRest : SlotsAligned (d + 1) grest srest :=
              SlotsAligned.weakenDepth hrest hle
            cases hsv : s.val with
            | none =>
                have huniqRest : UniqueBoxes { slots := srest, heap } := by
                  simpa [UniqueBoxes, slotAddrs, hsv] using huniq
                exact ih halignRest hdrop huniqRest hvals.2 hloansRest
            | some v =>
                have huniq' : (Store.ownedAddrs v ++ slotAddrs srest).Nodup := by
                  simpa [UniqueBoxes, slotAddrs, hsv] using huniq
                rw [List.nodup_append] at huniq'
                rcases huniq' with ⟨hnv, hns, hdisj⟩
                have hdisj' : ∀ a ∈ Store.ownedAddrs v, a ∉ slotAddrs srest :=
                  fun a ha hm => hdisj a ha a hm rfl
                obtain ⟨hd', halls'⟩ :=
                  dropVal_preserves (σ := { slots := srest, heap }) hdrop (hvals.1 v hsv) hnv hdisj' hvals.2
                have hslotsEq : ({ slots := srest, heap } : Store).dropVal v =
                    { slots := srest, heap := (({ slots := srest, heap } : Store).dropVal v).heap } := by
                  have hs := dropVal_slots_eq { slots := srest, heap } v
                  cases hdv : ({ slots := srest, heap } : Store).dropVal v with
                  | mk sl hp => simp [hdv] at hs; subst hs; rfl
                dsimp only
                rw [hslotsEq] at hd' ⊢
                exact ih halignRest hd' hns halls' hloansRest
          · have hlt : info.depth ≤ d := by omega
            have hsle : ¬(s.depth ≥ d + 1) := by rw [← hdep]; omega
            simp only [OEnv.popDepth, hge, ↓reduceIte]
            rw [Store.popDepth]
            simp only [hsle, ↓reduceIte]
            have halignD : SlotsAligned d ((x, info) :: grest) ((x, s) :: srest) :=
              ⟨rfl, hty, hdep, hlt, hfresh, hinit, hrest⟩
            exact ⟨halignD, hdrop, huniq, allValsOk_popAt halignD hvals, hloansPop⟩

/-- **Lexical Block Exit Preservation (`spec 7.8, 7.10`):**
    Exiting a block of depth `d + 1` destroys all locals declared at depth `≥ d + 1`
    in reverse declaration order and pops loans at depth `≥ d + 1`, preserving
    `StoreOk d` (including `DropAtMostOnce` and `DeclOrderOutlives`). -/
theorem popDepth_preserves_storeOk {d Γ Λ σ}
    (hok : StoreOk (d + 1) Γ Λ σ) :
    StoreOk d (Γ.popDepth (d + 1)) (Λ.popAt (d + 1)) (σ.popDepth (d + 1)) := by
  cases σ with | mk slots heap =>
  refine popDepth_aux hok.aligned hok.dropOnce hok.uniqueBoxes hok.valsOk ?_
  refine ⟨LoanStack.popAt_bounded, ?_⟩
  intro l hl
  exact hok.loansOk.2 l (LoanStack.mem_popAt_iff.mp hl).1

/-! ### 5. Move & Update Slot Helpers -/

theorem ValOk.mono_setMoved {σ Γ Λ d x v t}
    (hwrite : Λ.canWrite x = true)
    (hv : ValOk σ Γ Λ d v t) :
    ValOk (σ.updateSlot x (fun s0 => { s0 with val := none })) (Γ.setMoved x) Λ d v t := by
  have hnoLoan : ∀ l ∈ Λ, l.owner ≠ x := by
    simp only [LoanStack.canWrite, LoanStack.hasAnyLoan, Bool.not_eq_true',
               List.any_eq_false, beq_iff_eq] at hwrite
    exact hwrite
  induction v generalizing t with
  | int _ | bool _ | optNone => cases t <;> exact hv
  | boxPtr _ =>
      cases t with
      | box inner =>
          obtain ⟨c, hh, hl, hd, ht, hp, hcv⟩ := hv
          exact ⟨c, hh, hl, hd, ht, hp, plain_valOk_indep hp hcv⟩
      | _ => cases hv
  | optSome u ih =>
      cases t with
      | opt inner => exact ih hv
      | _ => cases hv
  | pair a b iha ihb =>
      cases t with
      | pair ta tb => exact ⟨iha hv.1, ihb hv.2⟩
      | _ => cases hv
  | refPtr loc isMut =>
      cases t with
      | ref isMut' inner =>
          obtain ⟨hm, ⟨l, hl, hown, hld⟩, locInfo, hloc, hinit, hdep, hty, hopt, hmut⟩ := hv
          have hne : loc ≠ x := by rw [← hown]; exact hnoLoan l hl
          refine ⟨hm, ⟨l, hl, hown, hld⟩, locInfo, ?_, hinit, hdep, hty, ?_, hmut⟩
          · rw [OEnv.lookup_setMoved_ne hne]; exact hloc
          · intro ho
            obtain ⟨ts, tv, hts, htv⟩ := hopt ho
            exact ⟨ts, tv, by rw [Store.lookupSlot_updateSlot_ne hne]; exact hts, htv⟩
      | _ => cases hv

theorem setMoved_slotsAligned {d Γ slots x}
    (ha : SlotsAligned d Γ slots) :
    SlotsAligned d (Γ.setMoved x) (slots.map (fun p => if p.1 == x then (p.1, { p.2 with val := none }) else p)) := by
  induction Γ generalizing d slots with
  | nil => cases slots <;> exact ha
  | cons p grest ih =>
      cases slots with
      | nil => cases ha
      | cons q srest =>
          rcases p with ⟨x0, info0⟩
          rcases q with ⟨y0, s0⟩
          rcases ha with ⟨hxy, hty, hdep, hle, hfresh, hinit, hrest⟩
          subst hxy
          simp only [OEnv.setMoved, List.map_cons]
          by_cases hx : (x0 == x) = true
          · simp only [hx, ↓reduceIte]
            refine ⟨rfl, hty, hdep, hle, ?_, ?_, ih hrest⟩
            · intro info2 hl2
              have hne : x0 ≠ x → False := fun h => by simp [beq_eq_false_iff_ne.mpr h] at hx
              have hxEq : x0 = x := beq_iff_eq.mp hx
              subst hxEq
              -- grest has no entry for x0, so setMoved grest x0 also has none
              have hnone : ∀ (g : OEnv), (∀ i2, OEnv.lookup g x0 = some i2 → False) →
                  ∀ i2, OEnv.lookup (g.setMoved x0) x0 = some i2 → False := by
                intro g hg i2 h2
                induction g with
                | nil => simp [OEnv.setMoved, OEnv.lookup] at h2
                | cons r gr ihr =>
                    rcases r with ⟨k, ik⟩
                    simp only [OEnv.setMoved, List.map_cons, OEnv.lookup, List.find?] at h2
                    by_cases hkx : (k == x0) = true
                    · simp only [OEnv.lookup, List.find?, hkx, Option.map_some] at hg
                      exact hg ik rfl
                    · have hkxf : (k == x0) = false := Bool.eq_false_iff.mpr hkx
                      simp only [hkxf, Bool.false_eq_true, ↓reduceIte] at h2
                      exact ihr (fun j hj => hg j (by simp only [OEnv.lookup, List.find?, hkxf]; exact hj)) h2
              exact hnone grest hfresh info2 hl2
            · intro h; cases h
          · have hxf : (x0 == x) = false := Bool.eq_false_iff.mpr hx
            have hne : x0 ≠ x := beq_eq_false_iff_ne.mp hxf
            simp only [hxf, Bool.false_eq_true, ↓reduceIte]
            refine ⟨rfl, hty, hdep, hle, ?_, hinit, ih hrest⟩
            intro info2 hl2
            have hl2' : OEnv.lookup (OEnv.setMoved grest x) x0 = some info2 := hl2
            rw [OEnv.lookup_setMoved_ne hne] at hl2'
            exact hfresh info2 hl2'

theorem setMoved_allValsOk {heap Γ slots Λ x}
    (hwrite : Λ.canWrite x = true)
    (halls : AllValsOk heap Γ slots Λ) :
    AllValsOk heap (Γ.setMoved x)
      (slots.map (fun p => if p.1 == x then (p.1, { p.2 with val := none }) else p)) Λ := by
  induction Γ generalizing slots with
  | nil => cases slots <;> exact halls
  | cons p grest ih =>
      cases slots with
      | nil => exact halls
      | cons q srest =>
          rcases p with ⟨x0, info0⟩
          rcases q with ⟨y0, s0⟩
          simp only [OEnv.setMoved, List.map_cons]
          by_cases hx : (y0 == x) = true
          · by_cases hx0 : (x0 == x) = true
            · simp only [hx, hx0, ↓reduceIte]
              exact ⟨(fun _ hv => by cases hv), ih halls.2⟩
            · simp only [hx, hx0, Bool.false_eq_true, ↓reduceIte]
              exact ⟨(fun _ hv => by cases hv), ih halls.2⟩
          · have hxf : (y0 == x) = false := Bool.eq_false_iff.mpr hx
            by_cases hx0 : (x0 == x) = true
            · simp only [hxf, hx0, Bool.false_eq_true, ↓reduceIte]
              refine ⟨fun v hv => ValOk.mono_setMoved (σ := { slots := srest, heap }) hwrite (halls.1 v hv), ih halls.2⟩
            · simp only [hxf, hx0, Bool.false_eq_true, ↓reduceIte]
              refine ⟨fun v hv => ValOk.mono_setMoved (σ := { slots := srest, heap }) hwrite (halls.1 v hv), ih halls.2⟩

theorem setMoved_uniqueBoxes {d Γ slots x info s v}
    (halign : SlotsAligned d Γ slots)
    (hlook : Γ.lookup x = some info)
    (hfind : (slots.find? (fun p => p.1 == x)).map Prod.snd = some s)
    (hsv : s.val = some v)
    (huniq : (slotAddrs slots).Nodup) :
    let slots' := slots.map (fun p => if p.1 == x then (p.1, { p.2 with val := none }) else p)
    (slotAddrs slots').Nodup ∧
    (∀ a ∈ Store.ownedAddrs v, a ∉ slotAddrs slots') ∧
    (Store.ownedAddrs v).Nodup := by
  induction Γ generalizing d slots with
  | nil => simp [OEnv.lookup] at hlook
  | cons p grest ih =>
      cases slots with
      | nil => cases halign
      | cons q srest =>
          rcases p with ⟨x0, info0⟩
          rcases q with ⟨y0, s0⟩
          rcases halign with ⟨hxy, _, _, _, hfresh, _, hrest⟩
          subst hxy
          simp only [OEnv.lookup, List.find?] at hlook
          simp only [List.find?] at hfind
          by_cases hx : (x0 == x) = true
          · have hxEq : x0 = x := beq_iff_eq.mp hx
            subst hxEq
            simp only [hx, Option.map_some, Option.some.injEq] at hfind
            subst hfind
            -- No other slot in `srest` has key `x0`, so `map` is the identity on `srest`!
            have hmapId : srest.map (fun p => if p.1 == x0 then (p.1, { p.2 with val := none }) else p) = srest := by
              clear hlook huniq hsv ih
              have go : ∀ (d0 : Nat) (g : OEnv) (sl : List (Nat × Slot)),
                  (∀ i2, OEnv.lookup g x0 = some i2 → False) →
                  SlotsAligned d0 g sl →
                  sl.map (fun p => if p.1 == x0 then (p.1, { p.2 with val := none }) else p) = sl := by
                intro d0 g
                induction g generalizing d0 with
                | nil =>
                    intro sl _ ha
                    cases sl with
                    | nil => rfl
                    | cons _ _ => cases ha
                | cons r gr ihr =>
                    intro sl hfr ha
                    cases sl with
                    | nil => cases ha
                    | cons u sr =>
                        rcases r with ⟨k, ik⟩
                        rcases u with ⟨k2, su⟩
                        rcases ha with ⟨hk, _, _, _, _, _, hr2⟩
                        subst hk
                        cases hkx : (k == x0) with
                        | true =>
                            exact False.elim (hfr ik (by simp [OEnv.lookup, List.find?, hkx]))
                        | false =>
                            simp only [List.map_cons, hkx, Bool.false_eq_true, ↓reduceIte]
                            have hfr' : ∀ i2, OEnv.lookup gr x0 = some i2 → False :=
                              fun i2 h2 => hfr i2 (by simp only [OEnv.lookup, List.find?, hkx]; exact h2)
                            rw [ihr ik.depth sr hfr' hr2]
              exact go info0.depth grest srest hfresh hrest
            simp only [List.map_cons, hx, ↓reduceIte, hmapId, slotAddrs]
            simp only [slotAddrs, hsv, List.nodup_append] at huniq
            rcases huniq with ⟨hnv, hns, hdisj⟩
            exact ⟨hns, fun a ha hm => hdisj a ha a hm rfl, hnv⟩
          · have hxf : (x0 == x) = false := Bool.eq_false_iff.mpr hx
            rw [hxf] at hlook hfind
            simp only [List.map_cons, hxf, Bool.false_eq_true, ↓reduceIte, slotAddrs]
            cases hs0 : s0.val with
            | none =>
                simp only [slotAddrs, hs0] at huniq
                exact ih hrest hlook hfind huniq
            | some v0 =>
                simp only [slotAddrs, hs0, List.nodup_append] at huniq
                rcases huniq with ⟨hn0, hns, hdisj0⟩
                obtain ⟨hn', hdisjV, hnV⟩ := ih hrest hlook hfind hns
                -- Every address in `slotAddrs srest'` is a subset of `slotAddrs srest`
                have hsub : ∀ a ∈ slotAddrs (srest.map (fun p => if p.1 == x then (p.1, { p.2 with val := none }) else p)),
                    a ∈ slotAddrs srest := by
                  clear hrest hlook hfind hn0 hns hdisj0 hn' hdisjV hnV
                  induction srest with
                  | nil => intro a ha; cases ha
                  | cons u sr ihs =>
                      rcases u with ⟨k, su⟩
                      intro a ha
                      simp only [List.map_cons] at ha
                      by_cases hkx : (k == x) = true
                      · simp only [hkx, ↓reduceIte, slotAddrs] at ha
                        simp only [slotAddrs]
                        cases hsu : su.val with
                        | none => exact ihs a ha
                        | some vu => exact List.mem_append_right _ (ihs a ha)
                      · simp only [hkx, Bool.false_eq_true, ↓reduceIte, slotAddrs] at ha
                        simp only [slotAddrs]
                        cases hsu : su.val with
                        | none => rw [hsu] at ha; exact ihs a ha
                        | some vu =>
                            rw [hsu] at ha
                            rcases List.mem_append.mp ha with h1 | h2
                            · exact List.mem_append_left _ h1
                            · exact List.mem_append_right _ (ihs a h2)
                -- Also `ownedAddrs v ⊆ slotAddrs srest`
                have hvSub : ∀ a ∈ Store.ownedAddrs v, a ∈ slotAddrs srest := by
                  clear hrest hlook hn0 hns hdisj0 hn' hdisjV hnV hsub
                  induction srest with
                  | nil => simp [List.find?] at hfind
                  | cons u sr ihs =>
                      rcases u with ⟨k, su⟩
                      simp only [List.find?] at hfind
                      by_cases hkx : (k == x) = true
                      · rw [hkx] at hfind; simp only [Option.map_some, Option.some.injEq] at hfind
                        subst hfind
                        intro a ha
                        simp only [slotAddrs, hsv]
                        exact List.mem_append_left _ ha
                      · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
                        rw [hkxf] at hfind
                        intro a ha
                        simp only [slotAddrs]
                        cases hsu : su.val with
                        | none => exact ihs hfind a ha
                        | some vu => exact List.mem_append_right _ (ihs hfind a ha)
                refine ⟨?_, ?_, hnV⟩
                · rw [List.nodup_append]
                  exact ⟨hn0, hn', fun a ha b hb => hdisj0 a ha b (hsub b hb)⟩
                · intro a ha hm
                  rcases List.mem_append.mp hm with h1 | h2
                  · exact hdisj0 a h1 a (hvSub a ha) rfl
                  · exact hdisjV a ha h2

/-! ### 6. RValue Soundness (`evalRVal_sound`) -/

theorem OTy.ne_opt_self (t : OTy) : t ≠ .opt t := by
  intro h; cases h

theorem evalRVal_sound {d Γ Λ σ r t Γ' Λ'}
    (hok : StoreOk d Γ Λ σ) (hr : RValOk Γ Λ d r t Γ' Λ') :
    ∃ v σ', evalRVal σ r = .ok v σ' ∧
      StoreOk d Γ' Λ' σ' ∧
      ValOk σ' Γ' Λ' d v t ∧
      (∀ a ∈ Store.ownedAddrs v, a ∉ slotAddrs σ'.slots) ∧
      (Store.ownedAddrs v).Nodup := by
  cases hr with
  | intLit => exact ⟨.int _, σ, rfl, hok, trivial, (fun _ h => by cases h), List.nodup_nil⟩
  | boolLit => exact ⟨.bool _, σ, rfl, hok, trivial, (fun _ h => by cases h), List.nodup_nil⟩
  | copyVar hlook hinit hplain _ =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty] at hvok
          have hnil := plain_ownedAddrs_nil hplain hvok
          exact ⟨v, σ, by simp [evalRVal, Store.lookupSlot, hfind, hv], hok,
                 plain_valOk_indep hplain hvok,
                 (by rw [hnil]; intro _ h; cases h), by rw [hnil]; exact List.nodup_nil⟩
  | @moveVar x info hlook hinit hnotScoped hwrite =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty] at hvok
          obtain ⟨huniq', hdisjV, hnV⟩ :=
            setMoved_uniqueBoxes hok.aligned hlook hfind hv hok.uniqueBoxes
          have hloans' : LoansOk d (Γ.setMoved x) Λ := by
            refine ⟨hok.loansOk.1, ?_⟩
            intro l hl
            obtain ⟨lInfo, hll, hli, hld⟩ := hok.loansOk.2 l hl
            have hnoLoan : ∀ l' ∈ Λ, l'.owner ≠ x := by
              simp only [LoanStack.canWrite, LoanStack.hasAnyLoan, Bool.not_eq_true',
                         List.any_eq_false, beq_iff_eq] at hwrite
              exact hwrite
            have hne : l.owner ≠ x := hnoLoan l hl
            exact ⟨lInfo, by rw [OEnv.lookup_setMoved_ne hne]; exact hll, hli, hld⟩
          let σ' := σ.updateSlot x (fun s0 => { s0 with val := none })
          have hok' : StoreOk d (Γ.setMoved x) Λ σ' :=
            ⟨setMoved_slotsAligned hok.aligned, hok.dropOnce, huniq',
             setMoved_allValsOk hwrite hok.valsOk, hloans'⟩
          exact ⟨v, σ', by simp [evalRVal, Store.lookupSlot, hfind, hv, σ'], hok',
                 storable_valOk_indep_slots hnotScoped hvok, hdisjV, hnV⟩
  | @boxNew _ info hlook hinit hplain _ =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty] at hvok
          let alloc := σ.allocHeap s.ty v
          have hok' : StoreOk d Γ Λ alloc.2 :=
            ⟨hok.aligned, allocHeap_dropOnce hok.dropOnce, hok.uniqueBoxes,
             AllValsOk.mono_alloc hok.valsOk, hok.loansOk⟩
          have hvalNew : ValOk alloc.2 Γ Λ d (.boxPtr alloc.1) (.box info.ty) := by
            refine ⟨{ ty := s.ty, live := true, drops := 0, val := v },
                    Store.lookupHeap_alloc_new σ s.ty v, rfl, rfl, hsty.symm, hplain,
                    plain_valOk_indep hplain hvok⟩
          have hfreshAddr : alloc.1 ∉ slotAddrs alloc.2.slots := by
            intro hm
            have hlt := allValsOk_slotAddrs_lt_heap hok.valsOk alloc.1 hm
            exact Nat.lt_irrefl _ hlt
          exact ⟨.boxPtr alloc.1, alloc.2,
                 by simp [evalRVal, Store.lookupSlot, hfind, hv, alloc],
                 hok', hvalNew,
                 (fun a ha => by simp [Store.ownedAddrs] at ha; subst ha; exact hfreshAddr),
                 by simp [Store.ownedAddrs]⟩
  | readDerefRef hlook hinit hty hplain _ =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          have hsty' := hsty.symm.trans hty
          rw [← hsty, hty] at hvok
          cases v with
          | refPtr loc isMut =>
              obtain ⟨_, _, locInfo, hloc, hlocInit, _, hlocTy, hlocOpt, _⟩ := hvok
              obtain ⟨ts, htfind, htsty, _, htis, htmem⟩ := aligned_lookup hok.aligned hloc
              have htsome := htis hlocInit
              rcases hlocTy with hEq | hOpt
              · have htsEq : (ts.ty == t) = true := by rw [← htsty, hEq]; simp
                cases htv : ts.val with
                | none => simp [htv] at htsome
                | some tv =>
                    have htvok := allValsOk_mem hok.aligned hok.valsOk htmem htv
                    rw [← htsty, hEq] at htvok
                    have hnil := plain_ownedAddrs_nil hplain htvok
                    exact ⟨tv, σ, by simp [evalRVal, Store.lookupSlot, hfind, hsty', hv, htfind, htsEq, htv],
                           hok, plain_valOk_indep hplain htvok,
                           (by rw [hnil]; intro _ h; cases h), by rw [hnil]; exact List.nodup_nil⟩
              · obtain ⟨ts0, tv, hts0, htv0⟩ := hlocOpt hOpt
                unfold Store.lookupSlot at hts0
                rw [htfind] at hts0; cases hts0
                have htsNe : (ts.ty == t) = false := by
                  rw [← htsty, hOpt]
                  exact beq_eq_false_iff_ne.mpr (Ne.symm (OTy.ne_opt_self t))
                have htvok := allValsOk_mem hok.aligned hok.valsOk htmem htv0
                rw [← htsty, hOpt] at htvok
                have hnil := plain_ownedAddrs_nil hplain htvok
                exact ⟨tv, σ, by simp [evalRVal, Store.lookupSlot, hfind, hsty', hv, htfind, htsNe, htv0],
                       hok, plain_valOk_indep hplain htvok,
                       (by rw [hnil]; intro _ h; cases h), by rw [hnil]; exact List.nodup_nil⟩
          | _ => cases hvok
  | readDerefBox hlook hinit hty hplain _ =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          have hsty' := hsty.symm.trans hty
          rw [← hsty, hty] at hvok
          cases v with
          | boxPtr addr =>
              obtain ⟨c, hh, hl, _, _, _, hcv⟩ := hvok
              have hnil := plain_ownedAddrs_nil hplain hcv
              exact ⟨c.val, σ, by simp [evalRVal, Store.lookupSlot, hfind, hsty', hv, hh, hl],
                     hok, plain_valOk_indep hplain hcv,
                     (by rw [hnil]; intro _ h; cases h), by rw [hnil]; exact List.nodup_nil⟩
          | _ => cases hvok
  | @borrowRead x info hlook hinit _ _ =>
      obtain ⟨s, hfind, _, _, his, _⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          let l : Loan := { owner := x, isMut := false, depth := d }
          have hdep : info.depth ≤ d := slotsAligned_depth_le hok.aligned hlook
          have hok' : StoreOk d Γ (l :: Λ) σ :=
            ⟨hok.aligned, hok.dropOnce, hok.uniqueBoxes,
             AllValsOk.mono_loans (fun _ hm => List.mem_cons_of_mem _ hm) hok.valsOk,
             ⟨LoanStack.push_bounded hok.loansOk.1, fun l' hl' => by
                rcases List.mem_cons.mp hl' with rfl | hm
                · exact ⟨info, hlook, hinit, hdep⟩
                · exact hok.loansOk.2 l' hm⟩⟩
          have hvalNew : ValOk σ Γ (l :: Λ) d (.refPtr x false) (.ref false info.ty) :=
            ⟨rfl, ⟨l, List.mem_cons_self .., rfl, Nat.le_refl d⟩,
             info, hlook, hinit, hdep, Or.inl rfl,
             fun ho => False.elim (OTy.ne_opt_self info.ty ho),
             fun h => by cases h⟩
          exact ⟨.refPtr x false, σ, by simp [evalRVal, Store.lookupSlot, hfind, hv],
                 hok', hvalNew, (fun _ h => by cases h), List.nodup_nil⟩
  | @borrowMut x info hlook hinit hmut _ _ =>
      obtain ⟨s, hfind, _, _, his, _⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          let l : Loan := { owner := x, isMut := true, depth := d }
          have hdep : info.depth ≤ d := slotsAligned_depth_le hok.aligned hlook
          have hok' : StoreOk d Γ (l :: Λ) σ :=
            ⟨hok.aligned, hok.dropOnce, hok.uniqueBoxes,
             AllValsOk.mono_loans (fun _ hm => List.mem_cons_of_mem _ hm) hok.valsOk,
             ⟨LoanStack.push_bounded hok.loansOk.1, fun l' hl' => by
                rcases List.mem_cons.mp hl' with rfl | hm
                · exact ⟨info, hlook, hinit, hdep⟩
                · exact hok.loansOk.2 l' hm⟩⟩
          have hvalNew : ValOk σ Γ (l :: Λ) d (.refPtr x true) (.ref true info.ty) :=
            ⟨rfl, ⟨l, List.mem_cons_self .., rfl, Nat.le_refl d⟩,
             info, hlook, hinit, hdep, Or.inl rfl,
             fun ho => False.elim (OTy.ne_opt_self info.ty ho),
             fun _ => hmut⟩
          exact ⟨.refPtr x true, σ, by simp [evalRVal, Store.lookupSlot, hfind, hv],
                 hok', hvalNew, (fun _ h => by cases h), List.nodup_nil⟩
  | @reborrowRead r info refMut inner hlook hinit hty _ =>
      obtain ⟨s, hfind, hsty, hsdep, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty, hty] at hvok
          cases v with
          | refPtr loc isMut =>
              obtain ⟨_, ⟨l0, hl0, hown0, hld0⟩, locInfo, hloc, hlocInit, hlocDep, hlocTy, hlocOpt, _⟩ := hvok
              obtain ⟨ts, htfind, _, _, htis, _⟩ := aligned_lookup hok.aligned hloc
              have htsome := htis hlocInit
              cases htv : ts.val with
              | none => simp [htv] at htsome
              | some tv =>
                  let l : Loan := { owner := r, isMut := false, depth := d }
                  have hdep : info.depth ≤ d := slotsAligned_depth_le hok.aligned hlook
                  have hsdepLe : s.depth ≤ d := by rw [← hsdep]; exact hdep
                  have hok' : StoreOk d Γ (l :: Λ) σ :=
                    ⟨hok.aligned, hok.dropOnce, hok.uniqueBoxes,
                     AllValsOk.mono_loans (fun _ hm => List.mem_cons_of_mem _ hm) hok.valsOk,
                     ⟨LoanStack.push_bounded hok.loansOk.1, fun l' hl' => by
                        rcases List.mem_cons.mp hl' with rfl | hm
                        · exact ⟨info, hlook, hinit, hdep⟩
                        · exact hok.loansOk.2 l' hm⟩⟩
                  have hvalNew : ValOk σ Γ (l :: Λ) d (.refPtr loc false) (.ref false inner) :=
                    ⟨rfl, ⟨l0, List.mem_cons_of_mem _ hl0, hown0, Nat.le_trans hld0 hsdepLe⟩,
                     locInfo, hloc, hlocInit, Nat.le_trans hlocDep hsdepLe, hlocTy, hlocOpt,
                     fun h => by cases h⟩
                  exact ⟨.refPtr loc false, σ,
                         by simp [evalRVal, Store.lookupSlot, hfind, hv, htfind, htv],
                         hok', hvalNew, (fun _ h => by cases h), List.nodup_nil⟩
          | _ => cases hvok
  | @reborrowMut r info inner hlook hinit hty _ =>
      obtain ⟨s, hfind, hsty, hsdep, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty, hty] at hvok
          cases v with
          | refPtr loc isMut =>
              obtain ⟨hm, ⟨l0, hl0, hown0, hld0⟩, locInfo, hloc, hlocInit, hlocDep, hlocTy, hlocOpt, hlocMut⟩ := hvok
              obtain ⟨ts, htfind, _, _, htis, _⟩ := aligned_lookup hok.aligned hloc
              have htsome := htis hlocInit
              cases htv : ts.val with
              | none => simp [htv] at htsome
              | some tv =>
                  let l : Loan := { owner := r, isMut := true, depth := d }
                  have hdep : info.depth ≤ d := slotsAligned_depth_le hok.aligned hlook
                  have hsdepLe : s.depth ≤ d := by rw [← hsdep]; exact hdep
                  have hok' : StoreOk d Γ (l :: Λ) σ :=
                    ⟨hok.aligned, hok.dropOnce, hok.uniqueBoxes,
                     AllValsOk.mono_loans (fun _ hm => List.mem_cons_of_mem _ hm) hok.valsOk,
                     ⟨LoanStack.push_bounded hok.loansOk.1, fun l' hl' => by
                        rcases List.mem_cons.mp hl' with rfl | hm
                        · exact ⟨info, hlook, hinit, hdep⟩
                        · exact hok.loansOk.2 l' hm⟩⟩
                  have hvalNew : ValOk σ Γ (l :: Λ) d (.refPtr loc true) (.ref true inner) :=
                    ⟨rfl, ⟨l0, List.mem_cons_of_mem _ hl0, hown0, Nat.le_trans hld0 hsdepLe⟩,
                     locInfo, hloc, hlocInit, Nat.le_trans hlocDep hsdepLe, hlocTy, hlocOpt,
                     fun _ => hlocMut hm⟩
                  exact ⟨.refPtr loc true, σ,
                         by simp [evalRVal, Store.lookupSlot, hfind, hv, htfind, htv],
                         hok', hvalNew, (fun _ h => by cases h), List.nodup_nil⟩
          | _ => cases hvok
  | @callScopedRead recv info inner hlook hinit hty _ _ =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty, hty] at hvok
          let l : Loan := { owner := recv, isMut := false, depth := d }
          have hdep : info.depth ≤ d := slotsAligned_depth_le hok.aligned hlook
          have hok' : StoreOk d Γ (l :: Λ) σ :=
            ⟨hok.aligned, hok.dropOnce, hok.uniqueBoxes,
             AllValsOk.mono_loans (fun _ hm => List.mem_cons_of_mem _ hm) hok.valsOk,
             ⟨LoanStack.push_bounded hok.loansOk.1, fun l' hl' => by
                rcases List.mem_cons.mp hl' with rfl | hm
                · exact ⟨info, hlook, hinit, hdep⟩
                · exact hok.loansOk.2 l' hm⟩⟩
          cases v with
          | optNone =>
              exact ⟨.optNone, σ, by simp [evalRVal, Store.lookupSlot, hfind, hv],
                     hok', trivial, (fun _ h => by cases h), List.nodup_nil⟩
          | optSome tv =>
              have hvalNew : ValOk σ Γ (l :: Λ) d (.optSome (.refPtr recv false)) (.opt (.ref false inner)) :=
                ⟨rfl, ⟨l, List.mem_cons_self .., rfl, Nat.le_refl d⟩,
                 info, hlook, hinit, hdep, Or.inr hty,
                 fun _ => ⟨s, tv, hfind, hv⟩, fun h => by cases h⟩
              exact ⟨.optSome (.refPtr recv false), σ,
                     by simp [evalRVal, Store.lookupSlot, hfind, hv],
                     hok', hvalNew, (fun _ h => by cases h), List.nodup_nil⟩
          | _ => cases hvok
  | @callScopedMut recv info inner hlook hinit hmut hty _ _ =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty, hty] at hvok
          let l : Loan := { owner := recv, isMut := true, depth := d }
          have hdep : info.depth ≤ d := slotsAligned_depth_le hok.aligned hlook
          have hok' : StoreOk d Γ (l :: Λ) σ :=
            ⟨hok.aligned, hok.dropOnce, hok.uniqueBoxes,
             AllValsOk.mono_loans (fun _ hm => List.mem_cons_of_mem _ hm) hok.valsOk,
             ⟨LoanStack.push_bounded hok.loansOk.1, fun l' hl' => by
                rcases List.mem_cons.mp hl' with rfl | hm
                · exact ⟨info, hlook, hinit, hdep⟩
                · exact hok.loansOk.2 l' hm⟩⟩
          cases v with
          | optNone =>
              exact ⟨.optNone, σ, by simp [evalRVal, Store.lookupSlot, hfind, hv],
                     hok', trivial, (fun _ h => by cases h), List.nodup_nil⟩
          | optSome tv =>
              have hvalNew : ValOk σ Γ (l :: Λ) d (.optSome (.refPtr recv true)) (.opt (.ref true inner)) :=
                ⟨rfl, ⟨l, List.mem_cons_self .., rfl, Nat.le_refl d⟩,
                 info, hlook, hinit, hdep, Or.inr hty,
                 fun _ => ⟨s, tv, hfind, hv⟩, fun _ => hmut⟩
              exact ⟨.optSome (.refPtr recv true), σ,
                     by simp [evalRVal, Store.lookupSlot, hfind, hv],
                     hok', hvalNew, (fun _ h => by cases h), List.nodup_nil⟩
          | _ => cases hvok
  | noneOpt => exact ⟨.optNone, σ, rfl, hok, trivial, (fun _ h => by cases h), List.nodup_nil⟩
  | someVar hlook hinit hplain _ =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty] at hvok
          have hnil := plain_ownedAddrs_nil hplain hvok
          exact ⟨.optSome v, σ, by simp [evalRVal, Store.lookupSlot, hfind, hv], hok,
                 plain_valOk_indep hplain hvok,
                 by simp [Store.ownedAddrs, hnil], by simp [Store.ownedAddrs, hnil]⟩

end BunnyHopper.CoreO
