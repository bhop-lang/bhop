import BunnyHopper.CoreT.Syntax

/-!
# Core-T: Elaborated Term Typing (Core-T-E) and Soundness (Theorem T1)

Models `docs/formal-core.md §T.3 (T1)` and `§T.4 (Core-T-E)`:
a well-typed Core-T-E term evaluates (under value semantics) to a value of its
type, a propagated error of the enclosing function's error type, or a defined
panic (`unwrap-null`) — never to a stuck state.
-/

namespace BunnyHopper.CoreT

/-- Typing of Core-T-E terms (`F; Γ; retErr ⊢ₑ e : T`).
    `retErr = some E` when inside a function returning `U ! E`. -/
inductive EType (C : Conforms) (F : FnEnv) :
    Env → Option Ty → EExpr → Ty → Prop where
  | var {Γ retErr x t}
      (hlook : Γ x = some t) :
      EType C F Γ retErr (.var x t) t
  | lit {Γ retErr k v t}
      (hadmit : k.admits t = true) :
      EType C F Γ retErr (.lit k v t) t
  | boolLit {Γ retErr b} :
      EType C F Γ retErr (.boolLit b) (.prim .bool)
  | nullLit {Γ retErr inner} :
      EType C F Γ retErr (.nullLit inner) (.opt inner)
  | coerce {Γ retErr c s t e}
      (he : EType C F Γ retErr e s)
      (hc : CoerceRel C s t c) :
      EType C F Γ retErr (.coerce c s t e) t
  | letIn {Γ retErr x tx rhs body tbody}
      (hrhs : EType C F Γ retErr rhs tx)
      (hbody : EType C F (Γ.extend x tx) retErr body tbody) :
      EType C F Γ retErr (.letIn x tx rhs body) tbody
  | ifExpr {Γ retErr cond thn els t}
      (hc : EType C F Γ retErr cond (.prim .bool))
      (ht : EType C F Γ retErr thn t)
      (he : EType C F Γ retErr els t) :
      EType C F Γ retErr (.ifExpr cond thn els t) t
  | call {Γ retErr f sig targs arg}
      (hfn : F f = some sig)
      (hlen : targs.length = sig.nparams)
      (harg : EType C F Γ retErr arg (sig.argTy.subst (argsSubst targs))) :
      EType C F Γ retErr (.call f targs arg (sig.retTy.subst (argsSubst targs)))
        (sig.retTy.subst (argsSubst targs))
  | unwrapErr {Γ e okTy errTy}
      (he : EType C F Γ (some errTy) e (.errUnion okTy errTy)) :
      EType C F Γ (some errTy) (.unwrapErr e okTy errTy) okTy
  | failExpr {Γ e okTy errTy}
      (he : EType C F Γ (some errTy) e errTy) :
      EType C F Γ (some errTy) (.failExpr e okTy errTy) (.errUnion okTy errTy)
  | catchExpr {Γ retErr e errVar errTy handler okTy}
      (he : EType C F Γ retErr e (.errUnion okTy errTy))
      (hh : EType C F (Γ.extend errVar errTy) retErr handler okTy) :
      EType C F Γ retErr (.catchExpr e errVar errTy handler okTy) okTy
  | coalesceVal {Γ retErr lhs rhs inner}
      (hl : EType C F Γ retErr lhs (.opt inner))
      (hr : EType C F Γ retErr rhs inner) :
      EType C F Γ retErr (.coalesce .value lhs rhs inner) inner
  | coalesceOpt {Γ retErr lhs rhs inner}
      (hl : EType C F Γ retErr lhs (.opt inner))
      (hr : EType C F Γ retErr rhs (.opt inner)) :
      EType C F Γ retErr (.coalesce .optional lhs rhs inner) (.opt inner)
  | unwrapOpt {Γ retErr e inner}
      (he : EType C F Γ retErr e (.opt inner)) :
      EType C F Γ retErr (.unwrapOpt e inner) inner
  | pair {Γ retErr a b ta tb}
      (ha : EType C F Γ retErr a ta)
      (hb : EType C F Γ retErr b tb) :
      EType C F Γ retErr (.pair a b) (.pair ta tb)

