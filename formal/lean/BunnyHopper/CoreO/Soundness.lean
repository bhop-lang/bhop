import BunnyHopper.CoreO.Preservation

/-!
# Core-O: End-to-End Theorem O1 (`coreO_stmt_sound`, `coreO_block_sound`, `coreO_e2e_sound`)

Combines `evalRVal_sound`, `popDepth_preserves_storeOk`, and `dropVal_preserves`
to prove full Progress & Preservation for all Core-O statements and blocks:
- `coreO_stmt_sound`: every well-typed statement evaluates cleanly and preserves `StoreOk`
- `coreO_block_sound`: every well-typed block evaluates cleanly and preserves `StoreOk`
- `coreO_e2e_sound`: any program accepted by the executable checker `checkBlock`
  from the empty store executes without UB, preserves **Declaration-Order Outlives**
  (Corollary 1b), and drops every `Box` heap cell at most once (Corollary 1a).
-/

namespace BunnyHopper.CoreO

/-! ### 1. Structural Evolution Lemmas (`OuterShrink` & Unique Keys) -/

/-- `OEnv` has distinct keys (always holds under `SlotsAligned`). -/
def OEnv.UniqueKeys : OEnv → Prop
  | [] => True
  | (x, _) :: rest => (∀ info2, OEnv.lookup rest x = some info2 → False) ∧ OEnv.UniqueKeys rest

theorem slotsAligned_uniqueKeys {d Γ slots} (ha : SlotsAligned d Γ slots) :
    Γ.UniqueKeys := by
  induction Γ generalizing d slots with
  | nil => trivial
  | cons p grest ih =>
      cases slots with
      | nil => cases ha
      | cons q srest =>
          rcases ha with ⟨_, _, _, _, hfresh, _, hrest⟩
          exact ⟨hfresh, ih hrest⟩

theorem rvalOk_fresh {Γ Λ d r t Γ1 Λ1 x}
    (hr : RValOk Γ Λ d r t Γ1 Λ1) (hfresh : Γ.fresh x = true) :
    Γ1.fresh x = true := by
  cases hr with
  | @moveVar y info hlook _ _ _ =>
      have hnone : Γ.lookup x = none := Option.isNone_iff_eq_none.mp hfresh
      unfold OEnv.fresh
      rw [Option.isNone_iff_eq_none]
      by_cases hxy : x = y
      · subst hxy; rw [hnone] at hlook; cases hlook
      · rw [OEnv.lookup_setMoved_ne hxy]; exact hnone
  | _ => exact hfresh

theorem rvalOk_popAt {Γ Λ d r t Γ1 Λ1}
    (hr : RValOk Γ Λ d r t Γ1 Λ1) :
    Λ1.popAt d = Λ.popAt d := by
  cases hr <;> simp [LoanStack.popAt]

/-- Relation `OuterShrink Λ Γ Γ'`: `Γ'` has the exact same slots (keys, types,
    depths, mutability) as `Γ`, with `init` only possibly transitioning `true → false`,
    and every slot covered by a loan in `Λ` stays `init = true`. -/
def OuterShrink (Λ : LoanStack) : OEnv → OEnv → Prop
  | [], [] => True
  | (x, i0) :: r0, (y, i1) :: r1 =>
      x = y ∧ i0.ty = i1.ty ∧ i0.depth = i1.depth ∧ i0.isMut = i1.isMut ∧
      (i1.init = true → i0.init = true) ∧
      (Λ.hasAnyLoan x = true → i0.init = true → i1.init = true) ∧
      OuterShrink Λ r0 r1
  | _, _ => False

theorem OuterShrink.refl (Λ : LoanStack) (Γ : OEnv) : OuterShrink Λ Γ Γ := by
  induction Γ with
  | nil => trivial
  | cons p rest ih =>
      rcases p with ⟨x, info⟩
      exact ⟨rfl, rfl, rfl, rfl, id, fun _ h => h, ih⟩

theorem OuterShrink.trans {Λ Γ1 Γ2 Γ3}
    (h1 : OuterShrink Λ Γ1 Γ2) (h2 : OuterShrink Λ Γ2 Γ3) :
    OuterShrink Λ Γ1 Γ3 := by
  induction Γ1 generalizing Γ2 Γ3 with
  | nil =>
      cases Γ2 with
      | nil => cases Γ3 <;> exact h2
      | cons _ _ => exact False.elim h1
  | cons p1 r1 ih =>
      cases Γ2 with
      | nil => exact False.elim h1
      | cons p2 r2 =>
          cases Γ3 with
          | nil => exact False.elim h2
          | cons p3 r3 =>
              rcases h1 with ⟨e1, t1, d1, m1, i1, l1, hr1⟩
              rcases h2 with ⟨e2, t2, d2, m2, i2, l2, hr2⟩
              exact ⟨e1.trans e2, t1.trans t2, d1.trans d2, m1.trans m2,
                     fun h => i1 (i2 h), fun hl h => l2 (by rw [← e1]; exact hl) (l1 hl h),
                     ih hr1 hr2⟩

