import BunnyHopper.CoreT.Elab

/-!
# Core-T: Declarative Bidirectional System D and Coherence (Theorem T3)

Models `formal/core-t.md §3, §5`:
`Check C F Γ retErr e X e' T` (`Γ ⊢ e ⇐ X ⇝ e' : T`).

Proves:
- **Theorem T3 (`decl_coherence`):** Given `Γ, retErr, e, X`, system D admits
  at most one typing `(T, e')` (uniqueness of types and syntactic coherence
  of elaboration).
- **Elaboration Soundness (`decl_well_typed`):** Every derivation in D
  produces a well-typed Core-T-E term (`EType`).
-/

namespace BunnyHopper.CoreT

/-- Peel one outer `?T` or `T ! E` (both layers) for expected-type flow
    (`formal/core-t.md §3.3`, `spec 8.2 rule 3`). -/
def peelExpected : Ty → Ty
  | .errUnion (.opt t) _ => t
  | .errUnion t _ => t
  | .opt t => t
  | t => t

/-- Expected type passed to the operand of `try e` (`formal/core-t.md §5.5`):
    `X` itself, or `U` when `X = U ! E`. -/
def tryExpected : Option Ty → Option Ty
  | some (.errUnion u _) => some u
  | x => x

/-- Helper: wrap `e'` of type `s` to match expected type `X` (`formal/core-t.md §5.1`).
    If `X = none` or `s = x`, no coercion is inserted; otherwise `CoerceRel C s x c`. -/
inductive Adapt (C : Conforms) : EExpr → Ty → Option Ty → EExpr → Ty → Prop where
  | noExpected {e s} : Adapt C e s none e s
  | same {e s} : Adapt C e s (some s) e s
  | coerce {e s x c} (hne : s ≠ x) (hc : CoerceRel C s x c) :
      Adapt C e s (some x) (.coerce c s x e) x

theorem adapt_unique {C : Conforms} {e s X e1 e2 t1 t2}
    (h1 : Adapt C e s X e1 t1) (h2 : Adapt C e s X e2 t2) :
    e1 = e2 ∧ t1 = t2 := by
  cases h1 with
  | noExpected => cases h2; exact ⟨rfl, rfl⟩
  | same =>
      cases h2 with
      | same => exact ⟨rfl, rfl⟩
      | coerce hne => exact absurd rfl hne
  | coerce hne hc1 =>
      cases h2 with
      | same => exact absurd rfl hne
      | coerce _ hc2 => rw [coerce_unique hc1 hc2]; exact ⟨rfl, rfl⟩

theorem adapt_well_typed {C : Conforms} {F : FnEnv} {Γ : Env} {retErr : Option Ty}
    {e s X e' t} (he : EType C F Γ retErr e s) (ha : Adapt C e s X e' t) :
    EType C F Γ retErr e' t := by
  cases ha with
  | noExpected => exact he
  | same => exact he
  | coerce _ hc => exact EType.coerce he hc

/-- Declarative bidirectional typing and elaboration system `D`
    (`formal/core-t.md §5`). -/
