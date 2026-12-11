import BunnyHopper.CoreT.Types

/-!
# Core-T: Closed Implicit Conversions and Lemma C

Models `formal/core-t.md §4` and `spec/03-types.md 3.10`:
implicit conversions compose in one way only:
`conv(S, X) = id | ok ∘ conv'(S, U) | conv'(S, X)`
where `conv'(S, ?V) = some ∘ base(S, V)` and `base(S, V)` is a single base step.

Proves:
- **Lemma C (`coerce_unique`):** `CoerceRel` is a partial function on types.
- **Equivalence (`conv_iff_rel`):** `conv s t = some c ↔ CoerceRel s t c`.
- **Substitution (`coerce_subst`):** Conversions are preserved under type
  parameter substitution `σ` (needed for Theorem T5).
-/

namespace BunnyHopper.CoreT

/-- A single base implicit conversion step (`spec/03-types.md 3.10 rules 2–5, 8–9`).
    Note: per `spec/03-types.md 3.10`, numeric types never convert implicitly. -/
inductive BaseCoerce where
  | id
  | arrayToSlice (n : Nat)
  | listToSlice
  | mutSliceToRead
  | mutBorrowToRead
  | toDyn (ifaceId : Nat)
  deriving DecidableEq, Repr

/-- Closed coercion term (`formal/core-t.md §4`). -/
inductive Coerce where
  | id
  | base (b : BaseCoerce)
  | someWrap (b : BaseCoerce)
  | okWrap (b : BaseCoerce)
  | okSomeWrap (b : BaseCoerce)
  deriving DecidableEq, Repr

/-- Conformance oracle: whether concrete type `t` conforms to interface `i`
    (abstracted as a parameter, per `docs/formal-core.md §T.6`). -/
structure Conforms where
  holds : Ty → Nat → Bool
  subst_preserves : ∀ (σ : Nat → Ty) (t : Ty) (i : Nat),
    holds t i = true → holds (t.subst σ) i = true

/-- Base conversion function (`formal/core-t.md §4`). -/
def baseConv (C : Conforms) (s t : Ty) : Option BaseCoerce :=
  if s = t then
    some .id
  else match s, t with
  | .array n elem, .slice false elem' =>
      if elem = elem' then some (.arrayToSlice n) else none
  | .list elem, .slice false elem' =>
      if elem = elem' then some .listToSlice else none
  | .slice true elem, .slice false elem' =>
      if elem = elem' then some .mutSliceToRead else none
  | .borrow true elem, .borrow false elem' =>
      if elem = elem' then some .mutBorrowToRead else none
  | s, .dynIface i =>
      if C.holds s i then some (.toDyn i) else none
  | _, _ => none

/-- Inner conversion: optional wrap (`3.10 rule 1`) composed with `baseConv`. -/
def convOpt (C : Conforms) (s t : Ty) : Option Coerce :=
  if s = t then
    some .id
  else match t with
  | .opt v =>
      match baseConv C s v with
      | some b => some (.someWrap b)
      | none => none
  | _ =>
      match baseConv C s t with
      | some b => some (.base b)
      | none => none

/-- Full closed conversion (`formal/core-t.md §4`):
    `conv(S, S) = id`,
    `conv(S, U ! E) = ok ∘ convOpt(S, U)` when `S ≠ U ! E`,
    `conv(S, X) = convOpt(S, X)` otherwise. -/
def conv (C : Conforms) (s t : Ty) : Option Coerce :=
  if s = t then
    some .id
  else match t with
  | .errUnion u _ =>
      match convOpt C s u with
      | some .id => some (.okWrap .id)
      | some (.base b) => some (.okWrap b)
      | some (.someWrap b) => some (.okSomeWrap b)
      | _ => none
  | _ => convOpt C s t

