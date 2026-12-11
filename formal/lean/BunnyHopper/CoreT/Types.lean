/-!
# Core-T: Types, Kinds, and Substitution

Models `formal/core-t.md §2.1` and `docs/formal-core.md §T.7` (shared kinds and
the kind bridge lemma).
-/

namespace BunnyHopper.CoreT

/-- Primitive scalar and built-in atomic types (`formal/core-t.md §1.1`). -/
inductive Prim where
  | i8 | i16 | i32 | i64
  | u8 | u16 | u32 | u64
  | f32 | f64
  | bool | char | str | void | never
  deriving DecidableEq, Repr

/-- Parameter passing modes (`spec/04-declarations.md 4.2`). -/
inductive Mode where
  | brw
  | mut
  | move
  deriving DecidableEq, Repr

/-- Core-T types (`formal/core-t.md §2.1`, `spec/03-types.md`). -/
inductive Ty where
  | prim (p : Prim)
  | opt (inner : Ty)
  | errUnion (ok err : Ty)
  | pair (a b : Ty)
  | array (n : Nat) (elem : Ty)
  | list (elem : Ty)
  | slice (isMut : Bool) (elem : Ty)
  | borrow (isMut : Bool) (elem : Ty)
  | named (id : Nat) (arg : Ty)
  | param (id : Nat)
  | dynIface (ifaceId : Nat)
  | fnTy (isShared : Bool) (arg : Ty) (ret : Ty)
  deriving DecidableEq, Repr

namespace Prim

def isInt : Prim → Bool
  | .i8 | .i16 | .i32 | .i64 | .u8 | .u16 | .u32 | .u64 => true
  | _ => false

def isFloat : Prim → Bool
  | .f32 | .f64 => true
  | _ => false

end Prim

/-- Structural kinds (`spec/03-types.md 3.1`, `docs/formal-core.md §T.7`). -/
inductive Kind where
  | plain
  | owned
  | scoped
  | paramOnly
  deriving DecidableEq, Repr

namespace Kind

/-- Lattice join of kinds for composite types:
    `plain < owned < scoped < paramOnly`. -/
def join : Kind → Kind → Kind
  | .paramOnly, _ | _, .paramOnly => .paramOnly
  | .scoped, _ | _, .scoped => .scoped
  | .owned, _ | _, .owned => .owned
  | .plain, .plain => .plain

/-- Kind refinement `k₁ ≤ k₂`: `k₁` satisfies every bound that `k₂` satisfies
    (e.g., `plain` refines `owned`, `owned` refines `scoped`). -/
def Refines : Kind → Kind → Prop
  | .plain, _ => True
  | .owned, .owned | .owned, .scoped | .owned, .paramOnly => True
  | .scoped, .scoped | .scoped, .paramOnly => True
  | .paramOnly, .paramOnly => True
  | _, _ => False

theorem refines_refl (k : Kind) : Refines k k := by
  cases k <;> trivial

theorem refines_trans {a b c : Kind} (h1 : Refines a b) (h2 : Refines b c) : Refines a c := by
  cases a <;> cases b <;> cases c <;> simp_all [Refines]

theorem join_mono {a1 a2 b1 b2 : Kind}
    (ha : Refines a1 a2) (hb : Refines b1 b2) :
    Refines (join a1 b1) (join a2 b2) := by
  cases a1 <;> cases a2 <;> cases b1 <;> cases b2 <;> simp_all [Refines, join]

end Kind

namespace Ty

/-- Substitution of rigid type parameters (`T[σ/P]`). -/
def subst (σ : Nat → Ty) : Ty → Ty
  | .prim p => .prim p
  | .opt t => .opt (subst σ t)
  | .errUnion u e => .errUnion (subst σ u) (subst σ e)
  | .pair a b => .pair (subst σ a) (subst σ b)
  | .array n t => .array n (subst σ t)
  | .list t => .list (subst σ t)
  | .slice m t => .slice m (subst σ t)
  | .borrow m t => .borrow m (subst σ t)
  | .named id arg => .named id (subst σ arg)
  | .param id => σ id
  | .dynIface i => .dynIface i
  | .fnTy s a r => .fnTy s (subst σ a) (subst σ r)

