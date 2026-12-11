/-!
# Core-O: Syntax, Ownership Types, and Scoped Kinds

Models `docs/formal-core.md` Part II (Revision 3) and `spec/07-memory.md`
(§7.1–7.3, §7.8, §7.10):
- `Plain`, `Owned` (`Box`), and `Scoped` (`&T`, `&mut T`, scoped composites)
- Flow-sensitive moves, reverse-declaration-order drops, call exclusivity,
  lexical scoped references, reborrowing, scoped-returning `self`/`mut self`
  methods, and `if let` scoped blocks.
-/

namespace BunnyHopper.CoreO

/-- Core-O types (`docs/formal-core.md` Part II §3.1). -/
inductive OTy where
  | int
  | bool
  | box (inner : OTy)
  | opt (inner : OTy)
  | pair (a b : OTy)
  | ref (isMut : Bool) (inner : OTy)
  deriving DecidableEq, Repr

namespace OTy

/-- Transitive scoped kind (`spec/07-memory.md 7.10` rule 3):
    any type containing `&T` or `&mut T` is scoped. -/
def isScoped : OTy → Bool
  | .int | .bool => false
  | .box _ => false -- boxes can only hold storable (non-scoped) types
  | .opt t => t.isScoped
  | .pair a b => a.isScoped || b.isScoped
  | .ref _ _ => true

/-- Storable types may live in heap (`Box`) and be reassigned (`spec 7.10`). -/
def isStorable (t : OTy) : Bool := !t.isScoped

/-- Plain types are implicitly copyable (`spec 3.1, 7.1`). -/
def isPlain : OTy → Bool
  | .int | .bool => true
  | .box _ => false
  | .opt t => t.isPlain
  | .pair a b => a.isPlain && b.isPlain
  | .ref _ _ => false

theorem plain_not_scoped {t : OTy} (h : t.isPlain = true) : t.isScoped = false := by
  induction t with
  | int => rfl
  | bool => rfl
  | box _ => simp [isPlain] at h
  | opt u ih => exact ih h
  | pair a b iha ihb =>
      simp [isPlain] at h
      simp [isScoped, iha h.1, ihb h.2]
  | ref _ _ => simp [isPlain] at h

end OTy

/-- Core-O rvalues (ANF right-hand sides, `docs/formal-core.md` Part II §3.1). -/
inductive RVal where
  | intLit (n : Int)
  | boolLit (b : Bool)
  | copyVar (x : Nat)
  | moveVar (x : Nat)
  | boxNew (v : Nat)                     -- move local `v` into a fresh heap `Box`
  | readDeref (r : Nat)                  -- copy plain value through `&T`/`&mut T`/`Box[T]`
  | borrow (isMut : Bool) (x : Nat)      -- `&x` or `&mut x`
  | reborrow (isMut : Bool) (r : Nat)    -- `&*r` or `&mut *r`
  | callScoped (isMut : Bool) (recv : Nat) -- `recv.get_ref()` / `recv.get_mut()` returning `?&T`/`?&mut T`
  | noneOpt (inner : OTy)
  | someVar (x : Nat)
  deriving DecidableEq, Repr

/-- Core-O statements (`docs/formal-core.md` Part II §3.1). -/
inductive Stmt where
  | letBind (x : Nat) (isMut : Bool) (t : OTy) (r : RVal)
  | assign (x : Nat) (r : RVal)
  | writeDeref (r : Nat) (n : Int)       -- `*r = n` through `&mut int` or `mut Box[int]`
  | callExcl (x1 : Nat) (m1 : Bool) (x2 : Nat) (m2 : Bool) -- 7.3 call exclusivity check
  | block (body : List Stmt)             -- nested lexical block with reverse-order drop
  | ifLetScoped (v : Nat) (isMut : Bool) (recv : Nat) (body : List Stmt)
  deriving Repr

end BunnyHopper.CoreO
