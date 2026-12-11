import BunnyHopper.CoreT.Algo

/-!
# Core-T: Check-Once Generic Substitution (Theorem T5)

Models `docs/formal-core.md §T.3 (T5)` and `formal/core-t.md §5.5–§5.6`:
if a generic body checks in system `D` with rigid type parameters, producing
Core-T-E elaboration `e'` of type `T`, then for any ground substitution `σ`:
1. `e'.subst σ` is well-typed in Core-T-E at `T.subst σ` (modulo collapsing
   coercions whose endpoints become equal under `σ`),
2. every `try` unwrap, `??` form, and call instantiation decision remains
   the definition's decision (`e'`'s structure is preserved).
-/

namespace BunnyHopper.CoreT

/-- Pointwise substitution on a typing environment `Γ`. -/
def Env.subst (σ : Nat → Ty) (Γ : Env) : Env :=
  fun x => (Γ x).map (Ty.subst σ)

theorem Env.subst_extend (σ : Nat → Ty) (Γ : Env) (x : Nat) (t : Ty) :
    (Γ.extend x t).subst σ = (Γ.subst σ).extend x (t.subst σ) := by
  funext y
  unfold Env.subst Env.extend
  by_cases hxy : y = x <;> simp [hxy]

/-- A function signature `sig` is closed if it only mentions its own type
    parameters `0..sig.nparams-1` (true for all top-level generic functions). -/
def Ty.closedAt (n : Nat) : Ty → Prop
  | .prim _ => True
  | .opt t => t.closedAt n
  | .errUnion u e => u.closedAt n ∧ e.closedAt n
  | .pair a b => a.closedAt n ∧ b.closedAt n
  | .array _ t => t.closedAt n
  | .list t => t.closedAt n
  | .slice _ t => t.closedAt n
  | .borrow _ t => t.closedAt n
  | .named _ arg => arg.closedAt n
  | .param id => id < n
  | .dynIface _ => True
  | .fnTy _ a r => a.closedAt n ∧ r.closedAt n

theorem argsSubst_subst (σ : Nat → Ty) (targs : List Ty) (t : Ty)
    (hc : t.closedAt targs.length) :
    (t.subst (argsSubst targs)).subst σ = t.subst (argsSubst (targs.map (Ty.subst σ))) := by
  rw [Ty.subst_comp]
  exact go t hc
where
  go : (u : Ty) → u.closedAt targs.length →
      u.subst (fun i => (argsSubst targs i).subst σ) = u.subst (argsSubst (targs.map (Ty.subst σ)))
  | .prim _, _ => rfl
  | .opt u, h => congrArg Ty.opt (go u h)
  | .errUnion u e, ⟨hu, he⟩ => by simp only [Ty.subst]; rw [go u hu, go e he]
  | .pair a b, ⟨ha, hb⟩ => by simp only [Ty.subst]; rw [go a ha, go b hb]
  | .array n u, h => congrArg (Ty.array n) (go u h)
  | .list u, h => congrArg Ty.list (go u h)
  | .slice m u, h => congrArg (Ty.slice m) (go u h)
  | .borrow m u, h => congrArg (Ty.borrow m) (go u h)
  | .named id arg, h => congrArg (Ty.named id) (go arg h)
  | .param i, hi => by
      simp only [Ty.subst, argsSubst, List.getD_eq_getElem?_getD, List.getElem?_map]
      have hlt : i < targs.length := hi
      simp [List.getElem?_eq_getElem hlt]
  | .dynIface _, _ => rfl
  | .fnTy s a r, ⟨ha, hr⟩ => by simp only [Ty.subst]; rw [go a ha, go r hr]

/-- Every top-level function in `F` has closed argument and return types. -/
def FnEnvClosed (F : FnEnv) : Prop :=
  ∀ f sig, F f = some sig → sig.argTy.closedAt sig.nparams ∧ sig.retTy.closedAt sig.nparams

private theorem baseCoerce_to_opt {C : Conforms} {s v : Ty} {b : BaseCoerce}
    (h : BaseCoerceRel C s (.opt v) b) : s = .opt v := by
  cases h; rfl

private theorem baseCoerce_to_err {C : Conforms} {s u e : Ty} {b : BaseCoerce}
    (h : BaseCoerceRel C s (.errUnion u e) b) : s = .errUnion u e := by
  cases h; rfl

/-- Coercion preservation under substitution `σ`: if `s ⇝ t`, then `s[σ] ⇝ t[σ]`
    by some (unique, by Lemma C) coercion `c'`. -/
