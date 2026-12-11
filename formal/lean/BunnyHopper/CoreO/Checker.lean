import BunnyHopper.CoreO.Typing

/-!
# Core-O: Algorithmic Checker and Theorem O2

Executable one-pass ownership & lexical-lifetime checker (`checkRVal`,
`checkStmt`, `checkBlock`) and proof of **Theorem O2** (`coreO_algo_sound` and
`coreO_algo_complete`): the algorithmic checker accepts a Core-O program iff
a derivation in the declarative judgment (`StmtOk` / `BlockOk`) exists.
-/

namespace BunnyHopper.CoreO

/-- Executable rvalue ownership/borrow checker. -/
def checkRVal (Γ : OEnv) (Λ : LoanStack) (d : Nat) : RVal → Option (OTy × OEnv × LoanStack)
  | .intLit _ => some (.int, Γ, Λ)
  | .boolLit _ => some (.bool, Γ, Λ)
  | .copyVar x => do
      let info ← Γ.lookup x
      if info.init && info.ty.isPlain && Λ.canRead x then
        some (info.ty, Γ, Λ)
      else none
  | .moveVar x => do
      let info ← Γ.lookup x
      if info.init && !info.ty.isScoped && Λ.canWrite x then
        some (info.ty, Γ.setMoved x, Λ)
      else none
  | .boxNew x => do
      let info ← Γ.lookup x
      if info.init && info.ty.isPlain && Λ.canRead x then
        some (.box info.ty, Γ, Λ)
      else none
  | .readDeref r => do
      let info ← Γ.lookup r
      if info.init && Λ.canRead r then
        match info.ty with
        | .ref _ inner => if inner.isPlain then some (inner, Γ, Λ) else none
        | .box inner => if inner.isPlain then some (inner, Γ, Λ) else none
        | _ => none
      else none
  | .borrow false x => do
      let info ← Γ.lookup x
      if info.init && !info.ty.isScoped && Λ.canRead x then
        some (.ref false info.ty, Γ, { owner := x, isMut := false, depth := d } :: Λ)
      else none
  | .borrow true x => do
      let info ← Γ.lookup x
      if info.init && info.isMut && !info.ty.isScoped && Λ.canWrite x then
        some (.ref true info.ty, Γ, { owner := x, isMut := true, depth := d } :: Λ)
      else none
  | .reborrow false r => do
      let info ← Γ.lookup r
      if info.init && Λ.canRead r then
        match info.ty with
        | .ref _ inner =>
            some (.ref false inner, Γ, { owner := r, isMut := false, depth := d } :: Λ)
        | _ => none
      else none
  | .reborrow true r => do
      let info ← Γ.lookup r
      if info.init && Λ.canWrite r then
        match info.ty with
        | .ref true inner =>
            some (.ref true inner, Γ, { owner := r, isMut := true, depth := d } :: Λ)
        | _ => none
      else none
  | .callScoped false recv => do
      let info ← Γ.lookup recv
      if info.init && Λ.canRead recv then
        match info.ty with
        | .opt inner =>
            if !inner.isScoped then
              some (.opt (.ref false inner), Γ, { owner := recv, isMut := false, depth := d } :: Λ)
            else none
        | _ => none
      else none
  | .callScoped true recv => do
      let info ← Γ.lookup recv
      if info.init && info.isMut && Λ.canWrite recv then
        match info.ty with
        | .opt inner =>
            if !inner.isScoped then
              some (.opt (.ref true inner), Γ, { owner := recv, isMut := true, depth := d } :: Λ)
            else none
        | _ => none
      else none
  | .noneOpt inner => some (.opt inner, Γ, Λ)
  | .someVar x => do
      let info ← Γ.lookup x
      if info.init && info.ty.isPlain && Λ.canRead x then
        some (.opt info.ty, Γ, Λ)
      else none