theorem OuterShrink.weakenLoans {Λ1 Λ2 Γ Γ'}
    (hsub : ∀ l ∈ Λ1, l ∈ Λ2) (hsh : OuterShrink Λ2 Γ Γ') :
    OuterShrink Λ1 Γ Γ' := by
  induction Γ generalizing Γ' with
  | nil => cases Γ' <;> exact hsh
  | cons p r ih =>
      cases Γ' with
      | nil => exact False.elim hsh
      | cons p' r' =>
          rcases hsh with ⟨h1, h2, h3, h4, h5, h6, h7⟩
          refine ⟨h1, h2, h3, h4, h5, ?_, ih h7⟩
          intro hl1 hi0
          have hl2 : Λ2.hasAnyLoan p.1 = true := by
            simp only [LoanStack.hasAnyLoan, List.any_eq_true, beq_iff_eq] at hl1 ⊢
            obtain ⟨l, hm, hown⟩ := hl1
            exact ⟨l, hsub l hm, hown⟩
          exact h6 hl2 hi0

theorem OuterShrink.preserves_storeOk {d Λ Γ Γ' σ}
    (hsh : OuterShrink Λ Γ Γ') (hok : StoreOk d Γ Λ σ) :
    StoreOk d Γ' Λ σ := by
  have halign : ∀ d0 g1 g2 sl, OuterShrink Λ g1 g2 → SlotsAligned d0 g1 sl → SlotsAligned d0 g2 sl := by
    intro d0 g1
    induction g1 generalizing d0 with
    | nil =>
        intro g2 sl hs ha
        cases g2 with
        | nil => exact ha
        | cons _ _ => exact False.elim hs
    | cons p1 r1 ih =>
        intro g2 sl hs ha
        cases g2 with
        | nil => exact False.elim hs
        | cons p2 r2 =>
            cases sl with
            | nil => cases ha
            | cons q srest =>
                rcases p1 with ⟨x1, i1⟩
                rcases p2 with ⟨x2, i2⟩
                rcases hs with ⟨hxy, hty, hdep, _, hinit, _, hrestS⟩
                rcases ha with ⟨hxs, hts, hds, hle, hfresh, his, hrestA⟩
                subst hxy
                refine ⟨hxs, by rw [← hty]; exact hts, by rw [← hdep]; exact hds,
                        by rw [← hdep]; exact hle, ?_, fun h => his (hinit h),
                        by rw [← hdep]; exact ih i1.depth r2 srest hrestS hrestA⟩
                clear hxs hts hds hle his hrestA ih
                intro info2 hl2
                have hkeys : ∀ gA gB, OuterShrink Λ gA gB →
                    (∀ j, OEnv.lookup gB x1 = some j → ∃ j0, OEnv.lookup gA x1 = some j0) := by
                  intro gA
                  induction gA with
                  | nil => intro gB h j hj; cases gB with | nil => simp [OEnv.lookup] at hj | cons _ _ => cases h
                  | cons a ra iha =>
                      intro gB h j hj
                      cases gB with
                      | nil => cases h
                      | cons b rb =>
                          rcases a with ⟨ka, ia⟩
                          rcases b with ⟨kb, ib⟩
                          rcases h with ⟨hk, _, _, _, _, _, hrb⟩
                          subst hk
                          simp only [OEnv.lookup, List.find?] at hj ⊢
                          by_cases hkx : (ka == x1) = true
                          · simp [hkx]
                          · have hkxf : (ka == x1) = false := Bool.eq_false_iff.mpr hkx
                            rw [hkxf] at hj ⊢
                            exact iha rb hrb j hj
                obtain ⟨j0, hj0⟩ := hkeys r1 r2 hrestS info2 hl2
                exact hfresh j0 hj0
  have hlookup : ∀ g1 g2 x i1, OuterShrink Λ g1 g2 → g1.lookup x = some i1 →
      ∃ i2, g2.lookup x = some i2 ∧ i1.ty = i2.ty ∧ i1.depth = i2.depth ∧ i1.isMut = i2.isMut ∧
            (Λ.hasAnyLoan x = true → i1.init = true → i2.init = true) := by
    intro g1
    induction g1 with
    | nil => intro g2 x i1 _ hl; simp [OEnv.lookup] at hl
    | cons p1 r1 ih =>
        intro g2 x i1 h hl
        cases g2 with
        | nil => cases h
        | cons p2 r2 =>
            rcases p1 with ⟨x1, j1⟩
            rcases p2 with ⟨x2, j2⟩
            rcases h with ⟨hxy, hty, hdep, hmut, _, hloan, hr⟩
            subst hxy
            simp only [OEnv.lookup, List.find?] at hl ⊢
            by_cases hx : (x1 == x) = true
            · rw [hx] at hl ⊢; simp only [Option.map_some, Option.some.injEq] at hl
              subst hl
              have hxEq : x1 = x := beq_iff_eq.mp hx
              subst hxEq
              exact ⟨j2, rfl, hty, hdep, hmut, hloan⟩
            · have hxf : (x1 == x) = false := Bool.eq_false_iff.mpr hx
              rw [hxf] at hl ⊢
              exact ih r2 x i1 hr hl
  have hval : ∀ heap sl g1 g2 hd v t, OuterShrink Λ g1 g2 →
      ValOk { slots := sl, heap } g1 Λ hd v t → ValOk { slots := sl, heap } g2 Λ hd v t := by
    intro heap sl g1 g2 hd v
    induction v with
    | int _ | bool _ | optNone => intro t _ hv; cases t <;> exact hv
    | boxPtr _ =>
        intro t _ hv
        cases t with
        | box inner =>
            obtain ⟨c, hh, hl, hdr, ht, hp, hcv⟩ := hv
            exact ⟨c, hh, hl, hdr, ht, hp, plain_valOk_indep hp hcv⟩
        | _ => cases hv
    | optSome u ih =>
        intro t hs hv
        cases t with
        | opt inner => exact ih inner hs hv
        | _ => cases hv
    | pair a b iha ihb =>
        intro t hs hv
        cases t with
        | pair ta tb => exact ⟨iha ta hs hv.1, ihb tb hs hv.2⟩
        | _ => cases hv
    | refPtr loc isMut =>
        intro t hs hv
        cases t with
        | ref isMut' inner =>
            obtain ⟨hm, ⟨l, hl, hown, hld⟩, locInfo, hloc, hinit, hdep, hty, hopt, hmut⟩ := hv
            obtain ⟨locInfo2, hloc2, hty2, hdep2, hmut2, hloan2⟩ := hlookup g1 g2 loc locInfo hs hloc
            have hhas : Λ.hasAnyLoan loc = true := by
              simp only [LoanStack.hasAnyLoan, List.any_eq_true, beq_iff_eq]
              exact ⟨l, hl, hown⟩
            exact ⟨hm, ⟨l, hl, hown, hld⟩, locInfo2, hloc2, hloan2 hhas hinit,
                   by rw [← hdep2]; exact hdep, by rw [← hty2]; exact hty,
                   fun ho => hopt (by rw [hty2]; exact ho),
                   fun h => by rw [← hmut2]; exact hmut h⟩
        | _ => cases hv
  have halls : ∀ heap g1 g2 sl, OuterShrink Λ g1 g2 → AllValsOk heap g1 sl Λ → AllValsOk heap g2 sl Λ := by
    intro heap g1
    induction g1 with
    | nil => intro g2 sl hs ha; cases g2 with | nil => exact ha | cons _ _ => cases hs
    | cons p1 r1 ih =>
        intro g2 sl hs ha
        cases g2 with
        | nil => cases hs
        | cons p2 r2 =>
            cases sl with
            | nil => exact ha
            | cons q srest =>
                exact ⟨fun v hv => hval heap srest r1 r2 q.2.depth v q.2.ty hs.2.2.2.2.2.2 (ha.1 v hv),
                       ih r2 srest hs.2.2.2.2.2.2 ha.2⟩
  have hloans : LoansOk d Γ' Λ := by
    refine ⟨hok.loansOk.1, ?_⟩
    intro l hl
    obtain ⟨i0, hl0, hi0, hd0⟩ := hok.loansOk.2 l hl
    obtain ⟨i2, hl2, _, hd2, _, hloan2⟩ := hlookup Γ Γ' l.owner i0 hsh hl0
    have hhas : Λ.hasAnyLoan l.owner = true := by
      simp only [LoanStack.hasAnyLoan, List.any_eq_true, beq_iff_eq]
      exact ⟨l, hl, rfl⟩
    exact ⟨i2, hl2, hloan2 hhas hi0, by rw [← hd2]; exact hd0⟩
  exact ⟨halign d Γ Γ' σ.slots hsh hok.aligned, hok.dropOnce, hok.uniqueBoxes,
         halls σ.heap Γ Γ' σ.slots hsh hok.valsOk, hloans⟩

theorem setMoved_outerShrink {Λ Γ x} (hwrite : Λ.canWrite x = true) :
    OuterShrink Λ Γ (Γ.setMoved x) := by
  have hno : Λ.hasAnyLoan x = false := by
    simp [LoanStack.canWrite] at hwrite; exact hwrite
  induction Γ with
  | nil => trivial
  | cons p rest ih =>
      rcases p with ⟨k, info⟩
      simp only [OEnv.setMoved, List.map_cons]
      by_cases hkx : (k == x) = true
      · have hkx' : k = x := beq_iff_eq.mp hkx
        subst hkx'
        simp only [hkx, ↓reduceIte]
        exact ⟨rfl, rfl, rfl, rfl, (fun h => by cases h), (fun hl => by simp [hno] at hl), ih⟩
      · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
        simp only [hkxf, Bool.false_eq_true, ↓reduceIte]
        exact ⟨rfl, rfl, rfl, rfl, id, (fun _ h => h), ih⟩

theorem setInit_of_absent {Γ x} (habs : ∀ info2, OEnv.lookup Γ x = some info2 → False) :
    Γ.setInit x = Γ := by
  induction Γ with
  | nil => rfl
  | cons p rest ih =>
      rcases p with ⟨k, info⟩
      cases hkx : (k == x) with
      | true =>
          exact False.elim (habs info (by simp [OEnv.lookup, List.find?, hkx]))
      | false =>
          simp only [OEnv.setInit, List.map_cons, hkx, Bool.false_eq_true, ↓reduceIte]
          have habs' : ∀ info2, OEnv.lookup rest x = some info2 → False :=
            fun i2 h2 => habs i2 (by simp only [OEnv.lookup, List.find?, hkx]; exact h2)
          exact congrArg ((k, info) :: ·) (ih habs')

theorem assign_outerShrink {Λ Γ Γ1 x info}
    (huniq : Γ.UniqueKeys) (hl : Γ.lookup x = some info) (hinit : info.init = true)
    (hsh1 : OuterShrink Λ Γ Γ1) :
    OuterShrink Λ Γ (Γ1.setInit x) := by
  induction Γ generalizing Γ1 with
  | nil => simp [OEnv.lookup] at hl
  | cons p rest ih =>
      cases Γ1 with
      | nil => exact False.elim hsh1
      | cons p1 rest1 =>
          rcases p with ⟨k, i0⟩
          rcases p1 with ⟨k1, i1⟩
          rcases huniq with ⟨hfresh, huniqRest⟩
          rcases hsh1 with ⟨hxy, hty, hdep, hmut, hi, hlo, hshRest⟩
          subst hxy
          simp only [OEnv.lookup, List.find?] at hl
          simp only [OEnv.setInit, List.map_cons]
          by_cases hkx : (k == x) = true
          · rw [hkx] at hl; simp only [Option.map_some, Option.some.injEq] at hl
            subst hl
            have hxEq : k = x := beq_iff_eq.mp hkx
            subst hxEq
            simp only [hkx, ↓reduceIte]
            have habs1 : ∀ info2, OEnv.lookup rest1 k = some info2 → False := by
              intro info2 h2
              have hkeys : ∀ gA gB, OuterShrink Λ gA gB →
                  (∀ j, OEnv.lookup gB k = some j → ∃ j0, OEnv.lookup gA k = some j0) := by
                intro gA
                induction gA with
                | nil => intro gB h j hj; cases gB with | nil => simp [OEnv.lookup] at hj | cons _ _ => cases h
                | cons a ra iha =>
                    intro gB h j hj
                    cases gB with
                    | nil => cases h
                    | cons b rb =>
                        rcases a with ⟨ka, _⟩
                        rcases b with ⟨kb, _⟩
                        rcases h with ⟨hk, _, _, _, _, _, hrb⟩
                        subst hk
                        simp only [OEnv.lookup, List.find?] at hj ⊢
                        by_cases hka : (ka == k) = true
                        · simp [hka]
                        · have hkaf : (ka == k) = false := Bool.eq_false_iff.mpr hka
                          rw [hkaf] at hj ⊢
                          exact iha rb hrb j hj
              obtain ⟨j0, hj0⟩ := hkeys rest rest1 hshRest info2 h2
              exact hfresh j0 hj0
            have hrestEq : OEnv.setInit rest1 k = rest1 := setInit_of_absent habs1
            unfold OEnv.setInit at hrestEq
            rw [hrestEq]
            exact ⟨rfl, hty, hdep, hmut, (fun _ => hinit), (fun _ _ => rfl), hshRest⟩
          · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
            rw [hkxf] at hl
            simp only [hkxf, Bool.false_eq_true, ↓reduceIte]
            exact ⟨rfl, hty, hdep, hmut, hi, hlo, ih huniqRest hl hshRest⟩

theorem popDepth_of_le {d : Nat} {Γ : OEnv} (hle : ∀ p ∈ Γ, p.2.depth ≤ d) :
    Γ.popDepth (d + 1) = Γ := by
  cases Γ with
  | nil => rfl
  | cons p rest =>
      have hp : p.2.depth ≤ d := hle p (List.mem_cons_self ..)
      have hnot : ¬(p.2.depth ≥ d + 1) := by omega
      simp [OEnv.popDepth, hnot]

theorem popDepth_outerShrink {d Λ Γ Γ'}
    (hsh : OuterShrink Λ Γ Γ') :
    OuterShrink Λ (Γ.popDepth (d + 1)) (Γ'.popDepth (d + 1)) := by
  induction Γ generalizing Γ' with
  | nil => cases Γ' with | nil => exact hsh | cons _ _ => exact False.elim hsh
  | cons p rest ih =>
      cases Γ' with
      | nil => exact False.elim hsh
      | cons p' rest' =>
          rcases p with ⟨x, i0⟩
          rcases p' with ⟨y, i1⟩
          rcases hsh with ⟨hxy, hty, hdep, hmut, hi, hlo, hrest⟩
          subst hxy
          simp only [OEnv.popDepth, ← hdep]
          by_cases hge : i0.depth ≥ d + 1
          · simp only [hge, ↓reduceIte]; exact ih hrest
          · simp only [hge, ↓reduceIte]
            exact ⟨rfl, hty, hdep, hmut, hi, hlo, hrest⟩

theorem LoanStack.popAt_succ_popAt (d : Nat) (Λ : LoanStack) :
    (Λ.popAt (d + 1)).popAt d = Λ.popAt d := by
  induction Λ with
  | nil => rfl
  | cons l ls ih =>
      simp only [LoanStack.popAt, List.filter_cons]
      by_cases hlt : l.depth < d
      · have hlt1 : l.depth < d + 1 := Nat.lt_succ_of_lt hlt
        simp only [hlt, hlt1, decide_true, ↓reduceIte, List.filter_cons]
        exact congrArg (l :: ·) ih
      · by_cases hlt1 : l.depth < d + 1
        · simp only [hlt, hlt1, decide_false, decide_true, ↓reduceIte, List.filter_cons]
          exact ih
        · simp only [hlt, hlt1, decide_false, Bool.false_eq_true, ↓reduceIte]
          exact ih

theorem OEnv.UniqueKeys.popDepth {d : Nat} {Γ : OEnv} (h : Γ.UniqueKeys) :
    (Γ.popDepth d).UniqueKeys := by
  induction Γ with
  | nil => trivial
  | cons p rest ih =>
      simp only [OEnv.popDepth]
      split
      · exact ih h.2
      · exact h

theorem OEnv.popDepth_succ_popDepth (d : Nat) (Γ : OEnv) :
    (Γ.popDepth (d + 1)).popDepth d = Γ.popDepth d := by
  induction Γ with
  | nil => rfl
  | cons p rest ih =>
      simp only [OEnv.popDepth]
      by_cases hge1 : p.2.depth ≥ d + 1
      · have hge : p.2.depth ≥ d := Nat.le_of_succ_le hge1
        simp only [hge1, hge, ↓reduceIte]; exact ih
      · simp only [hge1, ↓reduceIte]; rfl

/-! Any `StmtOk` / `BlockOk` at depth `d` leaves `Λ.popAt d` invariant and only
    shrinks outer bindings (depth `< d`) via `OuterShrink (Λ.popAt d)`. -/
mutual

theorem stmtOk_outer_effect {d Γ Λ s Γ' Λ'}
    (huniq : Γ.UniqueKeys) (hs : StmtOk Γ Λ d s Γ' Λ') :
    Λ'.popAt d = Λ.popAt d ∧
    OuterShrink (Λ.popAt d) (Γ.popDepth d) (Γ'.popDepth d) ∧
    Γ'.UniqueKeys := by
  cases hs with
  | @letBind _ _ _ x isMut t r Γ1 _ hfresh hr =>
      have hpop : LoanStack.popAt d Λ' = Λ.popAt d := rvalOk_popAt hr
      have hsh1 : OuterShrink Λ Γ Γ1 := by
        cases hr with
        | moveVar _ _ _ hwrite => exact setMoved_outerShrink hwrite
        | _ => exact OuterShrink.refl Λ Γ
      have hshPop : OuterShrink (Λ.popAt d) Γ Γ1 :=
        OuterShrink.weakenLoans (fun l hl => (LoanStack.mem_popAt_iff.mp hl).1) hsh1
      have huniq1 : Γ1.UniqueKeys := by
        cases hr with
        | @moveVar y _ _ _ _ _ =>
            have hgo : ∀ (g : OEnv), g.UniqueKeys → (g.setMoved y).UniqueKeys := by
              intro g; induction g with
              | nil => intro _; trivial
              | cons p rest ih =>
                  intro hu
                  rcases p with ⟨k, ik⟩
                  rcases hu with ⟨hfr, hur⟩
                  simp only [OEnv.setMoved, List.map_cons]
                  by_cases hkx : (k == y) = true
                  · simp only [hkx, ↓reduceIte]
                    refine ⟨?_, ih hur⟩
                    intro info2 h2
                    have hne : k = y := beq_iff_eq.mp hkx
                    subst hne
                    have habs : ∀ (g0 : OEnv), (∀ j, OEnv.lookup g0 k = some j → False) →
                        ∀ j, OEnv.lookup (g0.setMoved k) k = some j → False := by
                      intro g0 hg j hj
                      induction g0 with
                      | nil => simp [OEnv.setMoved, OEnv.lookup] at hj
                      | cons u gu ihu =>
                          rcases u with ⟨ku, iu⟩
                          simp only [OEnv.setMoved, List.map_cons, OEnv.lookup, List.find?] at hj
                          cases hku : (ku == k) with
                          | true => exact hg iu (by simp [OEnv.lookup, List.find?, hku])
                          | false =>
                              simp only [hku, Bool.false_eq_true, ↓reduceIte] at hj
                              exact ihu (fun j' hj' => hg j' (by simp only [OEnv.lookup, List.find?, hku]; exact hj')) hj
                    exact habs rest hfr info2 h2
                  · have hkxf : (k == y) = false := Bool.eq_false_iff.mpr hkx
                    have hne : k ≠ y := beq_eq_false_iff_ne.mp hkxf
                    simp only [hkxf, Bool.false_eq_true, ↓reduceIte]
                    refine ⟨?_, ih hur⟩
                    intro info2 h2
                    have hneEq : (OEnv.setMoved rest y).lookup k = OEnv.lookup rest k := OEnv.lookup_setMoved_ne hne
                    unfold OEnv.setMoved at hneEq
                    rw [hneEq] at h2
                    exact hfr info2 h2
            exact hgo Γ huniq
        | _ => exact huniq
      have hfresh1 : Γ1.fresh x = true := rvalOk_fresh hr hfresh
      have habs1 : ∀ info2, OEnv.lookup Γ1 x = some info2 → False := by
        intro i2 h2
        have hnone : Γ1.lookup x = none := Option.isNone_iff_eq_none.mp hfresh1
        rw [hnone] at h2; cases h2
      have hge : d ≥ d := Nat.le_refl d
      refine ⟨hpop, ?_, ⟨habs1, huniq1⟩⟩
      simp only [OEnv.popDepth, hge, ↓reduceIte]
      cases d with
      | zero =>
          have hnil : ∀ g : OEnv, g.popDepth 0 = [] := by
            intro g; induction g with | nil => rfl | cons _ _ ih => simp [OEnv.popDepth, ih]
          rw [hnil, hnil]; trivial
      | succ d0 => exact popDepth_outerShrink hshPop
  | @assign _ _ _ x info r Γ1 _ hlook hinit _ _ _ hr _ =>
      have hpop : LoanStack.popAt d Λ' = Λ.popAt d := rvalOk_popAt hr
      have hsh1 : OuterShrink Λ Γ Γ1 := by
        generalize htyR : info.ty = tR at hr
        cases hr with
        | moveVar _ _ _ hwrite => exact setMoved_outerShrink hwrite
        | _ => exact OuterShrink.refl Λ Γ
      have hshAssign : OuterShrink Λ Γ (Γ1.setInit x) :=
        assign_outerShrink huniq hlook hinit hsh1
      have hshPop : OuterShrink (Λ.popAt d) Γ (Γ1.setInit x) :=
        OuterShrink.weakenLoans (fun l hl => (LoanStack.mem_popAt_iff.mp hl).1) hshAssign
      have huniqOut : (Γ1.setInit x).UniqueKeys := by
        -- OuterShrink preserves UniqueKeys
        clear hpop hsh1 hshPop
        have hpres : ∀ gA gB, gA.UniqueKeys → OuterShrink Λ gA gB → gB.UniqueKeys := by
          intro gA
          induction gA with
          | nil => intro gB _ hs; cases gB with | nil => trivial | cons _ _ => cases hs
          | cons a ra iha =>
              intro gB hu hs
              cases gB with
              | nil => cases hs
              | cons b rb =>
                  rcases a with ⟨ka, _⟩
                  rcases b with ⟨kb, _⟩
                  rcases hu with ⟨hfr, hur⟩
                  rcases hs with ⟨hk, _, _, _, _, _, hsr⟩
                  subst hk
                  refine ⟨?_, iha rb hur hsr⟩
                  intro info2 h2
                  have hkeys : ∀ g1 g2, OuterShrink Λ g1 g2 →
                      (∀ j, OEnv.lookup g2 ka = some j → ∃ j0, OEnv.lookup g1 ka = some j0) := by
                    intro g1
                    induction g1 with
                    | nil => intro g2 h j hj; cases g2 with | nil => simp [OEnv.lookup] at hj | cons _ _ => cases h
                    | cons u ru ihu =>
                        intro g2 h j hj
                        cases g2 with
                        | nil => cases h
                        | cons v rv =>
                            rcases u with ⟨ku, _⟩
                            rcases v with ⟨kv, _⟩
                            rcases h with ⟨hku, _, _, _, _, _, hru⟩
                            subst hku
                            simp only [OEnv.lookup, List.find?] at hj ⊢
                            by_cases hkk : (ku == ka) = true
                            · simp [hkk]
                            · have hkkf : (ku == ka) = false := Bool.eq_false_iff.mpr hkk
                              rw [hkkf] at hj ⊢
                              exact ihu rv hru j hj
                  obtain ⟨j0, hj0⟩ := hkeys ra rb hsr info2 h2
                  exact hfr j0 hj0
        exact hpres Γ (Γ1.setInit x) huniq hshAssign
      refine ⟨hpop, ?_, huniqOut⟩
      cases d with
      | zero =>
          have hnil : ∀ g : OEnv, g.popDepth 0 = [] := by
            intro g; induction g with | nil => rfl | cons _ _ ih => simp [OEnv.popDepth, ih]
          rw [hnil, hnil]; trivial
      | succ d0 => exact popDepth_outerShrink hshPop
  | writeDerefRef _ _ _ _ => exact ⟨rfl, OuterShrink.refl _ _, huniq⟩
  | writeDerefBox _ _ _ _ _ => exact ⟨rfl, OuterShrink.refl _ _, huniq⟩
  | callExcl _ _ _ _ _ _ _ _ _ => exact ⟨rfl, OuterShrink.refl _ _, huniq⟩
  | @block _ _ _ body Γ' Λ' hb =>
      obtain ⟨hpop1, hsh1, huniq1⟩ := blockOk_outer_effect huniq hb
      have hpopD : (Λ'.popAt (d + 1)).popAt d = Λ.popAt d := by
        rw [hpop1]; exact LoanStack.popAt_succ_popAt d Λ
      have huniqPop : (Γ'.popDepth (d + 1)).UniqueKeys := huniq1.popDepth
      have hshSub : OuterShrink (Λ.popAt d) (Γ.popDepth (d + 1)) (Γ'.popDepth (d + 1)) :=
        OuterShrink.weakenLoans (fun l hl => by
          obtain ⟨hm, hlt⟩ := LoanStack.mem_popAt_iff.mp hl
          exact LoanStack.mem_popAt_iff.mpr ⟨hm, Nat.lt_succ_of_lt hlt⟩) hsh1
      refine ⟨hpopD, ?_, huniqPop⟩
      rw [← OEnv.popDepth_succ_popDepth d Γ]
      cases d with
      | zero =>
          have hnil : ∀ g : OEnv, g.popDepth 0 = [] := by
            intro g; induction g with | nil => rfl | cons _ _ ih => simp [OEnv.popDepth, ih]
          rw [hnil, hnil]; trivial
      | succ d0 => exact popDepth_outerShrink hshSub
  | @ifLetScoped _ _ _ v isMut recv info inner body Γ' Λ' hfresh _ _ _ _ _ hb =>
      have habs : ∀ info2, OEnv.lookup Γ v = some info2 → False := by
        intro i2 h2
        have hnone : Γ.lookup v = none := Option.isNone_iff_eq_none.mp hfresh
        rw [hnone] at h2; cases h2
      have huniqBody : OEnv.UniqueKeys ((v, { ty := .ref isMut inner, isMut := false, depth := d + 1, init := true }) :: Γ) :=
        ⟨habs, huniq⟩
      obtain ⟨hpop1, hsh1, huniq1⟩ := blockOk_outer_effect huniqBody hb
      have hpop1' : Λ'.popAt (d + 1) = Λ.popAt (d + 1) := by
        simpa [LoanStack.popAt] using hpop1
      have hsh1' : OuterShrink (Λ.popAt (d + 1)) (Γ.popDepth (d + 1)) (Γ'.popDepth (d + 1)) := by
        simpa [LoanStack.popAt, OEnv.popDepth] using hsh1
      have hpopD : (Λ'.popAt (d + 1)).popAt d = Λ.popAt d := by
        rw [hpop1']; exact LoanStack.popAt_succ_popAt d Λ
      have huniqPop : (Γ'.popDepth (d + 1)).UniqueKeys := huniq1.popDepth
      have hshSub : OuterShrink (Λ.popAt d) (Γ.popDepth (d + 1)) (Γ'.popDepth (d + 1)) :=
        OuterShrink.weakenLoans (fun l hl => by
          obtain ⟨hm, hlt⟩ := LoanStack.mem_popAt_iff.mp hl
          exact LoanStack.mem_popAt_iff.mpr ⟨hm, Nat.lt_succ_of_lt hlt⟩) hsh1'
      refine ⟨hpopD, ?_, huniqPop⟩
      rw [← OEnv.popDepth_succ_popDepth d Γ]
      cases d with
      | zero =>
          have hnil : ∀ g : OEnv, g.popDepth 0 = [] := by
            intro g; induction g with | nil => rfl | cons _ _ ih => simp [OEnv.popDepth, ih]
          rw [hnil, hnil]; trivial
      | succ d0 => exact popDepth_outerShrink hshSub

theorem blockOk_outer_effect {d Γ Λ body Γ' Λ'}
    (huniq : Γ.UniqueKeys) (hb : BlockOk Γ Λ d body Γ' Λ') :
    Λ'.popAt d = Λ.popAt d ∧
    OuterShrink (Λ.popAt d) (Γ.popDepth d) (Γ'.popDepth d) ∧
    Γ'.UniqueKeys := by
  cases hb with
  | nil => exact ⟨rfl, OuterShrink.refl _ _, huniq⟩
  | cons hs hss =>
      obtain ⟨hp1, hsh1, hu1⟩ := stmtOk_outer_effect huniq hs
      obtain ⟨hp2, hsh2, hu2⟩ := blockOk_outer_effect hu1 hss
      rw [hp1] at hp2 hsh2
      exact ⟨hp2, OuterShrink.trans hsh1 hsh2, hu2⟩

end

/-! ### 2. `assign` and `writeDerefRef` Store Preservation Helpers -/

theorem updateSlot_storable_preserves {d Γ Λ σ x info s v}
    (hok : StoreOk d Γ Λ σ)
    (hlook : Γ.lookup x = some info)
    (hfind : σ.lookupSlot x = some s)
    (hnotScoped : info.ty.isScoped = false)
    (hwrite : Λ.canWrite x = true)
    (hv : ValOk σ Γ Λ d v info.ty)
    (hdisjV : ∀ a ∈ Store.ownedAddrs v, a ∉ slotAddrs σ.slots)
    (hnV : (Store.ownedAddrs v).Nodup) :
    let σDropped := match s.val with | some oldV => σ.dropVal oldV | none => σ
    StoreOk d (Γ.setInit x) Λ (σDropped.updateSlot x (fun s0 => { s0 with val := some v })) := by
  -- First, clear `x`'s old value (if any) by moving it out, drop it, then store `v` into `x`!
  -- Step 1: drop `oldV` (if present)
  have hnoLoan : ∀ l ∈ Λ, l.owner ≠ x := by
    simp only [LoanStack.canWrite, LoanStack.hasAnyLoan, Bool.not_eq_true',
               List.any_eq_false, beq_iff_eq] at hwrite
    exact hwrite
  -- Helper: updating slot `x` to `some v` (where `x` currently has `val = none` or after dropping `oldV`)
  have hDropAndSet :
      ∀ (σD : Store),
        σD.slots = σ.slots →
        σD.DropAtMostOnce →
        ValOk σD Γ Λ d v info.ty →
        (∀ p ∈ σD.slots, p.1 ≠ x → ∀ w, p.2.val = some w → True) →
        -- Actually even cleaner: first remove `oldV` from `σ.slots` (set `x` to `none`),
        -- drop `oldV` using `dropVal_preserves`, then set `x` to `some v`!
        True := fun _ _ _ _ _ => trivial
  -- Let's do that exact 2-step decomposition!
  -- Because `dropVal` only modifies `heap` and NEVER touches `slots`,
  -- `(σ.dropVal oldV).updateSlot x f = ((σ.updateSlot x (val := none)).dropVal oldV).updateSlot x f`!
  have hdropSlots : ∀ (σ0 : Store) (w : Val) (sl : List (Nat × Slot)),
      ({ σ0 with slots := sl }.dropVal w).heap = (σ0.dropVal w).heap := by
    intro σ0 w sl
    induction w generalizing σ0 with
    | int _ | bool _ | optNone | refPtr _ _ | boxPtr _ => rfl
    | optSome _ ih => exact ih σ0
    | pair a b iha ihb =>
        simp only [Store.dropVal]
        have h1 := ihb σ0
        have h2 := iha (σ0.dropVal b)
        have h3 : ({ slots := sl, heap := σ0.heap } : Store).dropVal b =
            { slots := sl, heap := (σ0.dropVal b).heap } := by
          have hs := dropVal_slots_eq { slots := sl, heap := σ0.heap } b
          cases hb : ({ slots := sl, heap := σ0.heap } : Store).dropVal b with
          | mk s1 hp1 => simp [hb] at hs h1; subst hs; subst h1; rfl
        rw [h3]
        exact iha (σ0.dropVal b)
  -- Step A: obtain `σClear` with `x` cleared to `none`, `DropAtMostOnce`, `AllValsOk`, `UniqueBoxes`
  have hStepA :
      let σDropped := match s.val with | some oldV => σ.dropVal oldV | none => σ
      let σClear := σDropped.updateSlot x (fun s0 => { s0 with val := none })
      σClear.DropAtMostOnce ∧
      SlotsAligned d (Γ.setMoved x) σClear.slots ∧
      UniqueBoxes σClear ∧
      AllValsOk σClear.heap (Γ.setMoved x) σClear.slots Λ ∧
      ValOk σClear Γ Λ d v info.ty ∧
      (∀ a ∈ Store.ownedAddrs v, a ∉ slotAddrs σClear.slots) := by
    cases hsv : s.val with
    | none =>
        have hclearId : σ.updateSlot x (fun s0 => { s0 with val := none }) = σ := by
          cases σ with | mk slots heap =>
          unfold Store.updateSlot; simp only [Store.mk.injEq, and_true]
          have halign := hok.aligned
          clear hok hnoLoan hDropAndSet hdropSlots hdisjV hnV hv hnotScoped hwrite
          induction Γ generalizing d slots with
          | nil => cases slots with | nil => rfl | cons _ _ => cases halign
          | cons p grest ih =>
              cases slots with
              | nil => cases halign
              | cons q srest =>
                  rcases p with ⟨x0, info0⟩
                  rcases q with ⟨y0, s0⟩
                  rcases halign with ⟨hxy, _, _, _, hfresh, _, hrest⟩
                  subst hxy
                  simp only [Store.lookupSlot, List.find?] at hfind
                  simp only [List.map_cons]
                  by_cases hx : (x0 == x) = true
                  · rw [hx] at hfind; simp only [Option.map_some, Option.some.injEq] at hfind
                    subst hfind
                    have hxEq : x0 = x := beq_iff_eq.mp hx
                    subst hxEq
                    simp only [hx, ↓reduceIte]
                    have hs0Eq : { ty := s0.ty, depth := s0.depth, val := none } = s0 := by
                      cases s0; simp at hsv; subst hsv; rfl
                    rw [hs0Eq]
                    congr 1
                    -- rest has no key x0
                    clear hlook hsv
                    have go : ∀ (d0 : Nat) (g : OEnv) (sl : List (Nat × Slot)),
                        (∀ i2, OEnv.lookup g x0 = some i2 → False) → SlotsAligned d0 g sl →
                        sl.map (fun p => if p.1 == x0 then (p.1, { p.2 with val := none }) else p) = sl := by
                      intro d0 g; induction g generalizing d0 with
                      | nil => intro sl _ ha; cases sl with | nil => rfl | cons _ _ => cases ha
                      | cons r gr ihr =>
                          intro sl hfr ha
                          cases sl with | nil => cases ha | cons u sr =>
                          rcases r with ⟨k, ik⟩; rcases u with ⟨k2, su⟩
                          rcases ha with ⟨hk, _, _, _, _, _, hr2⟩; subst hk
                          cases hkx : (k == x0) with
                          | true => exact False.elim (hfr ik (by simp [OEnv.lookup, List.find?, hkx]))
                          | false =>
                              simp only [List.map_cons, hkx, Bool.false_eq_true, ↓reduceIte]
                              rw [ihr ik.depth sr (fun i2 h2 => hfr i2 (by simp only [OEnv.lookup, List.find?, hkx]; exact h2)) hr2]
                    exact go info0.depth grest srest hfresh hrest
                  · have hxf : (x0 == x) = false := Bool.eq_false_iff.mpr hx
                    rw [hxf] at hfind
                    simp only [hxf, Bool.false_eq_true, ↓reduceIte]
                    have hl' : OEnv.lookup grest x = some info := by
                      simp only [OEnv.lookup, List.find?, hxf] at hlook; exact hlook
                    congr 1
                    exact ih hl' srest hfind hrest
        dsimp only
        rw [hclearId]
        refine ⟨hok.dropOnce, ?_, hok.uniqueBoxes, ?_, hv, hdisjV⟩
        · have h1 := setMoved_slotsAligned (x := x) hok.aligned
          have h2 : (σ.updateSlot x (fun s0 => { s0 with val := none })).slots = σ.slots :=
            congrArg Store.slots hclearId
          simpa [Store.updateSlot] using h2 ▸ h1
        · have h1 := setMoved_allValsOk (x := x) hwrite hok.valsOk
          have h2 : (σ.updateSlot x (fun s0 => { s0 with val := none })).slots = σ.slots :=
            congrArg Store.slots hclearId
          simpa [Store.updateSlot] using h2 ▸ h1
    | some oldV =>
        obtain ⟨s', hfind', hsty', _, _, hmem'⟩ := aligned_lookup hok.aligned hlook
        unfold Store.lookupSlot at hfind
        rw [hfind'] at hfind; cases hfind
        have holdOk := allValsOk_mem hok.aligned hok.valsOk hmem' hsv
        rw [← hsty'] at holdOk
        obtain ⟨huniqClear, hdisjOld, hnOld⟩ :=
          setMoved_uniqueBoxes hok.aligned hlook hfind' hsv hok.uniqueBoxes
        let σ0 := σ.updateSlot x (fun s0 => { s0 with val := none })
        have hvals0 : AllValsOk σ0.heap (Γ.setMoved x) σ0.slots Λ :=
          setMoved_allValsOk hwrite hok.valsOk
        have holdOk0 : ValOk σ0 (Γ.setMoved x) Λ d oldV info.ty :=
          storable_valOk_indep_slots hnotScoped holdOk
        obtain ⟨hdDrop, hvalsDrop⟩ :=
          dropVal_preserves (σ := σ0) hok.dropOnce holdOk0 hnOld hdisjOld hvals0
        have hheapEq : (σ.dropVal oldV).heap = (σ0.dropVal oldV).heap :=
          (hdropSlots σ oldV σ0.slots).symm
        have hslotsEq : ((σ.dropVal oldV).updateSlot x (fun s0 => { s0 with val := none })).slots = σ0.slots := by
          simp [Store.updateSlot, dropVal_slots_eq, σ0]
        have hstoreEq : (σ.dropVal oldV).updateSlot x (fun s0 => { s0 with val := none }) = σ0.dropVal oldV := by
          cases h1 : (σ.dropVal oldV).updateSlot x (fun s0 => { s0 with val := none }) with | mk s1 hp1 =>
          cases h2 : σ0.dropVal oldV with | mk s2 hp2 =>
          have hs1 : s1 = σ0.slots := by rw [← hslotsEq, h1]
          have hs2 : s2 = σ0.slots := by have := dropVal_slots_eq σ0 oldV; rw [h2] at this; exact this
          have hhp : hp1 = hp2 := by
            have hh1 : hp1 = (σ.dropVal oldV).heap := by
              have := congrArg Store.heap h1; simp [Store.updateSlot] at this; exact this.symm
            have hh2 : hp2 = (σ0.dropVal oldV).heap := by
              have := congrArg Store.heap h2; exact this.symm
            rw [hh1, hh2, hheapEq]
          subst hs1; subst hs2; subst hhp; rfl
        dsimp only
        rw [hstoreEq]
        refine ⟨hdDrop, ?_, ?_, ?_, ?_, ?_⟩
        · rw [dropVal_slots_eq]; exact setMoved_slotsAligned hok.aligned
        · unfold UniqueBoxes; rw [dropVal_slots_eq]; exact huniqClear
        · rw [dropVal_slots_eq]; exact hvalsDrop
        · have hvDisjOld : ∀ z ∈ Store.ownedAddrs v, ∀ w ∈ Store.ownedAddrs oldV, z ≠ w := by
            intro z hz w hw heq
            subst heq
            -- `w ∈ ownedAddrs oldV ⊆ slotAddrs σ.slots`, contradicting `hdisjV z hz`!
            have hwIn : z ∈ slotAddrs σ.slots := by
              have hgo : ∀ (sl : List (Nat × Slot)), (x, s) ∈ sl → z ∈ slotAddrs sl := by
                intro sl; induction sl with
                | nil => intro hm; cases hm
                | cons p rest ih =>
                    intro hm
                    rcases p with ⟨k, sk⟩
                    rcases List.mem_cons.mp hm with heq | hm'
                    · cases heq; simp only [slotAddrs, hsv]; exact List.mem_append_left _ hw
                    · simp only [slotAddrs]
                      cases hsk : sk.val with
                      | none => exact ih hm'
                      | some vk => exact List.mem_append_right _ (ih hm')
              exact hgo σ.slots hmem'
            exact hdisjV z hz hwIn
          have hv0 : ValOk σ0 Γ Λ d v info.ty := storable_valOk_indep_slots hnotScoped hv
          exact dropVal_preserves_valOk hvDisjOld hv0
        · rw [dropVal_slots_eq]
          intro a ha hm
          -- `slotAddrs σ0.slots ⊆ slotAddrs σ.slots`
          have hsub : ∀ b ∈ slotAddrs σ0.slots, b ∈ slotAddrs σ.slots := by
            clear hnoLoan hDropAndSet hdropSlots huniqClear hdisjOld hnOld hvals0 holdOk0 hdDrop hvalsDrop hheapEq hslotsEq hstoreEq
            unfold σ0 Store.updateSlot; dsimp only
            induction σ.slots with
            | nil => intro b hb; cases hb
            | cons p rest ih =>
                rcases p with ⟨k, sk⟩
                intro b hb
                simp only [List.map_cons] at hb
                by_cases hkx : (k == x) = true
                · simp only [hkx, ↓reduceIte, slotAddrs] at hb
                  simp only [slotAddrs]
                  cases hsk : sk.val with
                  | none => exact ih b hb
                  | some vk => exact List.mem_append_right _ (ih b hb)
                · simp only [hkx, Bool.false_eq_true, ↓reduceIte, slotAddrs] at hb
                  simp only [slotAddrs]
                  cases hsk : sk.val with
                  | none => rw [hsk] at hb; exact ih b hb
                  | some vk =>
                      rw [hsk] at hb
                      rcases List.mem_append.mp hb with h1 | h2
                      · exact List.mem_append_left _ h1
                      · exact List.mem_append_right _ (ih b h2)
          exact hdisjV a ha (hsub a hm)
  -- Step B: store `some v` into `x` of `σClear` (note `updateSlot` overwrites `x`, so
  -- `σDropped.updateSlot x (val := some v) = σClear.updateSlot x (val := some v)`!)
  obtain ⟨hdC, halignC, huniqC, hvalsC, hvC, hdisjC⟩ := hStepA
  let σDropped := match s.val with | some oldV => σ.dropVal oldV | none => σ
  let σClear := σDropped.updateSlot x (fun s0 => { s0 with val := none })
  have hupdEq : σDropped.updateSlot x (fun s0 => { s0 with val := some v }) =
      σClear.updateSlot x (fun s0 => { s0 with val := some v }) := by
    unfold σClear Store.updateSlot; simp only [Store.mk.injEq, and_true, List.map_map]
    congr 1; funext p; by_cases hpx : (p.1 == x) = true <;> simp [Function.comp, hpx]
  dsimp only
  rw [hupdEq]
  have hsetInitEq : (Γ.setMoved x).setInit x = Γ.setInit x := by
    unfold OEnv.setMoved OEnv.setInit; rw [List.map_map]
    congr 1; funext p; by_cases hpx : (p.1 == x) = true <;> simp [Function.comp, hpx]
  rw [← hsetInitEq]
  -- Now prove `StoreOk` for updating `x` (which has `val = none` in `σClear`!) to `some v`!
  refine ⟨?_, hdC, ?_, ?_, ?_⟩
  · -- SlotsAligned
    clear hnoLoan hDropAndSet hdropSlots hdC huniqC hvalsC hvC hdisjC hupdEq hsetInitEq
    have h1 : ∀ (d0 : Nat) (g : OEnv) (sl : List (Nat × Slot)),
        SlotsAligned d0 g sl →
        SlotsAligned d0 (g.setInit x) (sl.map (fun p => if p.1 == x then (p.1, { p.2 with val := some v }) else p)) := by
      intro d0 g; induction g generalizing d0 with
      | nil => intro sl ha; cases sl <;> exact ha
      | cons p gr ih =>
          intro sl ha
          cases sl with | nil => cases ha | cons q sr =>
          rcases p with ⟨k, ik⟩; rcases q with ⟨k2, sk⟩
          rcases ha with ⟨hk, hty, hdep, hle, hfr, his, hrest⟩; subst hk
          simp only [OEnv.setInit, List.map_cons]
          by_cases hkx : (k == x) = true
          · simp only [hkx, ↓reduceIte]
            have hxEq : k = x := beq_iff_eq.mp hkx
            subst hxEq
            refine ⟨rfl, hty, hdep, hle, ?_, (fun _ => rfl), ih ik.depth sr hrest⟩
            have hgrEq : OEnv.setInit gr k = gr := setInit_of_absent hfr
            unfold OEnv.setInit at hgrEq
            rw [hgrEq]; exact hfr
          · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
            have hne : k ≠ x := beq_eq_false_iff_ne.mp hkxf
            simp only [hkxf, Bool.false_eq_true, ↓reduceIte]
            refine ⟨rfl, hty, hdep, hle, ?_, his, ih ik.depth sr hrest⟩
            intro i2 h2
            have hneEq : (OEnv.setInit gr x).lookup k = OEnv.lookup gr k := OEnv.lookup_setInit_ne hne
            unfold OEnv.setInit at hneEq
            rw [hneEq] at h2; exact hfr i2 h2
    exact h1 d (Γ.setMoved x) σClear.slots halignC
  · -- UniqueBoxes: `x` appears at most once in `σClear.slots` and currently has `val = none`,
    -- so inserting `ownedAddrs v` (disjoint from `slotAddrs σClear.slots` and `Nodup`) preserves `Nodup`!
    unfold UniqueBoxes Store.updateSlot; dsimp only
    have hnoneX : ∀ p ∈ σClear.slots, p.1 = x → p.2.val = none := by
      intro p hp hpx
      unfold σClear Store.updateSlot at hp; dsimp only at hp
      rw [List.mem_map] at hp
      obtain ⟨q, _, hq⟩ := hp
      by_cases hqx : (q.1 == x) = true
      · simp only [hqx, ↓reduceIte] at hq; subst hq; rfl
      · simp only [hqx, Bool.false_eq_true, ↓reduceIte] at hq
        subst hq; simp [beq_iff_eq.mpr hpx] at hqx
    have huniqKeys : (Γ.setMoved x).UniqueKeys := slotsAligned_uniqueKeys halignC
    clear hnoLoan hDropAndSet hdropSlots hdC hvalsC hvC hupdEq hsetInitEq
    have hgo : ∀ (d0 : Nat) (g : OEnv) (sl : List (Nat × Slot)),
        SlotsAligned d0 g sl →
        (slotAddrs sl).Nodup →
        (∀ a ∈ Store.ownedAddrs v, a ∉ slotAddrs sl) →
        (∀ p ∈ sl, p.1 = x → p.2.val = none) →
        (slotAddrs (sl.map (fun p => if p.1 == x then (p.1, { p.2 with val := some v }) else p))).Nodup := by
      intro d0 g; induction g generalizing d0 with
      | nil => intro sl ha _ _ _; cases sl with | nil => exact List.nodup_nil | cons _ _ => cases ha
      | cons p gr ih =>
          intro sl ha hu hd hn
          cases sl with | nil => cases ha | cons q sr =>
          rcases p with ⟨k, ik⟩; rcases q with ⟨k2, sk⟩
          rcases ha with ⟨hk, _, _, _, hfr, _, hrest⟩; subst hk
          simp only [List.map_cons]
          by_cases hkx : (k == x) = true
          · have hxEq : k = x := beq_iff_eq.mp hkx
            subst hxEq
            simp only [hkx, ↓reduceIte, slotAddrs]
            have hskNone : sk.val = none := hn (k, sk) (List.mem_cons_self ..) rfl
            simp only [slotAddrs, hskNone] at hu hd
            -- `sr` has no key `k`, so `map` is identity on `sr`!
            have hmapId : sr.map (fun p => if p.1 == k then (p.1, { p.2 with val := some v }) else p) = sr := by
              clear hu hd hn ih
              have go : ∀ (d1 : Nat) (g1 : OEnv) (sl1 : List (Nat × Slot)),
                  (∀ i2, OEnv.lookup g1 k = some i2 → False) → SlotsAligned d1 g1 sl1 →
                  sl1.map (fun p => if p.1 == k then (p.1, { p.2 with val := some v }) else p) = sl1 := by
                intro d1 g1; induction g1 generalizing d1 with
                | nil => intro sl1 _ ha1; cases sl1 with | nil => rfl | cons _ _ => cases ha1
                | cons r gr1 ihr =>
                    intro sl1 hfr1 ha1
                    cases sl1 with | nil => cases ha1 | cons u sr1 =>
                    rcases r with ⟨kr, ikr⟩; rcases u with ⟨kr2, sur⟩
                    rcases ha1 with ⟨hkr, _, _, _, _, _, hr1⟩; subst hkr
                    cases hkrx : (kr == k) with
                    | true => exact False.elim (hfr1 ikr (by simp [OEnv.lookup, List.find?, hkrx]))
                    | false =>
                        simp only [List.map_cons, hkrx, Bool.false_eq_true, ↓reduceIte]
                        rw [ihr ikr.depth sr1 (fun i2 h2 => hfr1 i2 (by simp only [OEnv.lookup, List.find?, hkrx]; exact h2)) hr1]
              exact go ik.depth gr sr hfr hrest
            rw [hmapId, List.nodup_append]
            exact ⟨hnV, hu, fun a ha b hb heq => hd a ha (heq ▸ hb)⟩
          · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
            simp only [hkxf, Bool.false_eq_true, ↓reduceIte, slotAddrs]
            cases hsk : sk.val with
            | none =>
                simp only [slotAddrs, hsk] at hu hd
                exact ih ik.depth sr hrest hu hd (fun r hr => hn r (List.mem_cons_of_mem _ hr))
            | some vk =>
                simp only [slotAddrs, hsk, List.nodup_append] at hu
                rcases hu with ⟨hnk, hnsr, hdisjk⟩
                have hdSr : ∀ a ∈ Store.ownedAddrs v, a ∉ slotAddrs sr :=
                  fun a ha hm => hd a ha (by simp only [slotAddrs, hsk]; exact List.mem_append_right _ hm)
                have hsrNodup := ih ik.depth sr hrest hnsr hdSr (fun r hr => hn r (List.mem_cons_of_mem _ hr))
                -- Any addr in mapped `sr` is in `ownedAddrs v` or `slotAddrs sr`, both disjoint from `ownedAddrs vk`!
                have hsub : ∀ b ∈ slotAddrs (sr.map (fun p => if p.1 == x then (p.1, { p.2 with val := some v }) else p)),
                    b ∈ Store.ownedAddrs v ∨ b ∈ slotAddrs sr := by
                  clear hrest hnk hnsr hdisjk hdSr hsrNodup hd hn ih
                  induction sr with
                  | nil => intro b hb; cases hb
                  | cons u sr1 ihu =>
                      rcases u with ⟨ku, su⟩
                      intro b hb
                      simp only [List.map_cons] at hb
                      by_cases hkux : (ku == x) = true
                      · simp only [hkux, ↓reduceIte, slotAddrs] at hb
                        rcases List.mem_append.mp hb with h1 | h2
                        · exact Or.inl h1
                        · rcases ihu b h2 with h3 | h4
                          · exact Or.inl h3
                          · simp only [slotAddrs]
                            cases hsu : su.val with
                            | none => exact Or.inr h4
                            | some vu => exact Or.inr (List.mem_append_right _ h4)
                      · simp only [hkux, Bool.false_eq_true, ↓reduceIte, slotAddrs] at hb
                        simp only [slotAddrs]
                        cases hsu : su.val with
                        | none => rw [hsu] at hb; exact ihu b hb
                        | some vu =>
                            rw [hsu] at hb
                            rcases List.mem_append.mp hb with h1 | h2
                            · exact Or.inr (List.mem_append_left _ h1)
                            · rcases ihu b h2 with h3 | h4
                              · exact Or.inl h3
                              · exact Or.inr (List.mem_append_right _ h4)
                rw [List.nodup_append]
                refine ⟨hnk, hsrNodup, fun a ha b hb heq => ?_⟩
                subst heq
                rcases hsub a hb with h1 | h2
                · exact hd a h1 (by simp only [slotAddrs, hsk]; exact List.mem_append_left _ ha)
                · exact hdisjk a ha a h2 rfl
    exact hgo d (Γ.setMoved x) σClear.slots halignC huniqC hdisjC hnoneX
  · -- AllValsOk: `x` gets `v` (storable, so `ValOk` is independent of slots/Γ!),
    -- and every other slot's `ValOk` is preserved because `Λ.canWrite x = true` (`loc ≠ x`)!
    have hvalSet : ∀ (heap : List HeapCell) (sl : List (Nat × Slot)) (g : OEnv) (hd : Nat) (w : Val) (tw : OTy),
        ValOk { slots := sl, heap } g Λ hd w tw →
        ValOk { slots := sl.map (fun p => if p.1 == x then (p.1, { p.2 with val := some v }) else p), heap }
              (g.setInit x) Λ hd w tw := by
      intro heap sl g hd w
      induction w with
      | int _ | bool _ | optNone => intro tw hw; cases tw <;> exact hw
      | boxPtr _ =>
          intro tw hw
          cases tw with
          | box inner =>
              obtain ⟨c, hh, hl, hdr, ht, hp, hcv⟩ := hw
              exact ⟨c, hh, hl, hdr, ht, hp, plain_valOk_indep hp hcv⟩
          | _ => cases hw
      | optSome u ih =>
          intro tw hw
          cases tw with | opt inner => exact ih inner hw | _ => cases hw
      | pair a b iha ihb =>
          intro tw hw
          cases tw with | pair ta tb => exact ⟨iha ta hw.1, ihb tb hw.2⟩ | _ => cases hw
      | refPtr loc isMut =>
          intro tw hw
          cases tw with
          | ref isMut' inner =>
              obtain ⟨hm, ⟨l, hl, hown, hld⟩, locInfo, hloc, hinit, hdep, hty, hopt, hmut⟩ := hw
              have hne : loc ≠ x := by rw [← hown]; exact hnoLoan l hl
              refine ⟨hm, ⟨l, hl, hown, hld⟩, locInfo, ?_, hinit, hdep, hty, ?_, hmut⟩
              · rw [OEnv.lookup_setInit_ne hne]; exact hloc
              · intro ho
                obtain ⟨ts, tv, hts, htv⟩ := hopt ho
                exact ⟨ts, tv, by
                  have := Store.lookupSlot_updateSlot_ne (σ := { slots := sl, heap })
                    (f := fun s0 => { s0 with val := some v }) hne
                  unfold Store.updateSlot at this; rw [this]; exact hts, htv⟩
          | _ => cases hw
    -- Note: `x`'s type in `Γ.setMoved x` is `info.ty`
    have htyX : ∀ p ∈ σClear.slots, p.1 = x → p.2.ty = info.ty := by
      intro p hp hpx
      obtain ⟨s0, hf0, hty0, _, _, _⟩ := aligned_lookup hok.aligned hlook
      -- In `σClear.slots`, every entry with key `x` came from `σ.slots` with key `x`, whose type is `info.ty`!
      have htyOrig : ∀ (d0 : Nat) (g : OEnv) (sl : List (Nat × Slot)),
          SlotsAligned d0 g sl → g.lookup x = some info →
          ∀ q ∈ sl, q.1 = x → q.2.ty = info.ty := by
        intro d0 g; induction g generalizing d0 with
        | nil => intro sl _ hl; simp [OEnv.lookup] at hl
        | cons r gr ih =>
            intro sl ha hl q hq hqx
            cases sl with | nil => cases ha | cons u sr =>
            rcases r with ⟨k, ik⟩; rcases u with ⟨k2, su⟩
            rcases ha with ⟨hk, htyu, _, _, hfr, _, hr⟩; subst hk
            simp only [OEnv.lookup, List.find?] at hl
            rcases List.mem_cons.mp hq with rfl | hq'
            · dsimp only at hqx; subst hqx
              simp only [beq_self_eq_true, Option.map_some, Option.some.injEq] at hl
              subst hl; exact htyu.symm
            · by_cases hkx : (k == x) = true
              · have hxEq : k = x := beq_iff_eq.mp hkx
                subst hxEq
                -- `q ∈ sr` with `q.1 = k`, impossible since `hfr` says `gr` has no `k`!
                have hnone : ∀ (d1 : Nat) (g1 : OEnv) (sl1 : List (Nat × Slot)),
                    SlotsAligned d1 g1 sl1 → (∀ i2, OEnv.lookup g1 k = some i2 → False) →
                    ∀ u1 ∈ sl1, u1.1 ≠ k := by
                  intro d1 g1; induction g1 generalizing d1 with
                  | nil => intro sl1 ha1 _ u1 hu1; cases sl1 with | nil => cases hu1 | cons _ _ => cases ha1
                  | cons r1 gr1 ih1 =>
                      intro sl1 ha1 hfr1 u1 hu1
                      cases sl1 with | nil => cases ha1 | cons v1 sr1 =>
                      rcases r1 with ⟨kr, ikr⟩; rcases v1 with ⟨kr2, svr⟩
                      rcases ha1 with ⟨hkr, _, _, _, _, _, hr1⟩; subst hkr
                      cases hkrk : (kr == k) with
                      | true => exact False.elim (hfr1 ikr (by simp [OEnv.lookup, List.find?, hkrk]))
                      | false =>
                          rcases List.mem_cons.mp hu1 with rfl | hu1'
                          · exact beq_eq_false_iff_ne.mp hkrk
                          · exact ih1 ikr.depth sr1 hr1
                              (fun i2 h2 => hfr1 i2 (by simp only [OEnv.lookup, List.find?, hkrk]; exact h2))
                              u1 hu1'
                exact False.elim (hnone ik.depth gr sr hr hfr q hq' hqx)
              · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
                rw [hkxf] at hl
                exact ih ik.depth sr hr hl q hq' hqx
      unfold σClear Store.updateSlot at hp; dsimp only at hp
      rw [List.mem_map] at hp
      obtain ⟨q, hq, hqp⟩ := hp
      have hqOrig : q ∈ σ.slots := by
        unfold σDropped at hq
        cases hsv : s.val with
        | none => rw [hsv] at hq; exact hq
        | some oldV => rw [hsv, dropVal_slots_eq] at hq; exact hq
      by_cases hqx : (q.1 == x) = true
      · simp only [hqx, ↓reduceIte] at hqp; subst hqp
        exact htyOrig d Γ σ.slots hok.aligned hlook q hqOrig (beq_iff_eq.mp hqx)
      · simp only [hqx, Bool.false_eq_true, ↓reduceIte] at hqp; subst hqp
        exact htyOrig d Γ σ.slots hok.aligned hlook q hqOrig hpx
    clear hnoLoan hDropAndSet hdropSlots hdC huniqC hdisjC hupdEq hsetInitEq
    have hgo : ∀ (g : OEnv) (sl : List (Nat × Slot)),
        AllValsOk σClear.heap g sl Λ →
        (∀ p ∈ sl, p.1 = x → p.2.ty = info.ty) →
        AllValsOk σClear.heap (g.setInit x)
          (sl.map (fun p => if p.1 == x then (p.1, { p.2 with val := some v }) else p)) Λ := by
      intro g; induction g with
      | nil => intro sl ha _; cases sl <;> exact ha
      | cons p gr ih =>
          intro sl ha htySl
          cases sl with | nil => exact ha | cons q sr =>
          rcases p with ⟨k, ik⟩; rcases q with ⟨k2, sk⟩
          simp only [OEnv.setInit, List.map_cons]
          have htail := ih sr ha.2 (fun r hr => htySl r (List.mem_cons_of_mem _ hr))
          by_cases hkx : (k2 == x) = true
          · have hxEq : k2 = x := beq_iff_eq.mp hkx
            have hskTy : sk.ty = info.ty := htySl (k2, sk) (List.mem_cons_self ..) hxEq
            by_cases hk1 : (k == x) = true
            · simp only [hkx, hk1, ↓reduceIte]
              refine ⟨fun w hw => ?_, htail⟩
              cases hw; rw [hskTy]; exact storable_valOk_indep_slots hnotScoped hvC
            · simp only [hkx, hk1, Bool.false_eq_true, ↓reduceIte]
              refine ⟨fun w hw => ?_, htail⟩
              cases hw; rw [hskTy]; exact storable_valOk_indep_slots hnotScoped hvC
          · have hkxf : (k2 == x) = false := Bool.eq_false_iff.mpr hkx
            by_cases hk1 : (k == x) = true
            · simp only [hkxf, hk1, Bool.false_eq_true, ↓reduceIte]
              exact ⟨fun w hw => hvalSet σClear.heap sr gr sk.depth w sk.ty (ha.1 w hw), htail⟩
            · simp only [hkxf, hk1, Bool.false_eq_true, ↓reduceIte]
              exact ⟨fun w hw => hvalSet σClear.heap sr gr sk.depth w sk.ty (ha.1 w hw), htail⟩
    exact hgo (Γ.setMoved x) σClear.slots hvalsC htyX
  · -- LoansOk
    rw [hsetInitEq]
    refine ⟨hok.loansOk.1, ?_⟩
    intro l hl
    obtain ⟨lInfo, hll, hli, hld⟩ := hok.loansOk.2 l hl
    have hne : l.owner ≠ x := hnoLoan l hl
    exact ⟨lInfo, by rw [OEnv.lookup_setInit_ne hne]; exact hll, hli, hld⟩

theorem updateSlot_int_preserves {d Γ Λ σ loc ts n}
    (hok : StoreOk d Γ Λ σ)
    (hfind : σ.lookupSlot loc = some ts)
    (hval : (ts.ty = .int ∧ ∃ m, ts.val = some (.int m)) ∨
            (ts.ty = .opt .int ∧ ∃ m, ts.val = some (.optSome (.int m)))) :
    let newVal := if ts.ty == .int then Val.int n else Val.optSome (.int n)
    StoreOk d Γ Λ (σ.updateSlot loc (fun s0 => { s0 with val := some newVal })) := by
  intro newVal
  have hnewPlain : newVal = .int n ∨ newVal = .optSome (.int n) := by
    by_cases h : (ts.ty == .int) = true <;> simp [newVal, h]
  have hnewAddrs : Store.ownedAddrs newVal = [] := by
    rcases hnewPlain with h | h <;> rw [h] <;> rfl
  have htsTy : ∀ p ∈ σ.slots, p.1 = loc → p.2.ty = ts.ty ∧ p.2.val = ts.val := by
    intro p hp hpl
    have hgo : ∀ (d0 : Nat) (g : OEnv) (sl : List (Nat × Slot)),
        SlotsAligned d0 g sl → (sl.find? (fun q => q.1 == loc)).map Prod.snd = some ts →
        ∀ q ∈ sl, q.1 = loc → q.2.ty = ts.ty ∧ q.2.val = ts.val := by
      intro d0 g; induction g generalizing d0 with
      | nil => intro sl ha hf; cases sl with | nil => simp [List.find?] at hf | cons _ _ => cases ha
      | cons r gr ih =>
          intro sl ha hf q hq hql
          cases sl with | nil => cases ha | cons u sr =>
          rcases r with ⟨k, ik⟩; rcases u with ⟨k2, su⟩
          rcases ha with ⟨hk, _, _, _, hfr, _, hr⟩; subst hk
          simp only [List.find?] at hf
          rcases List.mem_cons.mp hq with rfl | hq'
          · dsimp only at hql; subst hql
            simp only [beq_self_eq_true, Option.map_some, Option.some.injEq] at hf
            subst hf; exact ⟨rfl, rfl⟩
          · by_cases hkl : (k == loc) = true
            · have hkEq : k = loc := beq_iff_eq.mp hkl; subst hkEq
              have hnone : ∀ (d1 : Nat) (g1 : OEnv) (sl1 : List (Nat × Slot)),
                  SlotsAligned d1 g1 sl1 → (∀ i2, OEnv.lookup g1 k = some i2 → False) →
                  ∀ u1 ∈ sl1, u1.1 ≠ k := by
                intro d1 g1; induction g1 generalizing d1 with
                | nil => intro sl1 ha1 _ u1 hu1; cases sl1 with | nil => cases hu1 | cons _ _ => cases ha1
                | cons r1 gr1 ih1 =>
                    intro sl1 ha1 hfr1 u1 hu1
                    cases sl1 with | nil => cases ha1 | cons v1 sr1 =>
                    rcases r1 with ⟨kr, ikr⟩; rcases v1 with ⟨kr2, svr⟩
                    rcases ha1 with ⟨hkr, _, _, _, _, _, hr1⟩; subst hkr
                    cases hkrk : (kr == k) with
                    | true => exact False.elim (hfr1 ikr (by simp [OEnv.lookup, List.find?, hkrk]))
                    | false =>
                        rcases List.mem_cons.mp hu1 with rfl | hu1'
                        · exact beq_eq_false_iff_ne.mp hkrk
                        · exact ih1 ikr.depth sr1 hr1
                            (fun i2 h2 => hfr1 i2 (by simp only [OEnv.lookup, List.find?, hkrk]; exact h2))
                            u1 hu1'
              exact False.elim (hnone ik.depth gr sr hr hfr q hq' hql)
            · have hklf : (k == loc) = false := Bool.eq_false_iff.mpr hkl
              rw [hklf] at hf
              exact ih ik.depth sr hr hf q hq' hql
    exact hgo d Γ σ.slots hok.aligned hfind p hp hpl
  refine ⟨?_, hok.dropOnce, ?_, ?_, hok.loansOk⟩
  · -- SlotsAligned
    have h1 : ∀ (d0 : Nat) (g : OEnv) (sl : List (Nat × Slot)),
        SlotsAligned d0 g sl →
        SlotsAligned d0 g (sl.map (fun p => if p.1 == loc then (p.1, { p.2 with val := some newVal }) else p)) := by
      intro d0 g; induction g generalizing d0 with
      | nil => intro sl ha; cases sl <;> exact ha
      | cons p gr ih =>
          intro sl ha; cases sl with | nil => cases ha | cons q sr =>
          rcases p with ⟨k, ik⟩; rcases q with ⟨k2, sk⟩
          rcases ha with ⟨hk, hty, hdep, hle, hfr, his, hr⟩; subst hk
          simp only [List.map_cons]
          by_cases hkl : (k == loc) = true
          · simp only [hkl, ↓reduceIte]
            exact ⟨rfl, hty, hdep, hle, hfr, (fun _ => rfl), ih ik.depth sr hr⟩
          · simp only [hkl, Bool.false_eq_true, ↓reduceIte]
            exact ⟨rfl, hty, hdep, hle, hfr, his, ih ik.depth sr hr⟩
    exact h1 d Γ σ.slots hok.aligned
  · -- UniqueBoxes: `slotAddrs` is completely unchanged since old & new values have `ownedAddrs = []`!
    unfold UniqueBoxes Store.updateSlot; dsimp only
    have haddrsEq : ∀ sl : List (Nat × Slot),
        (∀ p ∈ sl, p.1 = loc → p.2.ty = ts.ty ∧ p.2.val = ts.val) →
        slotAddrs (sl.map (fun p => if p.1 == loc then (p.1, { p.2 with val := some newVal }) else p)) =
        slotAddrs sl := by
      intro sl hts
      induction sl with
      | nil => rfl
      | cons p sr ih =>
          rcases p with ⟨k, sk⟩
          simp only [List.map_cons]
          by_cases hkl : (k == loc) = true
          · have hkEq : k = loc := beq_iff_eq.mp hkl
            obtain ⟨_, hskv⟩ := hts (k, sk) (List.mem_cons_self ..) hkEq
            dsimp only at hskv
            simp only [hkl, ↓reduceIte, slotAddrs, hnewAddrs, List.nil_append, hskv]
            rcases hval with ⟨_, m, hm⟩ | ⟨_, m, hm⟩
            · rw [hm]; simp only [Store.ownedAddrs, List.nil_append]
              exact ih (fun r hr => hts r (List.mem_cons_of_mem _ hr))
            · rw [hm]; simp only [Store.ownedAddrs, List.nil_append]
              exact ih (fun r hr => hts r (List.mem_cons_of_mem _ hr))
          · simp only [hkl, Bool.false_eq_true, ↓reduceIte, slotAddrs]
            cases hskv : sk.val with
            | none => exact ih (fun r hr => hts r (List.mem_cons_of_mem _ hr))
            | some vk => exact congrArg (Store.ownedAddrs vk ++ ·) (ih (fun r hr => hts r (List.mem_cons_of_mem _ hr)))
    rw [haddrsEq σ.slots htsTy]
    exact hok.uniqueBoxes
  · -- AllValsOk
    have hvalUpd : ∀ (heap : List HeapCell) (sl : List (Nat × Slot)) (g : OEnv) (hd : Nat) (w : Val) (tw : OTy),
        (∀ p ∈ sl, p.1 = loc → p.2.ty = ts.ty ∧ p.2.val = ts.val) →
        ValOk { slots := sl, heap } g Λ hd w tw →
        ValOk { slots := sl.map (fun p => if p.1 == loc then (p.1, { p.2 with val := some newVal }) else p), heap }
              g Λ hd w tw := by
      intro heap sl g hd w
      induction w with
      | int _ | bool _ | optNone => intro tw _ hw; cases tw <;> exact hw
      | boxPtr _ =>
          intro tw _ hw
          cases tw with
          | box inner =>
              obtain ⟨c, hh, hl, hdr, ht, hp, hcv⟩ := hw
              exact ⟨c, hh, hl, hdr, ht, hp, plain_valOk_indep hp hcv⟩
          | _ => cases hw
      | optSome u ih =>
          intro tw hts hw
          cases tw with | opt inner => exact ih inner hts hw | _ => cases hw
      | pair a b iha ihb =>
          intro tw hts hw
          cases tw with | pair ta tb => exact ⟨iha ta hts hw.1, ihb tb hts hw.2⟩ | _ => cases hw
      | refPtr loc2 isMut =>
          intro tw hts hw
          cases tw with
          | ref isMut' inner =>
              obtain ⟨hm, hloan, locInfo, hloc, hinit, hdep, hty, hopt, hmut⟩ := hw
              refine ⟨hm, hloan, locInfo, hloc, hinit, hdep, hty, ?_, hmut⟩
              intro ho
              obtain ⟨ts2, tv2, hts2, htv2⟩ := hopt ho
              by_cases hll : loc2 = loc
              · subst hll
                have hmem : ∃ p ∈ sl, p.1 = loc2 ∧ p.2 = ts2 := by
                  unfold Store.lookupSlot at hts2
                  cases hf : sl.find? (fun p => p.1 == loc2) with
                  | none => rw [hf] at hts2; cases hts2
                  | some p =>
                      rw [hf] at hts2; simp only [Option.map_some, Option.some.injEq] at hts2
                      have hpred := List.find?_some hf
                      exact ⟨p, List.mem_of_find?_eq_some hf, beq_iff_eq.mp hpred, hts2⟩
                obtain ⟨p, hpm, hpl, hps⟩ := hmem
                have hoptTs : ts.ty = .opt .int := by
                  rcases hval with ⟨_, m, hm⟩ | ⟨h1, _⟩
                  · have hvalEq : ts2.val = ts.val := by rw [← hps]; exact (hts p hpm hpl).2
                    rw [hm] at hvalEq; rw [htv2] at hvalEq; cases hvalEq
                  · exact h1
                have hnewOpt : newVal = .optSome (.int n) := by simp [newVal, hoptTs]
                have hup := Store.lookupSlot_updateSlot_eq (σ := { slots := sl, heap })
                  (f := fun s0 => { s0 with val := some newVal }) hts2
                unfold Store.updateSlot at hup
                exact ⟨{ ts2 with val := some newVal }, .int n, hup, by simp [hnewOpt]⟩
              · have hup := Store.lookupSlot_updateSlot_ne (σ := { slots := sl, heap })
                  (f := fun s0 => { s0 with val := some newVal }) hll
                unfold Store.updateSlot at hup
                exact ⟨ts2, tv2, by rw [hup]; exact hts2, htv2⟩
          | _ => cases hw
    have hgo : ∀ (g : OEnv) (sl : List (Nat × Slot)),
        AllValsOk σ.heap g sl Λ →
        (∀ p ∈ sl, p.1 = loc → p.2.ty = ts.ty ∧ p.2.val = ts.val) →
        AllValsOk σ.heap g
          (sl.map (fun p => if p.1 == loc then (p.1, { p.2 with val := some newVal }) else p)) Λ := by
      intro g; induction g with
      | nil => intro sl ha _; cases sl <;> exact ha
      | cons p gr ih =>
          intro sl ha hts
          cases sl with | nil => exact ha | cons q sr =>
          rcases p with ⟨k, ik⟩; rcases q with ⟨k2, sk⟩
          simp only [List.map_cons]
          have htsSr := fun r hr => hts r (List.mem_cons_of_mem _ hr)
          have htail := ih sr ha.2 htsSr
          by_cases hkl : (k2 == loc) = true
          · have hkEq : k2 = loc := beq_iff_eq.mp hkl
            obtain ⟨hskTy, _⟩ := hts (k2, sk) (List.mem_cons_self ..) hkEq
            simp only [hkl, ↓reduceIte]
            refine ⟨fun w hw => ?_, htail⟩
            cases hw; rw [hskTy]
            rcases hval with ⟨h1, _⟩ | ⟨h1, _⟩
            · simp [newVal, h1, ValOk]
            · simp [newVal, h1, ValOk]
          · simp only [hkl, Bool.false_eq_true, ↓reduceIte]
            exact ⟨fun w hw => hvalUpd σ.heap sr gr sk.depth w sk.ty htsSr (ha.1 w hw), htail⟩
    exact hgo Γ σ.slots hok.valsOk htsTy

/-! ### 3. End-to-End Theorem O1 (`coreO_stmt_sound`, `coreO_block_sound`, `coreO_e2e_sound`) -/

mutual

/-- **Theorem O1 (Statement Progress & Preservation, `docs/formal-core.md` Part II §1.3):**
    Executing any well-typed Core-O statement in a well-formed store `StoreOk`
    never gets `stuck` and preserves `StoreOk` (including `DropAtMostOnce` and
    `DeclOrderOutlives`). -/
theorem coreO_stmt_sound {d Γ Λ σ s Γ' Λ'}
    (hok : StoreOk d Γ Λ σ) (hs : StmtOk Γ Λ d s Γ' Λ') :
    ∃ σ', evalStmt d σ s = .ok σ' ∧ StoreOk d Γ' Λ' σ' := by
  cases hs with
  | @letBind _ _ _ x isMut t r Γ1 Λ1 hfresh hr =>
      obtain ⟨v, σ1, hev, hok1, hval, hdisj, hnv⟩ := evalRVal_sound hok hr
      have hfresh1 : Γ1.fresh x = true := rvalOk_fresh hr hfresh
      have habs1 : ∀ info2, OEnv.lookup Γ1 x = some info2 → False := by
        intro i2 h2
        have hnone : Γ1.lookup x = none := Option.isNone_iff_eq_none.mp hfresh1
        rw [hnone] at h2; cases h2
      let sNew : Slot := { ty := t, depth := d, val := some v }
      let σ' := σ1.pushSlot x sNew
      refine ⟨σ', by simp [evalStmt, hev, σ', sNew], ?_⟩
      refine ⟨⟨rfl, rfl, rfl, Nat.le_refl d, habs1, (fun _ => rfl), hok1.aligned⟩,
              hok1.dropOnce, ?_, ?_, ?_⟩
      · unfold UniqueBoxes σ' Store.pushSlot; simp only [slotAddrs, sNew]
        rw [List.nodup_append]
        exact ⟨hnv, hok1.uniqueBoxes, fun a ha b hb heq => hdisj a ha (heq ▸ hb)⟩
      · exact ⟨fun w hw => by cases hw; exact hval, hok1.valsOk⟩
      · refine ⟨hok1.loansOk.1, ?_⟩
        intro l hl
        obtain ⟨lInfo, hll, hli, hld⟩ := hok1.loansOk.2 l hl
        have hne : x ≠ l.owner := fun heq => habs1 lInfo (heq ▸ hll)
        exact ⟨lInfo, by simp only [OEnv.lookup, List.find?, beq_eq_false_iff_ne.mpr hne]; exact hll, hli, hld⟩
  | @assign _ _ _ x info r Γ1 Λ1 hlook _ _ hnotScoped _ hr hwrite1 =>
      obtain ⟨v, σ1, hev, hok1, hval, hdisj, hnv⟩ := evalRVal_sound hok hr
      -- `x` still exists in `Γ1` with the same type `info.ty`
      have hlook1 : ∃ info1, Γ1.lookup x = some info1 ∧ info1.ty = info.ty := by
        have hgen : ∀ {tR}, RValOk Γ Λ d r tR Γ1 Λ' → ∃ info1, Γ1.lookup x = some info1 ∧ info1.ty = info.ty := by
          intro tR hr'
          cases hr' with
          | @moveVar y _ _ _ _ _ =>
              by_cases hxy : x = y
              · subst hxy
                have hmov : ∀ (g : OEnv) (i0 : SlotInfo), g.lookup x = some i0 →
                    (g.setMoved x).lookup x = some { i0 with init := false } := by
                  intro g i0 h0; induction g with
                  | nil => simp [OEnv.lookup] at h0
                  | cons p rest ih =>
                      rcases p with ⟨k, ik⟩
                      simp only [OEnv.lookup, List.find?] at h0
                      simp only [OEnv.setMoved, List.map_cons, OEnv.lookup, List.find?]
                      by_cases hkx : (k == x) = true
                      · rw [hkx] at h0; simp only [Option.map_some, Option.some.injEq] at h0
                        subst h0; simp only [hkx, ↓reduceIte, Option.map_some]
                      · have hkxf : (k == x) = false := Bool.eq_false_iff.mpr hkx
                        rw [hkxf] at h0; simp only [hkxf, Bool.false_eq_true, ↓reduceIte]
                        exact ih h0
                exact ⟨{ info with init := false }, hmov Γ info hlook, rfl⟩
              · exact ⟨info, by rw [OEnv.lookup_setMoved_ne hxy]; exact hlook, rfl⟩
          | _ => exact ⟨info, hlook, rfl⟩
        exact hgen hr
      obtain ⟨info1, hl1, hty1⟩ := hlook1
      obtain ⟨s1, hf1, _, _, _, _⟩ := aligned_lookup hok1.aligned hl1
      have hns1 : info1.ty.isScoped = false := by rw [hty1]; exact hnotScoped
      have hval1 : ValOk σ1 Γ1 Λ' d v info1.ty := by rw [hty1]; exact hval
      have hpres := updateSlot_storable_preserves hok1 hl1 hf1 hns1 hwrite1 hval1 hdisj hnv
      exact ⟨_, by simp only [evalStmt, hev, Store.lookupSlot, hf1]; rfl, hpres⟩
  | @writeDerefRef _ _ _ r info n hlook hinit hty _ =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty, hty] at hvok
          cases v with
          | refPtr loc isMut =>
              obtain ⟨hm, _, locInfo, hloc, hlocInit, _, hlocTy, hlocOpt, _⟩ := hvok
              subst hm
              obtain ⟨ts, htfind, htsty, _, htis, htmem⟩ := aligned_lookup hok.aligned hloc
              have htsome := htis hlocInit
              rcases hlocTy with hEq | hOpt
              · cases htv : ts.val with
                | none => simp [htv] at htsome
                | some tv =>
                    have htvok := allValsOk_mem hok.aligned hok.valsOk htmem htv
                    rw [← htsty, hEq] at htvok
                    cases tv with
                    | int m =>
                        have hpres := updateSlot_int_preserves (n := n) hok htfind
                          (Or.inl ⟨by rw [← htsty, hEq], m, htv⟩)
                        have hnewEq : (if ts.ty == OTy.int then Val.int n else Val.optSome (Val.int n)) = Val.int n := by
                          simp [← htsty, hEq]
                        rw [hnewEq] at hpres
                        exact ⟨_, by simp [evalStmt, Store.lookupSlot, hfind, hv, htfind, htv], hpres⟩
                    | _ => cases htvok
              · obtain ⟨ts0, tv, hts0, htv0⟩ := hlocOpt hOpt
                unfold Store.lookupSlot at hts0
                rw [htfind] at hts0; cases hts0
                have htvok := allValsOk_mem hok.aligned hok.valsOk htmem htv0
                rw [← htsty, hOpt] at htvok
                cases tv with
                | int m =>
                    have hpres := updateSlot_int_preserves (n := n) hok htfind
                      (Or.inr ⟨by rw [← htsty, hOpt], m, htv0⟩)
                    have hnewEq : (if ts.ty == OTy.int then Val.int n else Val.optSome (Val.int n)) = Val.optSome (Val.int n) := by
                      simp [← htsty, hOpt]
                    rw [hnewEq] at hpres
                    exact ⟨_, by simp [evalStmt, Store.lookupSlot, hfind, hv, htfind, htv0], hpres⟩
                | _ => cases htvok
          | _ => cases hvok
  | @writeDerefBox _ _ _ r info n hlook hinit _ hty _ =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some v =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty, hty] at hvok
          cases v with
          | boxPtr addr =>
              obtain ⟨c, hh, hl, _, hcty, _, _⟩ := hvok
              have hvals' : AllValsOk (σ.writeHeap addr (.int n)).heap Γ σ.slots Λ := by
                have hcell : ∃ c0, σ.lookupHeap addr = some c0 ∧ c0.ty = .int := ⟨c, hh, hcty⟩
                have hgo : ∀ (g : OEnv) (sl : List (Nat × Slot)),
                    AllValsOk σ.heap g sl Λ →
                    AllValsOk (σ.writeHeap addr (.int n)).heap g sl Λ := by
                  intro g; induction g with
                  | nil => intro sl ha; cases sl <;> exact ha
                  | cons p gr ih =>
                      intro sl ha; cases sl with | nil => exact ha | cons q sr =>
                      exact ⟨fun w hw => ValOk.mono_writeHeap (σ := { slots := sr, heap := σ.heap }) hcell (ha.1 w hw),
                             ih sr ha.2⟩
                exact hgo Γ σ.slots hok.valsOk
              exact ⟨σ.writeHeap addr (.int n),
                     by simp [evalStmt, Store.lookupSlot, hfind, hv, hh, hl],
                     ⟨hok.aligned, writeHeap_dropOnce hok.dropOnce, hok.uniqueBoxes, hvals', hok.loansOk⟩⟩
          | _ => cases hvok
  | callExcl hl1 hi1 hl2 hi2 _ _ _ _ _ =>
      obtain ⟨s1, hf1, _, _, his1, _⟩ := aligned_lookup hok.aligned hl1
      obtain ⟨s2, hf2, _, _, his2, _⟩ := aligned_lookup hok.aligned hl2
      exact ⟨σ, by simp [evalStmt, Store.lookupSlot, hf1, hf2, his1 hi1, his2 hi2], hok⟩
  | block hb =>
      have hok1 : StoreOk (d + 1) Γ Λ σ :=
        ⟨hok.aligned.weakenDepth (Nat.le_succ d), hok.dropOnce, hok.uniqueBoxes, hok.valsOk,
         ⟨fun l hl => Nat.le_succ_of_le (hok.loansOk.1 l hl), hok.loansOk.2⟩⟩
      obtain ⟨σ', hev, hok'⟩ := coreO_block_sound hok1 hb
      exact ⟨σ'.popDepth (d + 1), by simp [evalStmt, hev], popDepth_preserves_storeOk hok'⟩
  | @ifLetScoped _ _ _ v isMut recv info inner body Γ' Λ' hfresh hlook hinit hty _ haccess hb =>
      obtain ⟨s, hfind, hsty, _, his, hmem⟩ := aligned_lookup hok.aligned hlook
      have hsome := his hinit
      have hsty' := hsty.symm.trans hty
      cases hv : s.val with
      | none => simp [hv] at hsome
      | some w =>
          have hvok := allValsOk_mem hok.aligned hok.valsOk hmem hv
          rw [← hsty, hty] at hvok
          have habs : ∀ info2, OEnv.lookup Γ v = some info2 → False := by
            intro i2 h2
            have hnone : Γ.lookup v = none := Option.isNone_iff_eq_none.mp hfresh
            rw [hnone] at h2; cases h2
          cases w with
          | optNone =>
              -- Branch not taken: store stays `σ`; by `blockOk_outer_effect`, `Λ'.popAt (d+1) = Λ`
              -- and `OuterShrink Λ Γ (Γ'.popDepth (d+1))`, so `StoreOk` holds for `σ`!
              have huniqBody : OEnv.UniqueKeys ((v, { ty := .ref isMut inner, isMut := false, depth := d + 1, init := true }) :: Γ) :=
                ⟨habs, slotsAligned_uniqueKeys hok.aligned⟩
              obtain ⟨hpopL, hshG, _⟩ := blockOk_outer_effect huniqBody hb
              have hΛEq : Λ'.popAt (d + 1) = Λ := by
                have h1 : Λ'.popAt (d + 1) = Λ.popAt (d + 1) := by simpa [LoanStack.popAt] using hpopL
                rw [h1, LoanStack.popAt_of_bounded hok.loansOk.1]
              have hΓPop : Γ.popDepth (d + 1) = Γ := by
                apply popDepth_of_le
                intro p hp
                -- Every slot in `Γ` has `depth ≤ d`
                have hleAll : ∀ (d0 : Nat) (g : OEnv) (sl : List (Nat × Slot)),
                    SlotsAligned d0 g sl → ∀ q ∈ g, q.2.depth ≤ d0 := by
                  intro d0 g; induction g generalizing d0 with
                  | nil => intro sl _ q hq; cases hq
                  | cons a ra ih =>
                      intro sl ha q hq
                      cases sl with | nil => cases ha | cons b rb =>
                      rcases ha with ⟨_, _, _, hle, _, _, hr⟩
                      rcases List.mem_cons.mp hq with rfl | hq'
                      · exact hle
                      · exact Nat.le_trans (ih a.2.depth rb hr q hq') hle
                exact hleAll d Γ σ.slots hok.aligned p hp
              have hsh : OuterShrink Λ Γ (Γ'.popDepth (d + 1)) := by
                have h1 : OuterShrink (Λ.popAt (d + 1)) (Γ.popDepth (d + 1)) (Γ'.popDepth (d + 1)) := by
                  simpa [LoanStack.popAt, OEnv.popDepth] using hshG
                rw [LoanStack.popAt_of_bounded hok.loansOk.1, hΓPop] at h1
                exact h1
              rw [hΛEq]
              exact ⟨σ, by simp [evalStmt, Store.lookupSlot, hfind, hsty', hv], hsh.preserves_storeOk hok⟩
          | optSome tv =>
              -- Branch taken: push `v : ref isMut inner` + loan on `recv` at depth `d + 1`, run `body`, pop!
              let l : Loan := { owner := recv, isMut, depth := d + 1 }
              let sNew : Slot := { ty := .ref isMut inner, depth := d + 1, val := some (.refPtr recv isMut) }
              let σ0 := σ.pushSlot v sNew
              have hdep : info.depth ≤ d := slotsAligned_depth_le hok.aligned hlook
              have hdep1 : info.depth ≤ d + 1 := Nat.le_succ_of_le hdep
              have hmutCond : isMut = true → info.isMut = true := by
                intro hm; rw [hm] at haccess; exact haccess.1
              have hvalNew : ValOk σ Γ (l :: Λ) (d + 1) (.refPtr recv isMut) (.ref isMut inner) :=
                ⟨rfl, ⟨l, List.mem_cons_self .., rfl, Nat.le_refl (d + 1)⟩,
                 info, hlook, hinit, hdep1, Or.inr hty,
                 (fun _ => ⟨s, tv, hfind, hv⟩), hmutCond⟩
              have hok0 : StoreOk (d + 1)
                  ((v, { ty := .ref isMut inner, isMut := false, depth := d + 1, init := true }) :: Γ)
                  (l :: Λ) σ0 := by
                refine ⟨⟨rfl, rfl, rfl, Nat.le_refl (d + 1), habs, (fun _ => rfl),
                         hok.aligned.weakenDepth (Nat.le_succ d)⟩,
                        hok.dropOnce, ?_, ?_, ?_⟩
                · unfold UniqueBoxes σ0 Store.pushSlot; simp [slotAddrs, sNew, Store.ownedAddrs]
                  exact hok.uniqueBoxes
                · exact ⟨fun w hw => by cases hw; exact hvalNew,
                         AllValsOk.mono_loans (fun _ hm => List.mem_cons_of_mem _ hm) hok.valsOk⟩
                · refine ⟨LoanStack.push_bounded (fun l' hl' => Nat.le_succ_of_le (hok.loansOk.1 l' hl')), ?_⟩
                  intro l' hl'
                  rcases List.mem_cons.mp hl' with rfl | hm
                  · have hne : v ≠ recv := fun heq => habs info (heq ▸ hlook)
                    exact ⟨info, by simp only [OEnv.lookup, List.find?, l, beq_eq_false_iff_ne.mpr hne]; exact hlook,
                           hinit, hdep1⟩
                  · obtain ⟨lInfo, hll, hli, hld⟩ := hok.loansOk.2 l' hm
                    have hne : v ≠ l'.owner := fun heq => habs lInfo (heq ▸ hll)
                    exact ⟨lInfo, by simp only [OEnv.lookup, List.find?, beq_eq_false_iff_ne.mpr hne]; exact hll,
                           hli, hld⟩
              obtain ⟨σ', hev, hok'⟩ := coreO_block_sound hok0 hb
              exact ⟨σ'.popDepth (d + 1),
                     by simp [evalStmt, Store.lookupSlot, hfind, hsty', hv, σ0, sNew, hev],
                     popDepth_preserves_storeOk hok'⟩
          | _ => cases hvok

/-- **Theorem O1 (Block Progress & Preservation):**
    Executing any well-typed Core-O block never gets `stuck` and preserves `StoreOk`. -/
theorem coreO_block_sound {d Γ Λ σ body Γ' Λ'}
    (hok : StoreOk d Γ Λ σ) (hb : BlockOk Γ Λ d body Γ' Λ') :
    ∃ σ', evalBlock d σ body = .ok σ' ∧ StoreOk d Γ' Λ' σ' := by
  cases hb with
  | nil => exact ⟨σ, rfl, hok⟩
  | cons hs hss =>
      obtain ⟨σ1, hev1, hok1⟩ := coreO_stmt_sound hok hs
      obtain ⟨σ2, hev2, hok2⟩ := coreO_block_sound hok1 hss
      exact ⟨σ2, by simp [evalBlock, hev1, hev2], hok2⟩

end

/-- **End-to-End Core-O Soundness (Theorems O1 + O2 composed):**
    Any Core-O program accepted by the executable algorithmic checker
    `checkBlock [] [] 0 body = some (Γ', Λ')` runs from the empty store without
    ever reaching `stuck`, preserves **Declaration-Order Outlives** (Corollary 1b),
    and drops every `Box` heap cell at most once (Corollary 1a). -/
theorem coreO_e2e_sound {body Γ' Λ'}
    (hcheck : checkBlock [] [] 0 body = some (Γ', Λ')) :
    ∃ σ', evalBlock 0 { slots := [], heap := [] } body = .ok σ' ∧
      StoreOk 0 Γ' Λ' σ' ∧ σ'.DropAtMostOnce := by
  obtain ⟨σ', hev, hok⟩ := coreO_block_sound emptyStoreOk (coreO_block_algo_sound hcheck)
  exact ⟨σ', hev, hok, drop_at_most_once hok⟩

end BunnyHopper.CoreO