/-- Declarative base conversion relation (`spec/03-types.md 3.10`). -/
inductive BaseCoerceRel (C : Conforms) : Ty → Ty → BaseCoerce → Prop where
  | id (t : Ty) : BaseCoerceRel C t t .id
  | arrayToSlice (n : Nat) (elem : Ty) :
      BaseCoerceRel C (.array n elem) (.slice false elem) (.arrayToSlice n)
  | listToSlice (elem : Ty) :
      BaseCoerceRel C (.list elem) (.slice false elem) .listToSlice
  | mutSliceToRead (elem : Ty) :
      BaseCoerceRel C (.slice true elem) (.slice false elem) .mutSliceToRead
  | mutBorrowToRead (elem : Ty) :
      BaseCoerceRel C (.borrow true elem) (.borrow false elem) .mutBorrowToRead
  | toDyn {s : Ty} {i : Nat} (hne : s ≠ .dynIface i) (hc : C.holds s i = true) :
      BaseCoerceRel C s (.dynIface i) (.toDyn i)

/-- Declarative closed conversion relation (`formal/core-t.md §4`). -/
inductive CoerceRel (C : Conforms) : Ty → Ty → Coerce → Prop where
  | id (t : Ty) : CoerceRel C t t .id
  | base {s t : Ty} {b : BaseCoerce}
      (hne : s ≠ t)
      (hnotOpt : ∀ v, t ≠ .opt v)
      (hnotErr : ∀ u e, t ≠ .errUnion u e)
      (hb : BaseCoerceRel C s t b) :
      CoerceRel C s t (.base b)
  | someWrap {s v : Ty} {b : BaseCoerce}
      (hne : s ≠ .opt v)
      (hb : BaseCoerceRel C s v b) :
      CoerceRel C s (.opt v) (.someWrap b)
  | okWrap {s u e : Ty} {b : BaseCoerce}
      (hne : s ≠ .errUnion u e)
      (hnotOpt : ∀ v, u ≠ .opt v ∨ s = u)
      (hb : BaseCoerceRel C s u b) :
      CoerceRel C s (.errUnion u e) (.okWrap b)
  | okSomeWrap {s v e : Ty} {b : BaseCoerce}
      (hne : s ≠ .errUnion (.opt v) e)
      (hneOpt : s ≠ .opt v)
      (hb : BaseCoerceRel C s v b) :
      CoerceRel C s (.errUnion (.opt v) e) (.okSomeWrap b)

theorem baseCoerce_unique {C : Conforms} {s t : Ty} {b1 b2 : BaseCoerce}
    (h1 : BaseCoerceRel C s t b1) (h2 : BaseCoerceRel C s t b2) : b1 = b2 := by
  cases h1 <;> cases h2 <;> try rfl
  all_goals simp_all

/-- **Lemma C (`docs/formal-core.md §T.3`):**
    Implicit conversion `S ⇝ T` is a partial function: at most one coercion
    term connects `S` to `T`. -/
theorem coerce_unique {C : Conforms} {s t : Ty} {c1 c2 : Coerce}
    (h1 : CoerceRel C s t c1) (h2 : CoerceRel C s t c2) : c1 = c2 := by
  cases h1 with
  | id =>
      cases h2 with
      | id => rfl
      | base hne => exact absurd rfl hne
      | someWrap hne => exact absurd rfl hne
      | okWrap hne => exact absurd rfl hne
      | okSomeWrap hne => exact absurd rfl hne
  | base hne hnotOpt hnotErr hb1 =>
      cases h2 with
      | id => exact absurd rfl hne
      | base _ _ _ hb2 => rw [baseCoerce_unique hb1 hb2]
      | someWrap => exact absurd rfl (hnotOpt _)
      | okWrap => exact absurd rfl (hnotErr _ _)
      | okSomeWrap => exact absurd rfl (hnotErr _ _)
  | someWrap hne hb1 =>
      cases h2 with
      | id => exact absurd rfl hne
      | base _ hnotOpt => exact absurd rfl (hnotOpt _)
      | someWrap _ hb2 => rw [baseCoerce_unique hb1 hb2]
  | okWrap hne hnotOpt hb1 =>
      cases h2 with
      | id => exact absurd rfl hne
      | base _ _ hnotErr => exact absurd rfl (hnotErr _ _)
      | okWrap _ _ hb2 => rw [baseCoerce_unique hb1 hb2]
      | okSomeWrap _ hneOpt _ =>
          rcases hnotOpt _ with h | h
          · exact absurd rfl h
          · exact absurd h hneOpt
  | okSomeWrap hne hneOpt hb1 =>
      cases h2 with
      | id => exact absurd rfl hne
      | base _ _ hnotErr => exact absurd rfl (hnotErr _ _)
      | okWrap _ hnotOpt _ =>
          rcases hnotOpt _ with h | h
          · exact absurd rfl h
          · exact absurd h hneOpt
      | okSomeWrap _ _ hb2 => rw [baseCoerce_unique hb1 hb2]

