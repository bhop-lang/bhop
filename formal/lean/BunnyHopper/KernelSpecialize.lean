import BunnyHopper.CoreT.Types

/-! Chapter 12.2. First-order i32 helpers form a finite tree of resolved call
sites. A kernel literal has one read-only i32 capture. Specialized code keeps
call-by-value binding (including traps in an unused argument). -/
namespace BunnyHopper.KernelSpecialize

inductive Overflow where | checked | wrap deriving DecidableEq, Repr
inductive Helper where | kernel | poly deriving DecidableEq, Repr

def modeFor : Helper → Overflow → Overflow
  | .kernel, _ => .wrap
  | .poly, caller => caller

def add (mode : Overflow) (a b : Int32) : Option Int32 :=
  let n := a.toInt + b.toInt
  if mode == .checked && (n < -2147483648 || n > 2147483647) then none else some (a + b)

/-- Code has one result type, Core-T's i32. There is no instruction for an
ordinary call, allocation, or indirect call in the specialized fragment. -/
inductive Code : CoreT.Ty → Type where
  | arg : Code (.prim .i32)
  | capture : Code (.prim .i32)
  | lit (n : Int32) : Code (.prim .i32)
  | plus (mode : Overflow) (a b : Code (.prim .i32)) : Code (.prim .i32)
  | ifZero (c y n : Code (.prim .i32)) : Code (.prim .i32)
  | bindArg (actual body : Code (.prim .i32)) : Code (.prim .i32)

abbrev ICode := Code (.prim .i32)

def run (x cap : Int32) : ICode → Option Int32
  | .arg => some x
  | .capture => some cap
  | .lit n => some n
  | .plus m a b => do add m (← run x cap a) (← run x cap b)
  | .ifZero c y n => do if (← run x cap c) == 0 then run x cap y else run x cap n
  | .bindArg actual body => do run (← run x cap actual) cap body

inductive Expr where
  | arg | capture | lit (n : Int32)
  | plus (a b : Expr) | ifZero (c y n : Expr)
  | call (kind : Helper) (actual body : Expr)
  | apply (actual : Expr)
  | ordinaryCall | allocate

/-- The higher-order source evaluator receives the actual callback as a function. -/
def eval (cb : Int32 → Option Int32) (m : Overflow) (x cap : Int32) : Expr → Option Int32
  | .arg => some x
  | .capture => some cap
  | .lit n => some n
  | .plus a b => do add m (← eval cb m x cap a) (← eval cb m x cap b)
  | .ifZero c y n => do if (← eval cb m x cap c) == 0 then eval cb m x cap y else eval cb m x cap n
  | .call k a body => do eval cb (modeFor k m) (← eval cb m x cap a) cap body
  | .apply a => do cb (← eval cb m x cap a)
  | .ordinaryCall | .allocate => none

def specialize (cb : Option ICode) (m : Overflow) : Expr → Option ICode
  | .arg => some .arg
  | .capture => some .capture
  | .lit n => some (.lit n)
  | .plus a b => do return .plus m (← specialize cb m a) (← specialize cb m b)
  | .ifZero c y n => do return .ifZero (← specialize cb m c) (← specialize cb m y) (← specialize cb m n)
  | .call k a body => do return .bindArg (← specialize cb m a) (← specialize cb (modeFor k m) body)
  | .apply a => do return .bindArg (← specialize cb m a) (← cb)
  | .ordinaryCall | .allocate => none

/-- Syntactic admission checks both arms, even when one is unreachable. -/
def admitted (hasCallback : Bool) : Expr → Bool
  | .arg | .capture | .lit _ => true
  | .plus a b | .call _ a b => admitted hasCallback a && admitted hasCallback b
  | .ifZero c y n => admitted hasCallback c && admitted hasCallback y && admitted hasCallback n
  | .apply a => admitted hasCallback a && hasCallback
  | .ordinaryCall | .allocate => false

theorem specialization_domain (e : Expr) (cb : Option ICode) (m : Overflow) :
    (specialize cb m e).isSome = admitted cb.isSome e := by
  induction e generalizing m with
  | arg | capture | lit | ordinaryCall | allocate => rfl
  | plus a b ia ib =>
    rw [admitted, ← ia m, ← ib m]
    cases ha : specialize cb m a <;> cases hb : specialize cb m b <;> simp [specialize, ha, hb]
  | call k a b ia ib =>
    rw [admitted, ← ia m, ← ib (modeFor k m)]
    cases ha : specialize cb m a <;> cases hb : specialize cb (modeFor k m) b <;> simp [specialize, ha, hb]
  | ifZero c y n ic iy inn =>
    rw [admitted, ← ic m, ← iy m, ← inn m]
    cases hc : specialize cb m c <;> cases hy : specialize cb m y <;>
      cases hn : specialize cb m n <;> simp [specialize, hc, hy, hn]
  | apply a ia =>
    rw [admitted, ← ia m]
    cases cb with
    | none => cases ha : specialize none m a <;> simp [specialize, ha]
    | some body => cases ha : specialize (some body) m a <;> simp [specialize, ha]

theorem specialize_sound (e : Expr) (cb : Option ICode) (f : Int32 → Option Int32)
    (cap : Int32) (closure : ∀ body, cb = some body → ∀ v, run v cap body = f v)
    (m : Overflow) (x : Int32) (out : ICode) (ok : specialize cb m e = some out) :
    run x cap out = eval f m x cap e := by
  induction e generalizing m x out with
  | arg | capture | lit => simp [specialize] at ok; subst out; simp [run, eval]
  | ordinaryCall | allocate => simp [specialize] at ok
  | plus a b ia ib =>
    cases ha : specialize cb m a <;> cases hb : specialize cb m b <;>
      simp [specialize, *] at ok <;> subst out
    simp [run, eval, ia m x _ ha, ib m x _ hb]
  | ifZero c y n ic iy inn =>
    cases hc : specialize cb m c <;> cases hy : specialize cb m y <;>
      cases hn : specialize cb m n <;> simp [specialize, *] at ok <;> subst out
    simp [run, eval, ic m x _ hc, iy m x _ hy, inn m x _ hn]
  | call k a b ia ib =>
    cases ha : specialize cb m a <;> cases hb : specialize cb (modeFor k m) b <;>
      simp [specialize, *] at ok <;> subst out
    simp [run, eval, ia m x _ ha, fun v => ib (modeFor k m) v _ hb]
  | apply a ia =>
    cases cb with
    | none => cases ha : specialize none m a <;> simp [specialize, ha] at ok
    | some body =>
      cases ha : specialize (some body) m a <;> simp [specialize, ha] at ok
      subst out
      simp [run, eval, ia m x _ ha, closure body rfl]

/-- Compile a kernel-written callback separately, then specialize the caller.
The capture is supplied at run time, so one specialization works for every value. -/
theorem captured_call_sound (literal caller : Expr) (body out : ICode) (mode : Overflow)
    (hl : specialize none .wrap literal = some body)
    (hc : specialize (some body) mode caller = some out) (x cap : Int32) :
    run x cap out = eval (fun v => eval (fun _ => none) .wrap v cap literal) mode x cap caller := by
  apply specialize_sound _ _ _ _ _ _ _ _ hc
  intro b h v
  cases h
  exact specialize_sound _ none _ _ (by simp) _ _ _ hl

end BunnyHopper.KernelSpecialize