/-- Core-T-E run-time values (value semantics, `docs/formal-core.md §T.3 (T1)`). -/
inductive Val where
  | num (p : Prim) (v : Int)
  | bool (b : Bool)
  | none (inner : Ty)
  | some (v : Val)
  | ok (v : Val) (errTy : Ty)
  | err (v : Val) (okTy : Ty)
  | pair (a b : Val)
  | seq (elems : List Val) (elemTy : Ty) (isMut : Bool)
  | ref (v : Val) (isMut : Bool)
  | dyn (ifaceId : Nat) (v : Val)

/-- Value typing `⊢ᵥ v : T`. -/
inductive ValType (C : Conforms) : Val → Ty → Prop where
  | num {p v} (hp : p.isInt = true ∨ p.isFloat = true) : ValType C (.num p v) (.prim p)
  | bool {b} : ValType C (.bool b) (.prim .bool)
  | none {inner} : ValType C (.none inner) (.opt inner)
  | some {v inner} (hv : ValType C v inner) : ValType C (.some v) (.opt inner)
  | ok {v u e} (hv : ValType C v u) : ValType C (.ok v e) (.errUnion u e)
  | err {v u e} (hv : ValType C v e) : ValType C (.err v u) (.errUnion u e)
  | pair {a b ta tb} (ha : ValType C a ta) (hb : ValType C b tb) :
      ValType C (.pair a b) (.pair ta tb)
  | array {elems n elemTy} (hlen : elems.length = n)
      (he : ∀ v ∈ elems, ValType C v elemTy) :
      ValType C (.seq elems elemTy false) (.array n elemTy)
  | list {elems elemTy} (he : ∀ v ∈ elems, ValType C v elemTy) :
      ValType C (.seq elems elemTy false) (.list elemTy)
  | slice {elems elemTy isMut} (he : ∀ v ∈ elems, ValType C v elemTy) :
      ValType C (.seq elems elemTy isMut) (.slice isMut elemTy)
  | borrow {v elemTy isMut} (hv : ValType C v elemTy) :
      ValType C (.ref v isMut) (.borrow isMut elemTy)
  | dyn {i v t} (hv : ValType C v t) (hc : C.holds t i = true) :
      ValType C (.dyn i v) (.dynIface i)

/-- Apply a base coercion to a run-time value. -/
def evalBaseCoerce : BaseCoerce → Val → Option Val
  | .id, v => some v
  | .arrayToSlice _, .seq xs t _ => some (.seq xs t false)
  | .listToSlice, .seq xs t _ => some (.seq xs t false)
  | .mutSliceToRead, .seq xs t true => some (.seq xs t false)
  | .mutBorrowToRead, .ref v true => some (.ref v false)
  | .toDyn i, v => some (.dyn i v)
  | _, _ => none

/-- Apply a closed coercion to a run-time value. -/
def evalCoerce (c : Coerce) (toTy : Ty) (v : Val) : Option Val :=
  match c, toTy with
  | .id, _ => some v
  | .base b, _ => evalBaseCoerce b v
  | .someWrap b, _ => (evalBaseCoerce b v).map Val.some
  | .okWrap b, .errUnion _ e => (evalBaseCoerce b v).map (fun v' => .ok v' e)
  | .okSomeWrap b, .errUnion _ e => (evalBaseCoerce b v).map (fun v' => .ok (.some v') e)
  | _, _ => none

theorem evalBaseCoerce_sound {C : Conforms} {s t : Ty} {b : BaseCoerce} {v : Val}
    (hv : ValType C v s) (hb : BaseCoerceRel C s t b) :
    ∃ v', evalBaseCoerce b v = some v' ∧ ValType C v' t := by
  cases hb with
  | id => exact ⟨v, rfl, hv⟩
  | arrayToSlice _ _ =>
      cases hv with
      | array _ he => exact ⟨.seq _ _ false, rfl, ValType.slice he⟩
  | listToSlice _ =>
      cases hv with
      | list he => exact ⟨.seq _ _ false, rfl, ValType.slice he⟩
  | mutSliceToRead _ =>
      cases hv with
      | slice he => exact ⟨.seq _ _ false, rfl, ValType.slice he⟩
  | mutBorrowToRead _ =>
      cases hv with
      | borrow hv' => exact ⟨.ref _ false, rfl, ValType.borrow hv'⟩
  | toDyn _ hc =>
      exact ⟨.dyn _ v, rfl, ValType.dyn hv hc⟩