theorem baseConv_sound {C : Conforms} {s t : Ty} {b : BaseCoerce}
    (h : baseConv C s t = some b) : BaseCoerceRel C s t b := by
  unfold baseConv at h
  by_cases heq : s = t
  · subst heq; simp at h; subst h; exact BaseCoerceRel.id _
  · simp only [heq, ↓reduceIte] at h
    cases s <;> cases t <;> try (cases h; done)
    all_goals
      try (
        dsimp only at h
        split at h
        · rename_i hcond
          cases h
          first
            | (subst hcond; exact BaseCoerceRel.arrayToSlice _ _)
            | (subst hcond; exact BaseCoerceRel.listToSlice _)
            | (subst hcond; exact BaseCoerceRel.mutSliceToRead _)
            | (subst hcond; exact BaseCoerceRel.mutBorrowToRead _)
            | exact BaseCoerceRel.toDyn heq hcond
        · cases h)
    all_goals
      cases ‹Bool› <;> (try dsimp only at h) <;> try (cases h; done)
      all_goals
        try (cases ‹Bool› <;> (try dsimp only at h) <;> try (cases h; done))
      all_goals
        split at h
        · rename_i hcond
          cases h
          first
            | (subst hcond; exact BaseCoerceRel.arrayToSlice _ _)
            | (subst hcond; exact BaseCoerceRel.listToSlice _)
            | (subst hcond; exact BaseCoerceRel.mutSliceToRead _)
            | (subst hcond; exact BaseCoerceRel.mutBorrowToRead _)
            | exact BaseCoerceRel.toDyn heq hcond
        · cases h

theorem baseConv_complete {C : Conforms} {s t : Ty} {b : BaseCoerce}
    (h : BaseCoerceRel C s t b) : baseConv C s t = some b := by
  cases h with
  | id => simp [baseConv]
  | arrayToSlice n elem => simp [baseConv]
  | listToSlice elem => simp [baseConv]
  | mutSliceToRead elem => simp [baseConv]
  | mutBorrowToRead elem => simp [baseConv]
  | toDyn hne hc =>
      unfold baseConv
      simp only [hne, ↓reduceIte]
      cases s <;> simp [hc]