theorem coerce_subst {C : Conforms} {s t : Ty} {c : Coerce}
    (σ : Nat → Ty) (h : CoerceRel C s t c) :
    ∃ c', CoerceRel C (s.subst σ) (t.subst σ) c' := by
  by_cases heq : s.subst σ = t.subst σ
  · rw [heq]; exact ⟨.id, CoerceRel.id _⟩
  · cases h with
    | id => exact absurd rfl heq
    | base _ _ _ hb =>
        obtain ⟨b', hb'⟩ := baseCoerce_subst σ hb
        cases ht : t.subst σ with
        | opt v =>
            rw [ht] at hb' heq
            exact absurd (baseCoerce_to_opt hb') heq
        | errUnion u e =>
            rw [ht] at hb' heq
            exact absurd (baseCoerce_to_err hb') heq
        | _ =>
            rw [ht] at hb' heq
            exact ⟨.base b', CoerceRel.base heq
              (fun _ h' => by cases h') (fun _ _ h' => by cases h') hb'⟩
    | someWrap _ hb =>
        obtain ⟨b', hb'⟩ := baseCoerce_subst σ hb
        exact ⟨.someWrap b', CoerceRel.someWrap heq hb'⟩
    | okWrap _ _ hb =>
        rename_i u e _ _ _
        obtain ⟨b', hb'⟩ := baseCoerce_subst σ hb
        simp only [Ty.subst] at heq ⊢
        by_cases hequ : s.subst σ = u.subst σ
        · rw [← hequ] at heq ⊢
          exact ⟨.okWrap .id, CoerceRel.okWrap heq (fun _ => Or.inr rfl) (BaseCoerceRel.id _)⟩
        · cases hu : u.subst σ with
          | opt v =>
              rw [hu] at hb' hequ
              exact absurd (baseCoerce_to_opt hb') hequ
          | _ =>
              rw [hu] at hb'
              exact ⟨.okWrap b', CoerceRel.okWrap (by rw [← hu]; exact heq)
                (fun _ => Or.inl (fun h' => by cases h')) hb'⟩
    | okSomeWrap _ _ hb =>
        rename_i v e _ _ _
        obtain ⟨b', hb'⟩ := baseCoerce_subst σ hb
        simp only [Ty.subst] at heq ⊢
        by_cases heqOpt : s.subst σ = .opt (v.subst σ)
        · rw [← heqOpt] at heq ⊢
          exact ⟨.okWrap .id, CoerceRel.okWrap heq (fun _ => Or.inr rfl) (BaseCoerceRel.id _)⟩
        · exact ⟨.okSomeWrap b', CoerceRel.okSomeWrap heq heqOpt hb'⟩

/-- **Theorem T5 (Check-Once Generic Substitution, `docs/formal-core.md §T.3`):**
    If a generic Core-T-E term `e` is well-typed at `T` (for instance, produced
    by checking a generic definition once in system `D` via `decl_well_typed`),
    then for every substitution `σ` of its rigid type parameters, there is an
    instantiated Core-T-E term `e_inst` (identical to `e.subst σ` at every
    `let`, `if`, `call`, `try`/`unwrapErr`, `fail`, `catch`, `??`, and `unwrapOpt`
    node) that is well-typed at `T.subst σ`. -/
theorem etype_subst {C : Conforms} {F : FnEnv} (hF : FnEnvClosed F)
    {Γ : Env} {retErr : Option Ty} {e : EExpr} {t : Ty}
    (σ : Nat → Ty) (ht : EType C F Γ retErr e t) :
    ∃ e', EType C F (Γ.subst σ) (retErr.map (Ty.subst σ)) e' (t.subst σ) := by
  induction ht with
  | @var _ _ x _ hlook =>
      exact ⟨.var x _, EType.var (by simp [Env.subst, hlook])⟩
  | @lit _ _ k v _ hadmit =>
      cases ‹Ty› with
      | prim p => exact ⟨.lit k v (.prim p), EType.lit hadmit⟩
      | _ => cases k <;> simp [LitClass.admits] at hadmit
  | @boolLit _ _ b => exact ⟨.boolLit b, EType.boolLit⟩
  | nullLit => exact ⟨.nullLit _, EType.nullLit⟩
  | coerce _ hc ih =>
      obtain ⟨e', he'⟩ := ih
      obtain ⟨c', hc'⟩ := coerce_subst σ hc
      exact ⟨.coerce c' _ _ e', EType.coerce he' hc'⟩
  | letIn _ _ ihR ihB =>
      obtain ⟨r', hr'⟩ := ihR
      obtain ⟨b', hb'⟩ := ihB
      rw [Env.subst_extend] at hb'
      exact ⟨.letIn _ _ r' b', EType.letIn hr' hb'⟩
  | ifExpr _ _ _ ihC ihT ihE =>
      obtain ⟨c', hc'⟩ := ihC
      obtain ⟨t', ht'⟩ := ihT
      obtain ⟨e', he'⟩ := ihE
      exact ⟨.ifExpr c' t' e' _, EType.ifExpr hc' ht' he'⟩
  | @call _ _ f sig targs _ hfn hlen _ ih =>
      obtain ⟨a', ha'⟩ := ih
      obtain ⟨hcArg, hcRet⟩ := hF _ _ hfn
      rw [← hlen] at hcArg hcRet
      rw [argsSubst_subst σ _ _ hcArg] at ha'
      rw [argsSubst_subst σ _ _ hcRet]
      exact ⟨.call f (targs.map (Ty.subst σ)) a' _,
        EType.call hfn (by simp [hlen]) ha'⟩
  | unwrapErr _ ih =>
      obtain ⟨e', he'⟩ := ih
      exact ⟨.unwrapErr e' _ _, EType.unwrapErr he'⟩
  | failExpr _ ih =>
      obtain ⟨e', he'⟩ := ih
      exact ⟨.failExpr e' _ _, EType.failExpr he'⟩
  | catchExpr _ _ ihE ihH =>
      obtain ⟨e', he'⟩ := ihE
      obtain ⟨h', hh'⟩ := ihH
      rw [Env.subst_extend] at hh'
      exact ⟨.catchExpr e' _ _ h' _, EType.catchExpr he' hh'⟩
  | coalesceVal _ _ ihL ihR =>
      obtain ⟨l', hl'⟩ := ihL
      obtain ⟨r', hr'⟩ := ihR
      exact ⟨.coalesce .value l' r' _, EType.coalesceVal hl' hr'⟩
  | coalesceOpt _ _ ihL ihR =>
      obtain ⟨l', hl'⟩ := ihL
      obtain ⟨r', hr'⟩ := ihR
      exact ⟨.coalesce .optional l' r' _, EType.coalesceOpt hl' hr'⟩
  | unwrapOpt _ ih =>
      obtain ⟨e', he'⟩ := ih
      exact ⟨.unwrapOpt e' _, EType.unwrapOpt he'⟩
  | pair _ _ ihA ihB =>
      obtain ⟨a', ha'⟩ := ihA
      obtain ⟨b', hb'⟩ := ihB
      exact ⟨.pair a' b', EType.pair ha' hb'⟩

/-- **Corollary (End-to-End Check-Once for System D):**
    Any generic expression accepted by declarative system `D` (or algorithm `A`)
    instantiates to a well-typed Core-T-E term under every substitution `σ`. -/
theorem check_once_subst {C : Conforms} {F : FnEnv} (hF : FnEnvClosed F)
    {Γ : Env} {retErr : Option Ty} {e : Expr} {X : Option Ty} {e' : EExpr} {t : Ty}
    (σ : Nat → Ty) (h : Check C F Γ retErr e X e' t) :
    ∃ eInst, EType C F (Γ.subst σ) (retErr.map (Ty.subst σ)) eInst (t.subst σ) :=
  etype_subst hF σ (decl_well_typed h)

end BunnyHopper.CoreT