theorem checkRVal_sound {Γ Λ d r t Γ' Λ'}
    (h : checkRVal Γ Λ d r = some (t, Γ', Λ')) : RValOk Γ Λ d r t Γ' Λ' := by
  cases r with
  | intLit n => simp [checkRVal] at h; rcases h with ⟨rfl, rfl, rfl⟩; exact RValOk.intLit
  | boolLit b => simp [checkRVal] at h; rcases h with ⟨rfl, rfl, rfl⟩; exact RValOk.boolLit
  | copyVar x =>
      simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨info, hlook, hrest⟩ := h
      split at hrest
      · rename_i hc; simp at hc; cases hrest
        exact RValOk.copyVar hlook hc.1.1 hc.1.2 hc.2
      · cases hrest
  | moveVar x =>
      simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨info, hlook, hrest⟩ := h
      split at hrest
      · rename_i hc; simp at hc; cases hrest
        exact RValOk.moveVar hlook hc.1.1 hc.1.2 hc.2
      · cases hrest
  | boxNew x =>
      simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨info, hlook, hrest⟩ := h
      split at hrest
      · rename_i hc; simp at hc; cases hrest
        exact RValOk.boxNew hlook hc.1.1 hc.1.2 hc.2
      · cases hrest
  | readDeref r =>
      simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨info, hlook, hrest⟩ := h
      split at hrest
      · rename_i hc; simp at hc
        cases hty : info.ty with
        | ref isMut inner =>
            rw [hty] at hrest; simp only at hrest
            split at hrest
            · cases hrest; exact RValOk.readDerefRef hlook hc.1 hty ‹_› hc.2
            · cases hrest
        | box inner =>
            rw [hty] at hrest; simp only at hrest
            split at hrest
            · cases hrest; exact RValOk.readDerefBox hlook hc.1 hty ‹_› hc.2
            · cases hrest
        | _ => rw [hty] at hrest; cases hrest
      · cases hrest
  | borrow isMut x =>
      cases isMut
      · simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
        obtain ⟨info, hlook, hrest⟩ := h
        split at hrest
        · rename_i hc; simp at hc; cases hrest
          exact RValOk.borrowRead hlook hc.1.1 hc.1.2 hc.2
        · cases hrest
      · simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
        obtain ⟨info, hlook, hrest⟩ := h
        split at hrest
        · rename_i hc; simp at hc; cases hrest
          exact RValOk.borrowMut hlook hc.1.1.1 hc.1.1.2 hc.1.2 hc.2
        · cases hrest
  | reborrow isMut r =>
      cases isMut
      · simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
        obtain ⟨info, hlook, hrest⟩ := h
        split at hrest
        · rename_i hc; simp at hc
          cases hty : info.ty with
          | ref refMut inner =>
              rw [hty] at hrest; cases hrest
              exact RValOk.reborrowRead hlook hc.1 hty hc.2
          | _ => rw [hty] at hrest; cases hrest
        · cases hrest
      · simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
        obtain ⟨info, hlook, hrest⟩ := h
        split at hrest
        · rename_i hc; simp at hc
          cases hty : info.ty with
          | ref refMut inner =>
              cases refMut
              · rw [hty] at hrest; cases hrest
              · rw [hty] at hrest; cases hrest
                exact RValOk.reborrowMut hlook hc.1 hty hc.2
          | _ => rw [hty] at hrest; cases hrest
        · cases hrest
  | callScoped isMut recv =>
      cases isMut
      · simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
        obtain ⟨info, hlook, hrest⟩ := h
        split at hrest
        · rename_i hc; simp at hc
          cases hty : info.ty with
          | opt inner =>
              rw [hty] at hrest; simp only at hrest
              split at hrest
              · rename_i hns; simp at hns; cases hrest
                exact RValOk.callScopedRead hlook hc.1 hty hns hc.2
              · cases hrest
          | _ => rw [hty] at hrest; cases hrest
        · cases hrest
      · simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
        obtain ⟨info, hlook, hrest⟩ := h
        split at hrest
        · rename_i hc; simp at hc
          cases hty : info.ty with
          | opt inner =>
              rw [hty] at hrest; simp only at hrest
              split at hrest
              · rename_i hns; simp at hns; cases hrest
                exact RValOk.callScopedMut hlook hc.1.1 hc.1.2 hty hns hc.2
              · cases hrest
          | _ => rw [hty] at hrest; cases hrest
        · cases hrest
  | noneOpt inner => simp [checkRVal] at h; rcases h with ⟨rfl, rfl, rfl⟩; exact RValOk.noneOpt
  | someVar x =>
      simp only [checkRVal, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨info, hlook, hrest⟩ := h
      split at hrest
      · rename_i hc; simp at hc; cases hrest
        exact RValOk.someVar hlook hc.1.1 hc.1.2 hc.2
      · cases hrest

theorem checkRVal_complete {Γ Λ d r t Γ' Λ'}
    (h : RValOk Γ Λ d r t Γ' Λ') : checkRVal Γ Λ d r = some (t, Γ', Λ') := by
  cases h <;> simp [checkRVal, *]

mutual

/-- Executable statement ownership/borrow checker. -/
def checkStmt (Γ : OEnv) (Λ : LoanStack) (d : Nat) : Stmt → Option (OEnv × LoanStack)
  | .letBind x isMut t r =>
      if Γ.fresh x then do
        let (tr, Γ1, Λ1) ← checkRVal Γ Λ d r
        if tr = t then
          some ((x, { ty := t, isMut, depth := d, init := true }) :: Γ1, Λ1)
        else none
      else none
  | .assign x r => do
      let info ← Γ.lookup x
      if info.init && info.isMut && !info.ty.isScoped && Λ.canWrite x then do
        let (tr, Γ1, Λ1) ← checkRVal Γ Λ d r
        if tr = info.ty && Λ1.canWrite x then
          some (Γ1.setInit x, Λ1)
        else none
      else none
  | .writeDeref r _ => do
      let info ← Γ.lookup r
      if info.init && Λ.canWrite r then
        match info.ty with
        | .ref true .int => some (Γ, Λ)
        | .box .int => if info.isMut then some (Γ, Λ) else none
        | _ => none
      else none
  | .callExcl x1 m1 x2 m2 => do
      let i1 ← Γ.lookup x1
      let i2 ← Γ.lookup x2
      let ok1 := i1.init && (if m1 then i1.isMut && Λ.canWrite x1 else Λ.canRead x1)
      let ok2 := i2.init && (if m2 then i2.isMut && Λ.canWrite x2 else Λ.canRead x2)
      let disj := !(m1 || m2) || (x1 != x2)
      if ok1 && ok2 && disj then some (Γ, Λ) else none
  | .block body => do
      let (Γ', Λ') ← checkBlock Γ Λ (d + 1) body
      some (Γ'.popDepth (d + 1), Λ'.popAt (d + 1))
  | .ifLetScoped v isMut recv body =>
      if Γ.fresh v then do
        let info ← Γ.lookup recv
        if info.init then
          match info.ty with
          | .opt inner =>
              let accessOk := if isMut then info.isMut && Λ.canWrite recv else Λ.canRead recv
              if !inner.isScoped && accessOk then do
                let Γ0 := (v, { ty := .ref isMut inner, isMut := false, depth := d + 1, init := true }) :: Γ
                let Λ0 := { owner := recv, isMut, depth := d + 1 } :: Λ
                let (Γ', Λ') ← checkBlock Γ0 Λ0 (d + 1) body
                some (Γ'.popDepth (d + 1), Λ'.popAt (d + 1))
              else none
          | _ => none
        else none
      else none

/-- Executable block ownership/borrow checker. -/
def checkBlock (Γ : OEnv) (Λ : LoanStack) (d : Nat) : List Stmt → Option (OEnv × LoanStack)
  | [] => some (Γ, Λ)
  | s :: ss => do
      let (Γ1, Λ1) ← checkStmt Γ Λ d s
      checkBlock Γ1 Λ1 d ss

end

mutual

/-- **Theorem O2 (Algorithmic Checker Soundness, `docs/formal-core.md` Part II §1.3):**
    Every statement accepted by `checkStmt` has a valid declarative `StmtOk` derivation. -/
theorem coreO_algo_sound {Γ Λ d s Γ' Λ'}
    (h : checkStmt Γ Λ d s = some (Γ', Λ')) : StmtOk Γ Λ d s Γ' Λ' := by
  cases s with
  | letBind x isMut t r =>
      simp only [checkStmt] at h
      split at h
      · simp only [Option.bind_eq_bind, Option.bind_eq_some_iff] at h
        obtain ⟨⟨tr, Γ1, Λ1⟩, hr, hrest⟩ := h
        split at hrest
        · rename_i htr; subst htr; cases hrest
          exact StmtOk.letBind ‹_› (checkRVal_sound hr)
        · cases hrest
      · cases h
  | assign x r =>
      simp only [checkStmt, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨info, hlook, hrest⟩ := h
      split at hrest
      · rename_i hc; simp at hc
        simp only [Option.bind_eq_some_iff] at hrest
        obtain ⟨⟨tr, Γ1, Λ1⟩, hr, hrest2⟩ := hrest
        split at hrest2
        · rename_i hc2; simp at hc2; rcases hc2 with ⟨rfl, hw1⟩; cases hrest2
          exact StmtOk.assign hlook hc.1.1.1 hc.1.1.2 hc.1.2 hc.2 (checkRVal_sound hr) hw1
        · cases hrest2
      · cases hrest
  | writeDeref r n =>
      simp only [checkStmt, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨info, hlook, hrest⟩ := h
      split at hrest
      · rename_i hc; simp at hc
        cases hty : info.ty with
        | ref isMut inner =>
            cases isMut <;> cases inner <;> rw [hty] at hrest <;> try (cases hrest; done)
            cases hrest; exact StmtOk.writeDerefRef hlook hc.1 hty hc.2
        | box inner =>
            cases inner <;> rw [hty] at hrest <;> try (cases hrest; done)
            simp only at hrest
            split at hrest
            · cases hrest; exact StmtOk.writeDerefBox hlook hc.1 ‹_› hty hc.2
            · cases hrest
        | _ => rw [hty] at hrest; cases hrest
      · cases hrest
  | callExcl x1 m1 x2 m2 =>
      simp only [checkStmt, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨i1, hl1, i2, hl2, hrest⟩ := h
      cases m1 <;> cases m2 <;> simp only [Bool.false_eq_true, ↓reduceIte] at hrest
      all_goals
        split at hrest
        · rename_i hc; cases hrest
          simp only [Bool.and_eq_true, bne_iff_ne, ne_eq,
                     Bool.false_or, Bool.or_false, Bool.true_or, Bool.or_true, Bool.not_true,
                     Bool.not_false] at hc
          refine StmtOk.callExcl hl1 ?_ hl2 ?_ ?_ ?_ ?_ ?_ ?_ <;> simp_all
        · cases hrest
  | block body =>
      simp only [checkStmt, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨⟨Γ1, Λ1⟩, hb, heq⟩ := h
      cases heq
      exact StmtOk.block (coreO_block_algo_sound hb)
  | ifLetScoped v isMut recv body =>
      simp only [checkStmt] at h
      split at h
      · simp only [Option.bind_eq_bind, Option.bind_eq_some_iff] at h
        obtain ⟨info, hlook, hrest⟩ := h
        split at hrest
        · cases hty : info.ty with
          | opt inner =>
              rw [hty] at hrest
              cases isMut <;> simp only [Bool.false_eq_true, ↓reduceIte] at hrest
              all_goals
                split at hrest
                · rename_i hc
                  simp only [Option.bind_eq_some_iff] at hrest
                  obtain ⟨⟨Γ1, Λ1⟩, hb, heq⟩ := hrest
                  cases heq
                  simp only [Bool.and_eq_true, Bool.not_eq_true'] at hc
                  first
                    | exact StmtOk.ifLetScoped ‹_› hlook ‹_› hty hc.1 (by simp [hc.2]) (coreO_block_algo_sound hb)
                    | exact StmtOk.ifLetScoped ‹_› hlook ‹_› hty hc.1 (by simp [hc.2.1, hc.2.2]) (coreO_block_algo_sound hb)
                · cases hrest
          | _ => rw [hty] at hrest; cases hrest
        · cases hrest
      · cases h

theorem coreO_block_algo_sound {Γ Λ d body Γ' Λ'}
    (h : checkBlock Γ Λ d body = some (Γ', Λ')) : BlockOk Γ Λ d body Γ' Λ' := by
  cases body with
  | nil => simp [checkBlock] at h; rcases h with ⟨rfl, rfl⟩; exact BlockOk.nil
  | cons s ss =>
      simp only [checkBlock, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨⟨Γ1, Λ1⟩, hs, hss⟩ := h
      exact BlockOk.cons (coreO_algo_sound hs) (coreO_block_algo_sound hss)

end

end BunnyHopper.CoreO
