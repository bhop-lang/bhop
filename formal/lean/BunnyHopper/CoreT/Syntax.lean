import BunnyHopper.CoreT.Coerce

/-!
# Core-T: Surface (Core-T-S) and Elaborated (Core-T-E) Syntax

Models `formal/core-t.md §1.1, §2.3` and `docs/formal-core.md §T.4`.
-/

namespace BunnyHopper.CoreT

/-- Untyped constant class (`formal/core-t.md §2.2`). -/
inductive LitClass where
  | int
  | float
  deriving DecidableEq, Repr

/-- Default type for an untyped constant (`formal/core-t.md §5.2`, `spec 2.7`). -/
def LitClass.defaultTy : LitClass → Ty
  | .int => .prim .i64
  | .float => .prim .f64

/-- Whether a type admits a constant of class `k` (`spec 2.7`):
    untyped integer constants fit any integer or floating-point type;
    untyped float constants fit floating-point types only. -/
def LitClass.admits : LitClass → Ty → Bool
  | .int, .prim p => p.isInt || p.isFloat
  | .float, .prim p => p.isFloat
  | _, _ => false

/-- Function signature in the global environment `Σ` (`formal/core-t.md §5.4`).
    `nparams` is the number of generic type parameters `0..nparams-1`. -/
structure FnSig where
  nparams : Nat
  argTy : Ty
  retTy : Ty
  deriving DecidableEq, Repr

/-- Local typing environment `Γ` mapping variable ids to their types. -/
abbrev Env := Nat → Option Ty

def Env.extend (Γ : Env) (x : Nat) (t : Ty) : Env :=
  fun y => if y = x then some t else Γ y

/-- Global function environment `Σ`. -/
abbrev FnEnv := Nat → Option FnSig

/-- Core-T-S surface expressions (`formal/core-t.md §1.1, §5`). -/
inductive Expr where
  | var (x : Nat)
  | lit (k : LitClass) (val : Int)
  | boolLit (b : Bool)
  | nullLit
  | letIn (x : Nat) (ann : Option Ty) (rhs : Expr) (body : Expr)
  | ifExpr (cond thn els : Expr)
  | call (f : Nat) (targs : List Ty) (arg : Expr)
  | tryExpr (e : Expr)
  | failExpr (e : Expr)
  | catchExpr (e : Expr) (errVar : Nat) (handler : Expr)
  | coalesce (lhs rhs : Expr)
  | unwrapOpt (e : Expr)
  | pair (a b : Expr)
  deriving DecidableEq, Repr

/-- How `a ?? b` was elaborated (`formal/core-t.md §5.6`, `spec 5.5`):
    either `b : T` yielding `T`, or `b : ?T` yielding `?T`. -/
inductive CoalesceForm where
  | value
  | optional
  deriving DecidableEq, Repr

/-- Core-T-E explicitly typed elaborated expressions (`docs/formal-core.md §T.4`).
    Every coercion, `try` unwrap, `??` form, and literal type is written out. -/
inductive EExpr where
  | var (x : Nat) (t : Ty)
  | lit (k : LitClass) (val : Int) (t : Ty)
  | boolLit (b : Bool)
  | nullLit (inner : Ty)
  | coerce (c : Coerce) (fromTy toTy : Ty) (e : EExpr)
  | letIn (x : Nat) (t : Ty) (rhs : EExpr) (body : EExpr)
  | ifExpr (cond thn els : EExpr) (t : Ty)
  | call (f : Nat) (targs : List Ty) (arg : EExpr) (retTy : Ty)
  | unwrapErr (e : EExpr) (okTy errTy : Ty)
  | failExpr (e : EExpr) (okTy errTy : Ty)
  | catchExpr (e : EExpr) (errVar : Nat) (errTy : Ty) (handler : EExpr) (okTy : Ty)
  | coalesce (form : CoalesceForm) (lhs rhs : EExpr) (innerTy : Ty)
  | unwrapOpt (e : EExpr) (innerTy : Ty)
  | pair (a b : EExpr)
  deriving DecidableEq, Repr

namespace EExpr

/-- Substitute rigid type parameters throughout an elaborated Core-T-E term
    (used in Theorem T5: check-once substitution). -/
def subst (σ : Nat → Ty) : EExpr → EExpr
  | .var x t => .var x (t.subst σ)
  | .lit k v t => .lit k v (t.subst σ)
  | .boolLit b => .boolLit b
  | .nullLit inner => .nullLit (inner.subst σ)
  | .coerce c s t e => .coerce c (s.subst σ) (t.subst σ) (subst σ e)
  | .letIn x t rhs body => .letIn x (t.subst σ) (subst σ rhs) (subst σ body)
  | .ifExpr c th el t => .ifExpr (subst σ c) (subst σ th) (subst σ el) (t.subst σ)
  | .call f targs arg r => .call f (targs.map (Ty.subst σ)) (subst σ arg) (r.subst σ)
  | .unwrapErr e u err => .unwrapErr (subst σ e) (u.subst σ) (err.subst σ)
  | .failExpr e u err => .failExpr (subst σ e) (u.subst σ) (err.subst σ)
  | .catchExpr e ev et h ok => .catchExpr (subst σ e) ev (et.subst σ) (subst σ h) (ok.subst σ)
  | .coalesce form l r inner => .coalesce form (subst σ l) (subst σ r) (inner.subst σ)
  | .unwrapOpt e inner => .unwrapOpt (subst σ e) (inner.subst σ)
  | .pair a b => .pair (subst σ a) (subst σ b)

end EExpr

/-- Apply a list of type arguments `targs` as a substitution `0 ↦ targs[0], …`. -/
def argsSubst (targs : List Ty) : Nat → Ty :=
  fun i => targs.getD i (.param i)

end BunnyHopper.CoreT