theorem evalCoerce_sound {C : Conforms} {s t : Ty} {c : Coerce} {v : Val}
    (hv : ValType C v s) (hc : CoerceRel C s t c) :
    ∃ v', evalCoerce c t v = some v' ∧ ValType C v' t := by
  cases hc with
  | id => exact ⟨v, rfl, hv⟩
  | base _ _ _ hb =>
      obtain ⟨v', hev, hvt⟩ := evalBaseCoerce_sound hv hb
      exact ⟨v', hev, hvt⟩
  | someWrap _ hb =>
      obtain ⟨v', hev, hvt⟩ := evalBaseCoerce_sound hv hb
      exact ⟨.some v', by simp [evalCoerce, hev], ValType.some hvt⟩
  | okWrap _ _ hb =>
      obtain ⟨v', hev, hvt⟩ := evalBaseCoerce_sound hv hb
      exact ⟨.ok v' _, by simp [evalCoerce, hev], ValType.ok hvt⟩
  | okSomeWrap _ _ hb =>
      obtain ⟨v', hev, hvt⟩ := evalBaseCoerce_sound hv hb
      exact ⟨.ok (.some v') _, by simp [evalCoerce, hev], ValType.ok (ValType.some hvt)⟩

/-- Outcome of evaluating a Core-T-E expression. -/
inductive EvalRes where
  | ok (v : Val)
  | propErr (v : Val)
  | panicUnwrapNull
  | stuck

/-- Value environment `ρ` mapping local variable ids to values. -/
abbrev VEnv := Nat → Option Val

def VEnv.extend (ρ : VEnv) (x : Nat) (v : Val) : VEnv :=
  fun y => if y = x then some v else ρ y

/-- Soundness of value environment `ρ` against typing environment `Γ`. -/
def VEnvOk (C : Conforms) (ρ : VEnv) (Γ : Env) : Prop :=
  ∀ x t, Γ x = some t → ∃ v, ρ x = some v ∧ ValType C v t

theorem VEnvOk.extend {C : Conforms} {ρ : VEnv} {Γ : Env} {x : Nat} {v : Val} {t : Ty}
    (hρ : VEnvOk C ρ Γ) (hv : ValType C v t) :
    VEnvOk C (ρ.extend x v) (Γ.extend x t) := by
  intro y ty hy
  unfold Env.extend at hy
  unfold VEnv.extend
  by_cases hxy : y = x
  · subst hxy; simp at hy; subst hy; exact ⟨v, by simp, hv⟩
  · simp [hxy] at hy ⊢; exact hρ y ty hy

/-- Abstract call semantics: a well-typed call returns a value of its
    instantiated return type (models `F` without tying Core-T to recursion). -/
structure CallSem (C : Conforms) (F : FnEnv) where
  evalCall : Nat → List Ty → Val → EvalRes
  sound : ∀ f sig targs v,
    F f = some sig →
    targs.length = sig.nparams →
    ValType C v (sig.argTy.subst (argsSubst targs)) →
    match evalCall f targs v with
    | .ok r => ValType C r (sig.retTy.subst (argsSubst targs))
    | .panicUnwrapNull => True
    | .propErr _ => False
    | .stuck => False

/-- Deterministic big-step evaluator for Core-T-E expressions. -/
def eval (C : Conforms) (F : FnEnv) (cs : CallSem C F) (ρ : VEnv) : EExpr → EvalRes
  | .var x _ =>
      match ρ x with
      | some v => .ok v
      | none => .stuck
  | .lit _ n (.prim p) => .ok (.num p n)
  | .lit _ _ _ => .stuck
  | .boolLit b => .ok (.bool b)
  | .nullLit inner => .ok (.none inner)
  | .coerce c _ toTy e =>
      match eval C F cs ρ e with
      | .ok v =>
          match evalCoerce c toTy v with
          | some v' => .ok v'
          | none => .stuck
      | other => other
  | .letIn x _ rhs body =>
      match eval C F cs ρ rhs with
      | .ok v => eval C F cs (ρ.extend x v) body
      | other => other
  | .ifExpr cond thn els _ =>
      match eval C F cs ρ cond with
      | .ok (.bool true) => eval C F cs ρ thn
      | .ok (.bool false) => eval C F cs ρ els
      | .ok _ => .stuck
      | other => other
  | .call f targs arg _ =>
      match eval C F cs ρ arg with
      | .ok v => cs.evalCall f targs v
      | other => other
  | .unwrapErr e _ _ =>
      match eval C F cs ρ e with
      | .ok (.ok v _) => .ok v
      | .ok (.err ev _) => .propErr ev
      | .ok _ => .stuck
      | other => other
  | .failExpr e okTy _ =>
      match eval C F cs ρ e with
      | .ok ev => .ok (.err ev okTy)
      | other => other
  | .catchExpr e errVar _ handler _ =>
      match eval C F cs ρ e with
      | .ok (.ok v _) => .ok v
      | .ok (.err ev _) => eval C F cs (ρ.extend errVar ev) handler
      | .ok _ => .stuck
      | other => other
  | .coalesce form lhs rhs _ =>
      match eval C F cs ρ lhs with
      | .ok (.some v) =>
          match form with
          | .value => .ok v
          | .optional => .ok (.some v)
      | .ok (.none _) => eval C F cs ρ rhs
      | .ok _ => .stuck
      | other => other
  | .unwrapOpt e _ =>
      match eval C F cs ρ e with
      | .ok (.some v) => .ok v
      | .ok (.none _) => .panicUnwrapNull
      | .ok _ => .stuck
      | other => other
  | .pair a b =>
      match eval C F cs ρ a with
      | .ok va =>
          match eval C F cs ρ b with
          | .ok vb => .ok (.pair va vb)
          | other => other
      | other => other

/-- **Theorem T1 (Soundness of Core-T-E, `docs/formal-core.md §T.3`):**
    Every well-typed Core-T-E term evaluates to a value of its type, a
    propagated error of the enclosing function's error type, or a defined
    `unwrap-null` panic — never `stuck`. -/
theorem coreTE_sound {C : Conforms} {F : FnEnv} (cs : CallSem C F)
    {Γ : Env} {retErr : Option Ty} {e : EExpr} {t : Ty} {ρ : VEnv}
    (ht : EType C F Γ retErr e t) (hρ : VEnvOk C ρ Γ) :
    match eval C F cs ρ e with
    | .ok v => ValType C v t
    | .propErr ev => ∃ errTy, retErr = some errTy ∧ ValType C ev errTy
    | .panicUnwrapNull => True
    | .stuck => False := by
  induction ht generalizing ρ with
  | var hlook =>
      obtain ⟨v, hv, hvt⟩ := hρ _ _ hlook
      simp [eval, hv, hvt]
  | lit hadmit =>
      cases ‹Ty› with
      | prim p =>
          have hp : p.isInt = true ∨ p.isFloat = true := by
            cases ‹LitClass› <;> simp [LitClass.admits] at hadmit <;> simp [hadmit]
          simp [eval]; exact ValType.num hp
      | _ => cases ‹LitClass› <;> simp [LitClass.admits] at hadmit
  | boolLit =>
      simp [eval]; exact ValType.bool
  | nullLit =>
      simp [eval]; exact ValType.none
  | coerce he hc ih =>
      have h1 := ih hρ
      simp only [eval]
      cases hres : eval C F cs ρ _ with
      | ok v =>
          rw [hres] at h1
          obtain ⟨v', hev, hvt⟩ := evalCoerce_sound h1 hc
          simp [hev, hvt]
      | propErr ev => rw [hres] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hres] at h1; exact h1
  | letIn hrhs hbody ihR ihB =>
      have h1 := ihR hρ
      simp only [eval]
      cases hres : eval C F cs ρ _ with
      | ok v =>
          rw [hres] at h1
          exact ihB (hρ.extend h1)
      | propErr ev => rw [hres] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hres] at h1; exact h1
  | ifExpr hc ht he ihC ihT ihE =>
      have h1 := ihC hρ
      simp only [eval]
      cases hres : eval C F cs ρ _ with
      | ok v =>
          rw [hres] at h1
          cases h1 with
          | bool =>
              cases ‹Bool›
              · exact ihE hρ
              · exact ihT hρ
          | num hp => simp [Prim.isInt, Prim.isFloat] at hp
      | propErr ev => rw [hres] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hres] at h1; exact h1
  | call hfn hlen harg ih =>
      have h1 := ih hρ
      simp only [eval]
      cases hres : eval C F cs ρ _ with
      | ok v =>
          rw [hres] at h1
          have hcall := cs.sound _ _ _ v hfn hlen h1
          simp only
          cases hcres : cs.evalCall _ _ v with
          | ok r => rw [hcres] at hcall; exact hcall
          | propErr ev => rw [hcres] at hcall; exact False.elim hcall
          | panicUnwrapNull => trivial
          | stuck => rw [hcres] at hcall; exact hcall
      | propErr ev => rw [hres] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hres] at h1; exact h1
  | unwrapErr he ih =>
      have h1 := ih hρ
      simp only [eval]
      cases hres : eval C F cs ρ _ with
      | ok v =>
          rw [hres] at h1
          cases h1 with
          | ok hv => exact hv
          | err hv => exact ⟨_, rfl, hv⟩
      | propErr ev => rw [hres] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hres] at h1; exact h1
  | failExpr he ih =>
      have h1 := ih hρ
      simp only [eval]
      cases hres : eval C F cs ρ _ with
      | ok v => rw [hres] at h1; exact ValType.err h1
      | propErr ev => rw [hres] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hres] at h1; exact h1
  | catchExpr he hh ihE ihH =>
      have h1 := ihE hρ
      simp only [eval]
      cases hres : eval C F cs ρ _ with
      | ok v =>
          rw [hres] at h1
          cases h1 with
          | ok hv => exact hv
          | err hv => exact ihH (hρ.extend hv)
      | propErr ev => rw [hres] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hres] at h1; exact h1
  | coalesceVal hl hr ihL ihR =>
      have h1 := ihL hρ
      simp only [eval]
      cases hres : eval C F cs ρ _ with
      | ok v =>
          rw [hres] at h1
          cases h1 with
          | some hv => exact hv
          | none => exact ihR hρ
      | propErr ev => rw [hres] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hres] at h1; exact h1
  | coalesceOpt hl hr ihL ihR =>
      have h1 := ihL hρ
      simp only [eval]
      cases hres : eval C F cs ρ _ with
      | ok v =>
          rw [hres] at h1
          cases h1 with
          | some hv => exact ValType.some hv
          | none => exact ihR hρ
      | propErr ev => rw [hres] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hres] at h1; exact h1
  | unwrapOpt he ih =>
      have h1 := ih hρ
      simp only [eval]
      cases hres : eval C F cs ρ _ with
      | ok v =>
          rw [hres] at h1
          cases h1 with
          | some hv => exact hv
          | none => trivial
      | propErr ev => rw [hres] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hres] at h1; exact h1
  | pair ha hb ihA ihB =>
      have h1 := ihA hρ
      simp only [eval]
      cases hresA : eval C F cs ρ _ with
      | ok va =>
          rw [hresA] at h1
          have h2 := ihB hρ
          cases hresB : eval C F cs ρ _ with
          | ok vb => rw [hresB] at h2; exact ValType.pair h1 h2
          | propErr ev => rw [hresB] at h2; exact h2
          | panicUnwrapNull => trivial
          | stuck => rw [hresB] at h2; exact h2
      | propErr ev => rw [hresA] at h1; exact h1
      | panicUnwrapNull => trivial
      | stuck => rw [hresA] at h1; exact h1

end BunnyHopper.CoreT
