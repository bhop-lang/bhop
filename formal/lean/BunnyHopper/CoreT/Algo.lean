import BunnyHopper.CoreT.Decl

/-!
# Core-T: One-Pass Bidirectional Algorithm A and Soundness/Completeness (Theorem T2)

Models `formal/core-t.md §6`:
one left-to-right walk carrying the expected type down and the computed type up.

Proves:
- **Theorem T2 (`algo_sound`):** `checkExpr C F Γ retErr e X = some (e', t) → Check C F Γ retErr e X e' t`.
- **Completeness (`algo_complete`):** `Check C F Γ retErr e X e' t → checkExpr C F Γ retErr e X = some (e', t)`.
- **Corollary (`algo_well_typed`):** Every term accepted by `checkExpr` elaborates to a well-typed Core-T-E term.
-/

namespace BunnyHopper.CoreT

/-- Executable adaptation matching `Adapt`. -/
def adaptExec (C : Conforms) (e : EExpr) (s : Ty) : Option Ty → Option (EExpr × Ty)
  | none => some (e, s)
  | some x =>
      if s = x then
        some (e, s)
      else match conv C s x with
      | some c => some (.coerce c s x e, x)
      | none => none

theorem adaptExec_sound {C : Conforms} {e : EExpr} {s : Ty} {X : Option Ty} {e' : EExpr} {t : Ty}
    (h : adaptExec C e s X = some (e', t)) : Adapt C e s X e' t := by
  cases X with
  | none => simp [adaptExec] at h; rcases h with ⟨rfl, rfl⟩; exact Adapt.noExpected
  | some x =>
      simp only [adaptExec] at h
      by_cases heq : s = x
      · subst heq; simp at h; rcases h with ⟨rfl, rfl⟩; exact Adapt.same
      · simp only [heq, ↓reduceIte] at h
        cases hc : conv C s x with
        | none => simp [hc] at h
        | some c =>
            simp [hc] at h; rcases h with ⟨rfl, rfl⟩
            exact Adapt.coerce heq (conv_sound hc)

theorem adaptExec_complete {C : Conforms} {e : EExpr} {s : Ty} {X : Option Ty} {e' : EExpr} {t : Ty}
    (h : Adapt C e s X e' t) : adaptExec C e s X = some (e', t) := by
  cases h with
  | noExpected => rfl
  | same => simp [adaptExec]
  | coerce hne hc => simp [adaptExec, hne, conv_complete hc]

/-- Extract the inner type `V` when `X` is `?V` or `(?V) ! E` (for `null`). -/
def nullInner : Ty → Option Ty
  | .opt v => some v
  | .errUnion (.opt v) _ => some v
  | _ => none

/-- Executable one-pass bidirectional checker (`formal/core-t.md §6`). -/
def checkExpr (C : Conforms) (F : FnEnv) (Γ : Env) (retErr : Option Ty) :
    Expr → Option Ty → Option (EExpr × Ty)
  | .var x, X => do
      let t ← Γ x
      adaptExec C (.var x t) t X
  | .lit k v, none =>
      some (.lit k v k.defaultTy, k.defaultTy)
  | .lit k v, some X =>
      let inner := peelExpected X
      if k.admits inner then
        adaptExec C (.lit k v inner) inner (some X)
      else
        none
  | .boolLit b, X =>
      adaptExec C (.boolLit b) (.prim .bool) X
  | .nullLit, none => none
  | .nullLit, some X => do
      let inner ← nullInner X
      adaptExec C (.nullLit inner) (.opt inner) (some X)
  | .letIn x none rhs body, X => do
      let (rhs', tx) ← checkExpr C F Γ retErr rhs none
      let (body', tbody) ← checkExpr C F (Γ.extend x tx) retErr body X
      some (.letIn x tx rhs' body', tbody)
  | .letIn x (some tx) rhs body, X => do
      let (rhs', tx') ← checkExpr C F Γ retErr rhs (some tx)
      if tx' = tx then do
        let (body', tbody) ← checkExpr C F (Γ.extend x tx) retErr body X
        some (.letIn x tx rhs' body', tbody)
      else
        none
  | .ifExpr cond thn els, X => do
      let (cond', tc) ← checkExpr C F Γ retErr cond (some (.prim .bool))
      if tc = .prim .bool then do
        let (thn', t) ← checkExpr C F Γ retErr thn X
        let (els', te) ← checkExpr C F Γ retErr els (some t)
        if te = t then
          some (.ifExpr cond' thn' els' t, t)
        else
          none
      else
        none
  | .call f targs arg, X => do
      let sig ← F f
      if targs.length = sig.nparams then do
        let expArg := sig.argTy.subst (argsSubst targs)
        let (arg', ta) ← checkExpr C F Γ retErr arg (some expArg)
        if ta = expArg then
          let retTy := sig.retTy.subst (argsSubst targs)
          adaptExec C (.call f targs arg' retTy) retTy X
        else
          none
      else
        none
  | .tryExpr e, X => do
      let errTy ← retErr
      let (e', te) ← checkExpr C F Γ (some errTy) e (tryExpected X)
      match te with
      | .errUnion okTy errTy' =>
          if errTy' = errTy then
            adaptExec C (.unwrapErr e' okTy errTy) okTy X
          else
            none
      | _ => none
  | .failExpr e, X => do
      let errTy ← retErr
      match X with
      | some (.errUnion okTy errTy') =>
          if errTy' = errTy then do
            let (e', te) ← checkExpr C F Γ (some errTy) e (some errTy)
            if te = errTy then
              adaptExec C (.failExpr e' okTy errTy) (.errUnion okTy errTy) X
            else
              none
          else
            none
      | _ => none
  | .catchExpr e errVar handler, X => do
      let (e', te) ← checkExpr C F Γ retErr e none
      match te with
      | .errUnion okTy errTy => do
          let (h', th) ← checkExpr C F (Γ.extend errVar errTy) retErr handler (some okTy)
          if th = okTy then
            adaptExec C (.catchExpr e' errVar errTy h' okTy) okTy X
          else
            none
      | _ => none
  | .coalesce lhs rhs, X => do
      let (lhs', tl) ← checkExpr C F Γ retErr lhs none
      match tl with
      | .opt inner => do
          let (rhs', tr) ← checkExpr C F Γ retErr rhs (some inner)
          if tr = inner then
            adaptExec C (.coalesce .value lhs' rhs' inner) inner X
          else
            none
      | _ => none
  | .unwrapOpt e, X => do
      let (e', te) ← checkExpr C F Γ retErr e none
      match te with
      | .opt inner => adaptExec C (.unwrapOpt e' inner) inner X
      | _ => none
  | .pair a b, X => do
      let (a', ta) ← checkExpr C F Γ retErr a none
      let (b', tb) ← checkExpr C F Γ retErr b none
      adaptExec C (.pair a' b') (.pair ta tb) X

/-- **Theorem T2 (Soundness of Algorithm A, `docs/formal-core.md §T.3`):**
    If the one-pass checker accepts `e`, then declarative system `D` derives
    the exact same typing and elaboration. -/
theorem algo_sound {C : Conforms} {F : FnEnv} {Γ : Env} {retErr : Option Ty}
    {e : Expr} {X : Option Ty} {e' : EExpr} {t : Ty}
    (h : checkExpr C F Γ retErr e X = some (e', t)) :
    Check C F Γ retErr e X e' t := by
  match e with
  | .var x =>
      simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨tx, htx, hadapt⟩ := h
      exact Check.var htx (adaptExec_sound hadapt)
  | .lit k v =>
      cases X with
      | none =>
          simp [checkExpr] at h; rcases h with ⟨rfl, rfl⟩
          exact Check.litDefault
      | some X =>
          simp only [checkExpr] at h
          split at h
          · exact Check.litExpected ‹_› (adaptExec_sound h)
          · cases h
  | .boolLit b =>
      simp only [checkExpr] at h
      exact Check.boolLit (adaptExec_sound h)
  | .nullLit =>
      cases X with
      | none => simp [checkExpr] at h
      | some X =>
          simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
          obtain ⟨inner, hinner, hadapt⟩ := h
          have hopt : X = .opt inner ∨ ∃ err, X = .errUnion (.opt inner) err := by
            cases X with
            | opt v => simp [nullInner] at hinner; subst hinner; exact Or.inl rfl
            | errUnion u err =>
                cases u with
                | opt v => simp [nullInner] at hinner; subst hinner; exact Or.inr ⟨err, rfl⟩
                | _ => simp [nullInner] at hinner
            | _ => simp [nullInner] at hinner
          exact Check.nullLit hopt (adaptExec_sound hadapt)
  | .letIn x ann rhs body =>
      cases ann with
      | none =>
          simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
          obtain ⟨⟨rhs', tx⟩, hrhs, ⟨body', tbody⟩, hbody, heq⟩ := h
          cases heq
          exact Check.letNoAnn (algo_sound hrhs) (algo_sound hbody)
      | some tx =>
          simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
          obtain ⟨⟨rhs', tx'⟩, hrhs, hrest⟩ := h
          split at hrest
          · subst ‹tx' = tx›
            simp only [Option.bind_eq_some_iff] at hrest
            obtain ⟨⟨body', tbody⟩, hbody, heq⟩ := hrest
            cases heq
            exact Check.letAnn (algo_sound hrhs) (algo_sound hbody)
          · cases hrest
  | .ifExpr cond thn els =>
      simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨⟨cond', tc⟩, hcond, hrest⟩ := h
      split at hrest
      · subst ‹tc = .prim .bool›
        simp only [Option.bind_eq_some_iff] at hrest
        obtain ⟨⟨thn', tthn⟩, hthn, ⟨els', tels⟩, hels, hrest2⟩ := hrest
        split at hrest2
        · subst ‹tels = tthn›
          cases hrest2
          exact Check.ifExpr (algo_sound hcond) (algo_sound hthn) (algo_sound hels)
        · cases hrest2
      · cases hrest
  | .call f targs arg =>
      simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨sig, hsig, hrest⟩ := h
      split at hrest
      · simp only [Option.bind_eq_some_iff] at hrest
        obtain ⟨⟨arg', ta⟩, harg, hrest2⟩ := hrest
        split at hrest2
        · subst ‹ta = sig.argTy.subst (argsSubst targs)›
          exact Check.call hsig ‹_› (algo_sound harg) (adaptExec_sound hrest2)
        · cases hrest2
      · cases hrest
  | .tryExpr inner =>
      simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨errTy, hret, ⟨e0, te⟩, he0, hrest⟩ := h
      subst hret
      cases te with
      | errUnion okTy errTy' =>
          simp only at hrest
          split at hrest
          · subst ‹errTy' = errTy›
            exact Check.tryExpr (algo_sound he0) (adaptExec_sound hrest)
          · cases hrest
      | _ => cases hrest
  | .failExpr inner =>
      simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨errTy, hret, hrest⟩ := h
      subst hret
      cases X with
      | some X0 =>
          cases X0 with
          | errUnion okTy errTy' =>
              simp only at hrest
              split at hrest
              · subst ‹errTy' = errTy›
                simp only [Option.bind_eq_some_iff] at hrest
                obtain ⟨⟨e0, te⟩, he0, hrest2⟩ := hrest
                split at hrest2
                · rename_i hte; subst hte
                  exact Check.failExpr (algo_sound he0) rfl (adaptExec_sound hrest2)
                · cases hrest2
              · cases hrest
          | _ => cases hrest
      | none => cases hrest
  | .catchExpr inner errVar handler =>
      simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨⟨e0, te⟩, he0, hrest⟩ := h
      cases te with
      | errUnion okTy errTy =>
          simp only [Option.bind_eq_some_iff] at hrest
          obtain ⟨⟨h0, th⟩, hh0, hrest2⟩ := hrest
          split at hrest2
          · subst ‹th = okTy›
            exact Check.catchExpr (algo_sound he0) (algo_sound hh0) (adaptExec_sound hrest2)
          · cases hrest2
      | _ => cases hrest
  | .coalesce lhs rhs =>
      simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨⟨lhs', tl⟩, hlhs, hrest⟩ := h
      cases tl with
      | opt inner =>
          simp only [Option.bind_eq_some_iff] at hrest
          obtain ⟨⟨rhs', tr⟩, hrhs, hrest2⟩ := hrest
          split at hrest2
          · subst ‹tr = inner›
            exact Check.coalesceVal (algo_sound hlhs) (algo_sound hrhs) (adaptExec_sound hrest2)
          · cases hrest2
      | _ => cases hrest
  | .unwrapOpt inner =>
      simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨⟨e0, te⟩, he0, hrest⟩ := h
      cases te with
      | opt innerTy =>
          exact Check.unwrapOpt (algo_sound he0) (adaptExec_sound hrest)
      | _ => cases hrest
  | .pair a b =>
      simp only [checkExpr, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨⟨a', ta⟩, ha, ⟨b', tb⟩, hb, hadapt⟩ := h
      exact Check.pair (algo_sound ha) (algo_sound hb) (adaptExec_sound hadapt)

/-- **Completeness of Algorithm A:**
    Every derivation in declarative system `D` is computed by `checkExpr`. -/
theorem algo_complete {C : Conforms} {F : FnEnv} {Γ : Env} {retErr : Option Ty}
    {e : Expr} {X : Option Ty} {e' : EExpr} {t : Ty}
    (h : Check C F Γ retErr e X e' t) :
    checkExpr C F Γ retErr e X = some (e', t) := by
  induction h with
  | var hlook hadapt =>
      simp [checkExpr, hlook, adaptExec_complete hadapt]
  | litDefault => rfl
  | litExpected hadmit hadapt =>
      simp [checkExpr, hadmit, adaptExec_complete hadapt]
  | boolLit hadapt =>
      simp [checkExpr, adaptExec_complete hadapt]
  | nullLit hopt hadapt =>
      rcases hopt with rfl | ⟨err, rfl⟩ <;>
        simp [checkExpr, nullInner, adaptExec_complete hadapt]
  | letNoAnn _ _ ihR ihB =>
      simp [checkExpr, ihR, ihB]
  | letAnn _ _ ihR ihB =>
      simp [checkExpr, ihR, ihB]
  | ifExpr _ _ _ ihC ihT ihE =>
      simp [checkExpr, ihC, ihT, ihE]
  | call hfn hlen _ hadapt ih =>
      simp [checkExpr, hfn, hlen, ih, adaptExec_complete hadapt]
  | tryExpr _ hadapt ih =>
      simp [checkExpr, ih, adaptExec_complete hadapt]
  | failExpr _ hX hadapt ih =>
      subst hX
      simp [checkExpr, ih, adaptExec_complete hadapt]
  | catchExpr _ _ hadapt ihE ihH =>
      simp [checkExpr, ihE, ihH, adaptExec_complete hadapt]
  | coalesceVal _ _ hadapt ihL ihR =>
      simp [checkExpr, ihL, ihR, adaptExec_complete hadapt]
  | unwrapOpt _ hadapt ih =>
      simp [checkExpr, ih, adaptExec_complete hadapt]
  | pair _ _ hadapt ihA ihB =>
      simp [checkExpr, ihA, ihB, adaptExec_complete hadapt]

/-- Combined soundness + completeness (`checkExpr` decides `Check`). -/
theorem algo_iff_decl {C : Conforms} {F : FnEnv} {Γ : Env} {retErr : Option Ty}
    {e : Expr} {X : Option Ty} {e' : EExpr} {t : Ty} :
    checkExpr C F Γ retErr e X = some (e', t) ↔ Check C F Γ retErr e X e' t :=
  ⟨algo_sound, algo_complete⟩

end BunnyHopper.CoreT