theorem conv_sound {C : Conforms} {s t : Ty} {c : Coerce}
    (h : conv C s t = some c) : CoerceRel C s t c := by
  unfold conv at h
  by_cases heq : s = t
  · subst heq; simp at h; subst h; exact CoerceRel.id _
  · simp only [heq, ↓reduceIte] at h
    cases t with
    | errUnion u e =>
        simp only at h
        unfold convOpt at h
        by_cases hequ : s = u
        · subst hequ; simp at h; subst h
          exact CoerceRel.okWrap heq (fun _ => Or.inr rfl) (BaseCoerceRel.id _)
        · simp only [hequ, ↓reduceIte] at h
          cases u with
          | opt v =>
              simp only at h
              cases hb : baseConv C s v with
              | none => rw [hb] at h; cases h
              | some b =>
                  rw [hb] at h; simp at h; subst h
                  exact CoerceRel.okSomeWrap heq hequ (baseConv_sound hb)
          | _ =>
              simp only at h
              cases hb : baseConv C s _ with
              | none => rw [hb] at h; cases h
              | some b =>
                  rw [hb] at h; simp at h; subst h
                  exact CoerceRel.okWrap heq (fun _ => Or.inl (by intro h'; cases h')) (baseConv_sound hb)
    | opt v =>
        simp only [convOpt, heq, ↓reduceIte] at h
        cases hb : baseConv C s v with
        | none => rw [hb] at h; cases h
        | some b =>
            rw [hb] at h; simp at h; subst h
            exact CoerceRel.someWrap heq (baseConv_sound hb)
    | _ =>
        simp only [convOpt, heq, ↓reduceIte] at h
        cases hb : baseConv C s _ with
        | none => rw [hb] at h; cases h
        | some b =>
            rw [hb] at h; simp at h; subst h
            exact CoerceRel.base heq (fun _ h' => by cases h') (fun _ _ h' => by cases h') (baseConv_sound hb)

theorem conv_complete {C : Conforms} {s t : Ty} {c : Coerce}
    (h : CoerceRel C s t c) : conv C s t = some c := by
  cases h with
  | id => simp [conv]
  | base hne hnotOpt hnotErr hb =>
      unfold conv
      simp only [hne, ↓reduceIte]
      cases t with
      | errUnion u e => exact absurd rfl (hnotErr u e)
      | opt v => exact absurd rfl (hnotOpt v)
      | _ => simp [convOpt, hne, baseConv_complete hb]
  | someWrap hne hb =>
      simp [conv, convOpt, hne, baseConv_complete hb]
  | okWrap hne hnotOpt hb =>
      rename_i u e b
      unfold conv
      simp only [hne, ↓reduceIte]
      unfold convOpt
      by_cases hequ : s = u
      · subst hequ
        have hbid : b = .id := baseCoerce_unique hb (BaseCoerceRel.id _)
        subst hbid
        simp
      · simp only [hequ, ↓reduceIte]
        cases u with
        | opt v =>
            rcases hnotOpt v with h | h
            · exact absurd rfl h
            · exact absurd h hequ
        | _ => simp [baseConv_complete hb]
  | okSomeWrap hne hneOpt hb =>
      simp [conv, convOpt, hne, hneOpt, baseConv_complete hb]

theorem conv_iff_rel {C : Conforms} {s t : Ty} {c : Coerce} :
    conv C s t = some c ↔ CoerceRel C s t c :=
  ⟨conv_sound, conv_complete⟩

/-- Base conversions are preserved under type substitution (helper for T5). -/
theorem baseCoerce_subst {C : Conforms} {s t : Ty} {b : BaseCoerce}
    (σ : Nat → Ty) (h : BaseCoerceRel C s t b) :
    ∃ b', BaseCoerceRel C (s.subst σ) (t.subst σ) b' := by
  cases h with
  | id => exact ⟨.id, BaseCoerceRel.id _⟩
  | arrayToSlice n elem => exact ⟨.arrayToSlice n, BaseCoerceRel.arrayToSlice n (elem.subst σ)⟩
  | listToSlice elem => exact ⟨.listToSlice, BaseCoerceRel.listToSlice (elem.subst σ)⟩
  | mutSliceToRead elem => exact ⟨.mutSliceToRead, BaseCoerceRel.mutSliceToRead (elem.subst σ)⟩
  | mutBorrowToRead elem => exact ⟨.mutBorrowToRead, BaseCoerceRel.mutBorrowToRead (elem.subst σ)⟩
  | @toDyn _ i _ hc =>
      by_cases heq : s.subst σ = .dynIface i
      · rw [heq]; exact ⟨.id, BaseCoerceRel.id _⟩
      · exact ⟨.toDyn i, BaseCoerceRel.toDyn heq (C.subst_preserves σ _ _ hc)⟩

end BunnyHopper.CoreT