inductive Check (C : Conforms) (F : FnEnv) :
    Env → Option Ty → Expr → Option Ty → EExpr → Ty → Prop where
  | var {Γ retErr x t X e' t'}
      (hlook : Γ x = some t)
      (hadapt : Adapt C (.var x t) t X e' t') :
      Check C F Γ retErr (.var x) X e' t'
  | litDefault {Γ retErr k v} :
      Check C F Γ retErr (.lit k v) none (.lit k v k.defaultTy) k.defaultTy
  | litExpected {Γ retErr k v X e' t'}
      (hadmit : k.admits (peelExpected X) = true)
      (hadapt : Adapt C (.lit k v (peelExpected X)) (peelExpected X) (some X) e' t') :
      Check C F Γ retErr (.lit k v) (some X) e' t'
  | boolLit {Γ retErr b X e' t'}
      (hadapt : Adapt C (.boolLit b) (.prim .bool) X e' t') :
      Check C F Γ retErr (.boolLit b) X e' t'
  | nullLit {Γ retErr X inner e' t'}
      (hopt : X = .opt inner ∨ ∃ err, X = .errUnion (.opt inner) err)
      (hadapt : Adapt C (.nullLit inner) (.opt inner) (some X) e' t') :
      Check C F Γ retErr .nullLit (some X) e' t'
  | letNoAnn {Γ retErr x rhs body X rhs' tx body' tbody}
      (hrhs : Check C F Γ retErr rhs none rhs' tx)
      (hbody : Check C F (Γ.extend x tx) retErr body X body' tbody) :
      Check C F Γ retErr (.letIn x none rhs body) X (.letIn x tx rhs' body') tbody
  | letAnn {Γ retErr x tx rhs body X rhs' body' tbody}
      (hrhs : Check C F Γ retErr rhs (some tx) rhs' tx)
      (hbody : Check C F (Γ.extend x tx) retErr body X body' tbody) :
      Check C F Γ retErr (.letIn x (some tx) rhs body) X (.letIn x tx rhs' body') tbody
  | ifExpr {Γ retErr cond thn els X cond' thn' els' t}
      (hcond : Check C F Γ retErr cond (some (.prim .bool)) cond' (.prim .bool))
      (hthn : Check C F Γ retErr thn X thn' t)
      (hels : Check C F Γ retErr els (some t) els' t) :
      Check C F Γ retErr (.ifExpr cond thn els) X (.ifExpr cond' thn' els' t) t
  | call {Γ retErr f sig targs arg X arg' e' t'}
      (hfn : F f = some sig)
      (hlen : targs.length = sig.nparams)
      (harg : Check C F Γ retErr arg (some (sig.argTy.subst (argsSubst targs))) arg'
                (sig.argTy.subst (argsSubst targs)))
      (hadapt : Adapt C (.call f targs arg' (sig.retTy.subst (argsSubst targs)))
                  (sig.retTy.subst (argsSubst targs)) X e' t') :
      Check C F Γ retErr (.call f targs arg) X e' t'
  | tryExpr {Γ e errTy X e' okTy out' outTy}
      (he : Check C F Γ (some errTy) e (tryExpected X) e' (.errUnion okTy errTy))
      (hadapt : Adapt C (.unwrapErr e' okTy errTy) okTy X out' outTy) :
      Check C F Γ (some errTy) (.tryExpr e) X out' outTy
  | failExpr {Γ e okTy errTy X e' out' outTy}
      (he : Check C F Γ (some errTy) e (some errTy) e' errTy)
      (hX : X = some (.errUnion okTy errTy))
      (hadapt : Adapt C (.failExpr e' okTy errTy) (.errUnion okTy errTy) X out' outTy) :
      Check C F Γ (some errTy) (.failExpr e) X out' outTy
  | catchExpr {Γ retErr e errVar handler X e' okTy errTy handler' out' outTy}
      (he : Check C F Γ retErr e none e' (.errUnion okTy errTy))
      (hh : Check C F (Γ.extend errVar errTy) retErr handler (some okTy) handler' okTy)
      (hadapt : Adapt C (.catchExpr e' errVar errTy handler' okTy) okTy X out' outTy) :
      Check C F Γ retErr (.catchExpr e errVar handler) X out' outTy
  | coalesceVal {Γ retErr lhs rhs X lhs' inner rhs' out' outTy}
      (hl : Check C F Γ retErr lhs none lhs' (.opt inner))
      (hr : Check C F Γ retErr rhs (some inner) rhs' inner)
      (hadapt : Adapt C (.coalesce .value lhs' rhs' inner) inner X out' outTy) :
      Check C F Γ retErr (.coalesce lhs rhs) X out' outTy
  | unwrapOpt {Γ retErr e X e' inner out' outTy}
      (he : Check C F Γ retErr e none e' (.opt inner))
      (hadapt : Adapt C (.unwrapOpt e' inner) inner X out' outTy) :
      Check C F Γ retErr (.unwrapOpt e) X out' outTy
  | pair {Γ retErr a b X a' ta b' tb out' outTy}
      (ha : Check C F Γ retErr a none a' ta)
      (hb : Check C F Γ retErr b none b' tb)
      (hadapt : Adapt C (.pair a' b') (.pair ta tb) X out' outTy) :
      Check C F Γ retErr (.pair a b) X out' outTy

/-- **Theorem T3 (Coherence / Uniqueness of Typing & Elaboration, `docs/formal-core.md §T.3`):**
    System D admits at most one typing and elaboration for any expression in a
    given environment and expected-type context. -/
theorem decl_coherence {C : Conforms} {F : FnEnv} {Γ : Env} {retErr : Option Ty}
    {e : Expr} {X : Option Ty} {e1 e2 : EExpr} {t1 t2 : Ty}
    (h1 : Check C F Γ retErr e X e1 t1) (h2 : Check C F Γ retErr e X e2 t2) :
    e1 = e2 ∧ t1 = t2 := by
  induction h1 generalizing e2 t2 with
  | var hlook hadapt =>
      cases h2 with
      | var hlook2 hadapt2 =>
          rw [hlook] at hlook2; cases hlook2
          exact adapt_unique hadapt hadapt2
  | litDefault =>
      cases h2; exact ⟨rfl, rfl⟩
  | litExpected _ hadapt =>
      cases h2 with
      | litExpected _ hadapt2 => exact adapt_unique hadapt hadapt2
  | boolLit hadapt =>
      cases h2 with
      | boolLit hadapt2 => exact adapt_unique hadapt hadapt2
  | nullLit hopt hadapt =>
      rename_i _ _ _ inner1 _ _
      cases h2 with
      | nullLit hopt2 hadapt2 =>
          rename_i inner2
          have hinner : inner1 = inner2 := by
            rcases hopt with h1 | ⟨e1, h1⟩ <;> rcases hopt2 with h2 | ⟨e2, h2⟩ <;>
              rw [h1] at h2 <;> cases h2 <;> rfl
          subst hinner
          exact adapt_unique hadapt hadapt2
  | letNoAnn _ _ ihR ihB =>
      cases h2 with
      | letNoAnn hr2 hb2 =>
          obtain ⟨hrE, hrT⟩ := ihR hr2
          subst hrE; subst hrT
          obtain ⟨hbE, hbT⟩ := ihB hb2
          exact ⟨by rw [hbE], hbT⟩
  | letAnn _ _ ihR ihB =>
      cases h2 with
      | letAnn hr2 hb2 =>
          obtain ⟨hrE, _⟩ := ihR hr2
          subst hrE
          obtain ⟨hbE, hbT⟩ := ihB hb2
          exact ⟨by rw [hbE], hbT⟩
  | ifExpr _ _ _ ihC ihT ihE =>
      cases h2 with
      | ifExpr hc2 ht2 he2 =>
          obtain ⟨hcE, _⟩ := ihC hc2
          obtain ⟨htE, htT⟩ := ihT ht2
          subst hcE; subst htE; subst htT
          obtain ⟨heE, _⟩ := ihE he2
          exact ⟨by rw [heE], rfl⟩
  | call hfn _ _ hadapt ih =>
      cases h2 with
      | call hfn2 _ harg2 hadapt2 =>
          rw [hfn] at hfn2; cases hfn2
          obtain ⟨haE, _⟩ := ih harg2
          subst haE
          exact adapt_unique hadapt hadapt2
  | tryExpr _ hadapt ih =>
      cases h2 with
      | tryExpr he2 hadapt2 =>
          obtain ⟨heE, heT⟩ := ih he2
          cases heT; subst heE
          exact adapt_unique hadapt hadapt2
  | failExpr _ hX hadapt ih =>
      cases h2 with
      | failExpr he2 hX2 hadapt2 =>
          rw [hX] at hX2; cases hX2
          obtain ⟨heE, _⟩ := ih he2
          subst heE
          exact adapt_unique hadapt hadapt2
  | catchExpr _ _ hadapt ihE ihH =>
      cases h2 with
      | catchExpr he2 hh2 hadapt2 =>
          obtain ⟨heE, heT⟩ := ihE he2
          cases heT; subst heE
          obtain ⟨hhE, _⟩ := ihH hh2
          subst hhE
          exact adapt_unique hadapt hadapt2
  | coalesceVal _ _ hadapt ihL ihR =>
      cases h2 with
      | coalesceVal hl2 hr2 hadapt2 =>
          obtain ⟨hlE, hlT⟩ := ihL hl2
          cases hlT; subst hlE
          obtain ⟨hrE, _⟩ := ihR hr2
          subst hrE
          exact adapt_unique hadapt hadapt2
  | unwrapOpt _ hadapt ih =>
      cases h2 with
      | unwrapOpt he2 hadapt2 =>
          obtain ⟨heE, heT⟩ := ih he2
          cases heT; subst heE
          exact adapt_unique hadapt hadapt2
  | pair _ _ hadapt ihA ihB =>
      cases h2 with
      | pair ha2 hb2 hadapt2 =>
          obtain ⟨haE, haT⟩ := ihA ha2
          obtain ⟨hbE, hbT⟩ := ihB hb2
          subst haE; subst haT; subst hbE; subst hbT
          exact adapt_unique hadapt hadapt2

/-- Every derivation in system D produces a well-typed Core-T-E term. -/
theorem decl_well_typed {C : Conforms} {F : FnEnv} {Γ : Env} {retErr : Option Ty}
    {e : Expr} {X : Option Ty} {e' : EExpr} {t : Ty}
    (h : Check C F Γ retErr e X e' t) : EType C F Γ retErr e' t := by
  induction h with
  | var hlook hadapt => exact adapt_well_typed (EType.var hlook) hadapt
  | litDefault =>
      apply EType.lit
      cases ‹LitClass› <;> rfl
  | litExpected hadmit hadapt => exact adapt_well_typed (EType.lit hadmit) hadapt
  | boolLit hadapt => exact adapt_well_typed EType.boolLit hadapt
  | nullLit _ hadapt => exact adapt_well_typed EType.nullLit hadapt
  | letNoAnn _ _ ihR ihB => exact EType.letIn ihR ihB
  | letAnn _ _ ihR ihB => exact EType.letIn ihR ihB
  | ifExpr _ _ _ ihC ihT ihE => exact EType.ifExpr ihC ihT ihE
  | call hfn hlen _ hadapt ih => exact adapt_well_typed (EType.call hfn hlen ih) hadapt
  | tryExpr _ hadapt ih => exact adapt_well_typed (EType.unwrapErr ih) hadapt
  | failExpr _ _ hadapt ih => exact adapt_well_typed (EType.failExpr ih) hadapt
  | catchExpr _ _ hadapt ihE ihH => exact adapt_well_typed (EType.catchExpr ihE ihH) hadapt
  | coalesceVal _ _ hadapt ihL ihR => exact adapt_well_typed (EType.coalesceVal ihL ihR) hadapt
  | unwrapOpt _ hadapt ih => exact adapt_well_typed (EType.unwrapOpt ih) hadapt
  | pair _ _ hadapt ihA ihB => exact adapt_well_typed (EType.pair ihA ihB) hadapt

end BunnyHopper.CoreT