theorem subst_id (t : Ty) : subst Ty.param t = t := by
  induction t with
  | prim _ => rfl
  | opt u ih => simp [subst, ih]
  | errUnion u e ihu ihe => simp [subst, ihu, ihe]
  | pair a b iha ihb => simp [subst, iha, ihb]
  | array n u ih => simp [subst, ih]
  | list u ih => simp [subst, ih]
  | slice m u ih => simp [subst, ih]
  | borrow m u ih => simp [subst, ih]
  | named id a ih => simp [subst, ih]
  | param _ => rfl
  | dynIface _ => rfl
  | fnTy s a r iha ihr => simp [subst, iha, ihr]

theorem subst_comp (σ₁ σ₂ : Nat → Ty) (t : Ty) :
    subst σ₂ (subst σ₁ t) = subst (fun i => subst σ₂ (σ₁ i)) t := by
  induction t with
  | prim _ => rfl
  | opt u ih => simp [subst, ih]
  | errUnion u e ihu ihe => simp [subst, ihu, ihe]
  | pair a b iha ihb => simp [subst, iha, ihb]
  | array n u ih => simp [subst, ih]
  | list u ih => simp [subst, ih]
  | slice m u ih => simp [subst, ih]
  | borrow m u ih => simp [subst, ih]
  | named id a ih => simp [subst, ih]
  | param _ => rfl
  | dynIface _ => rfl
  | fnTy s a r iha ihr => simp [subst, iha, ihr]

/-- Kind of a type given a kind bound environment `Δ : Nat → Kind` for rigid
    type parameters (`spec/03-types.md 3.1`, `spec/08-generics.md 8.4`). -/
def kindOf (Δ : Nat → Kind) : Ty → Kind
  | .prim .str => .owned
  | .prim _ => .plain
  | .opt t => kindOf Δ t
  | .errUnion u e => Kind.join (kindOf Δ u) (kindOf Δ e)
  | .pair a b => Kind.join (kindOf Δ a) (kindOf Δ b)
  | .array _ t => kindOf Δ t
  | .list _ => .owned
  | .slice _ _ => .paramOnly
  | .borrow _ _ => .scoped
  | .named _ arg => Kind.join .owned (kindOf Δ arg)
  | .param id => Δ id
  | .dynIface _ => .paramOnly
  | .fnTy true _ _ => .owned
  | .fnTy false _ _ => .paramOnly

/-- **Kind Bridge Lemma (`docs/formal-core.md §T.7`).**
    If a substitution `σ` refines every rigid parameter's declared kind bound
    `Δ(id)` (e.g., a `Plain` bound gets a `Plain` type, an `Owned` / `Storable`
    bound gets a `Plain` or `Owned` type), then `kindOf Δ' (t.subst σ)` refines
    `kindOf Δ t`. -/
theorem kind_subst_refines (Δ Δ' : Nat → Kind) (σ : Nat → Ty)
    (hσ : ∀ i, Kind.Refines (kindOf Δ' (σ i)) (Δ i)) (t : Ty) :
    Kind.Refines (kindOf Δ' (subst σ t)) (kindOf Δ t) := by
  induction t with
  | prim p => cases p <;> exact Kind.refines_refl _
  | opt u ih => exact ih
  | errUnion u e ihu ihe => exact Kind.join_mono ihu ihe
  | pair a b iha ihb => exact Kind.join_mono iha ihb
  | array _ u ih => exact ih
  | list _ => exact Kind.refines_refl _
  | slice _ _ => exact Kind.refines_refl _
  | borrow _ _ => exact Kind.refines_refl _
  | named _ arg ih => exact Kind.join_mono (Kind.refines_refl _) ih
  | param i => exact hσ i
  | dynIface _ => exact Kind.refines_refl _
  | fnTy s _ _ => cases s <;> exact Kind.refines_refl _

end Ty

end BunnyHopper.CoreT
