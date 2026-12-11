import BunnyHopper.CoreO.Store

/-!
# Core-O: Static Ownership & Lexical-Lifetime Judgment

Models `docs/formal-core.md` Part II §3.2 and `spec/07-memory.md`:
- Flow-sensitive moves & copies (§7.1, §7.2)
- Call-scoped exclusivity / non-overlapping arguments (§7.3)
- Lexical scoped references (`&T`, `&mut T`), reborrows, scoped-returning
  `self`/`mut self` methods, `if let` scoped blocks, no reassignment of scoped
  bindings, no storing scoped values in heap `Box`, and strict lexical-block
  loan release (§7.10).
-/

namespace BunnyHopper.CoreO

/-- Static metadata for a declared local in `OEnv`. -/
structure SlotInfo where
  ty : OTy
  isMut : Bool
  depth : Nat
  init : Bool
  deriving DecidableEq, Repr

/-- Stack-ordered static environment (newest binding at the head). -/
abbrev OEnv := List (Nat × SlotInfo)

namespace OEnv

def lookup (Γ : OEnv) (x : Nat) : Option SlotInfo :=
  (Γ.find? (fun p => p.1 == x)).map Prod.snd

def fresh (Γ : OEnv) (x : Nat) : Bool :=
  (Γ.lookup x).isNone

def setMoved (Γ : OEnv) (x : Nat) : OEnv :=
  Γ.map (fun p => if p.1 == x then (p.1, { p.2 with init := false }) else p)

def setInit (Γ : OEnv) (x : Nat) : OEnv :=
  Γ.map (fun p => if p.1 == x then (p.1, { p.2 with init := true }) else p)

def popDepth (d : Nat) (Γ : OEnv) : OEnv :=
  match Γ with
  | [] => []
  | (x, info) :: rest =>
      if info.depth ≥ d then popDepth d rest else (x, info) :: rest

end OEnv

/-- Static rvalue judgment `Γ; Λ; d ⊢ r : t ⊣ Γ'; Λ'`.
    Evaluates moves (marking `x` moved in `Γ'`) and lexical borrows (pushing
    loans at depth `d` onto `Λ'`). -/
inductive RValOk : OEnv → LoanStack → Nat → RVal → OTy → OEnv → LoanStack → Prop where
  | intLit {Γ Λ d n} :
      RValOk Γ Λ d (.intLit n) .int Γ Λ
  | boolLit {Γ Λ d b} :
      RValOk Γ Λ d (.boolLit b) .bool Γ Λ
  | copyVar {Γ Λ d x info}
      (hlook : Γ.lookup x = some info)
      (hinit : info.init = true)
      (hplain : info.ty.isPlain = true)
      (hread : Λ.canRead x = true) :
      RValOk Γ Λ d (.copyVar x) info.ty Γ Λ
  | moveVar {Γ Λ d x info}
      (hlook : Γ.lookup x = some info)
      (hinit : info.init = true)
      (hnotScoped : info.ty.isScoped = false)
      (hwrite : Λ.canWrite x = true) :
      RValOk Γ Λ d (.moveVar x) info.ty (Γ.setMoved x) Λ
  | boxNew {Γ Λ d x info}
      (hlook : Γ.lookup x = some info)
      (hinit : info.init = true)
      (hplain : info.ty.isPlain = true)
      (hread : Λ.canRead x = true) :
      RValOk Γ Λ d (.boxNew x) (.box info.ty) Γ Λ
  | readDerefRef {Γ Λ d r info isMut inner}
      (hlook : Γ.lookup r = some info)
      (hinit : info.init = true)
      (hty : info.ty = .ref isMut inner)
      (hplain : inner.isPlain = true)
      (hread : Λ.canRead r = true) :
      RValOk Γ Λ d (.readDeref r) inner Γ Λ
  | readDerefBox {Γ Λ d r info inner}
      (hlook : Γ.lookup r = some info)
      (hinit : info.init = true)
      (hty : info.ty = .box inner)
      (hplain : inner.isPlain = true)
      (hread : Λ.canRead r = true) :
      RValOk Γ Λ d (.readDeref r) inner Γ Λ
  | borrowRead {Γ Λ d x info}
      (hlook : Γ.lookup x = some info)
      (hinit : info.init = true)
      (hnotScoped : info.ty.isScoped = false)
      (hread : Λ.canRead x = true) :
      RValOk Γ Λ d (.borrow false x) (.ref false info.ty) Γ
        ({ owner := x, isMut := false, depth := d } :: Λ)
  | borrowMut {Γ Λ d x info}
      (hlook : Γ.lookup x = some info)
      (hinit : info.init = true)
      (hmut : info.isMut = true)
      (hnotScoped : info.ty.isScoped = false)
      (hwrite : Λ.canWrite x = true) :
      RValOk Γ Λ d (.borrow true x) (.ref true info.ty) Γ
        ({ owner := x, isMut := true, depth := d } :: Λ)
  | reborrowRead {Γ Λ d r info refMut inner}
      (hlook : Γ.lookup r = some info)
      (hinit : info.init = true)
      (hty : info.ty = .ref refMut inner)
      (hread : Λ.canRead r = true) :
      RValOk Γ Λ d (.reborrow false r) (.ref false inner) Γ
        ({ owner := r, isMut := false, depth := d } :: Λ)
  | reborrowMut {Γ Λ d r info inner}
      (hlook : Γ.lookup r = some info)
      (hinit : info.init = true)
      (hty : info.ty = .ref true inner)
      (hwrite : Λ.canWrite r = true) :
      RValOk Γ Λ d (.reborrow true r) (.ref true inner) Γ
        ({ owner := r, isMut := true, depth := d } :: Λ)
  | callScopedRead {Γ Λ d recv info inner}
      (hlook : Γ.lookup recv = some info)
      (hinit : info.init = true)
      (hty : info.ty = .opt inner)
      (hnotScoped : inner.isScoped = false)
      (hread : Λ.canRead recv = true) :
      RValOk Γ Λ d (.callScoped false recv) (.opt (.ref false inner)) Γ
        ({ owner := recv, isMut := false, depth := d } :: Λ)
  | callScopedMut {Γ Λ d recv info inner}
      (hlook : Γ.lookup recv = some info)
      (hinit : info.init = true)
      (hmut : info.isMut = true)
      (hty : info.ty = .opt inner)
      (hnotScoped : inner.isScoped = false)
      (hwrite : Λ.canWrite recv = true) :
      RValOk Γ Λ d (.callScoped true recv) (.opt (.ref true inner)) Γ
        ({ owner := recv, isMut := true, depth := d } :: Λ)
  | noneOpt {Γ Λ d inner} :
      RValOk Γ Λ d (.noneOpt inner) (.opt inner) Γ Λ
  | someVar {Γ Λ d x info}
      (hlook : Γ.lookup x = some info)
      (hinit : info.init = true)
      (hplain : info.ty.isPlain = true)
      (hread : Λ.canRead x = true) :
      RValOk Γ Λ d (.someVar x) (.opt info.ty) Γ Λ

mutual

/-- Static statement judgment `Γ; Λ; d ⊢ s ⊣ Γ'; Λ'`. -/
inductive StmtOk : OEnv → LoanStack → Nat → Stmt → OEnv → LoanStack → Prop where
  | letBind {Γ Λ d x isMut t r Γ1 Λ1}
      (hfresh : Γ.fresh x = true)
      (hr : RValOk Γ Λ d r t Γ1 Λ1) :
      StmtOk Γ Λ d (.letBind x isMut t r)
        ((x, { ty := t, isMut, depth := d, init := true }) :: Γ1) Λ1
  | assign {Γ Λ d x info r Γ1 Λ1}
      (hlook : Γ.lookup x = some info)
      (hinit : info.init = true)
      (hmut : info.isMut = true)
      (hnotScoped : info.ty.isScoped = false) -- 7.10 rule 2: no reassignment of scoped bindings
      (hwrite : Λ.canWrite x = true)
      (hr : RValOk Γ Λ d r info.ty Γ1 Λ1)
      (hwrite1 : Λ1.canWrite x = true) :
      StmtOk Γ Λ d (.assign x r) (Γ1.setInit x) Λ1
  | writeDerefRef {Γ Λ d r info n}
      (hlook : Γ.lookup r = some info)
      (hinit : info.init = true)
      (hty : info.ty = .ref true .int)
      (hwrite : Λ.canWrite r = true) :
      StmtOk Γ Λ d (.writeDeref r n) Γ Λ
  | writeDerefBox {Γ Λ d r info n}
      (hlook : Γ.lookup r = some info)
      (hinit : info.init = true)
      (hmut : info.isMut = true)
      (hty : info.ty = .box .int)
      (hwrite : Λ.canWrite r = true) :
      StmtOk Γ Λ d (.writeDeref r n) Γ Λ
  | callExcl {Γ Λ d x1 m1 x2 m2 i1 i2}
      (hl1 : Γ.lookup x1 = some i1) (hi1 : i1.init = true)
      (hl2 : Γ.lookup x2 = some i2) (hi2 : i2.init = true)
      (hm1 : m1 = true → i1.isMut = true ∧ Λ.canWrite x1 = true)
      (hr1 : m1 = false → Λ.canRead x1 = true)
      (hm2 : m2 = true → i2.isMut = true ∧ Λ.canWrite x2 = true)
      (hr2 : m2 = false → Λ.canRead x2 = true)
      (hdisj : (m1 = true ∨ m2 = true) → x1 ≠ x2) : -- 7.3 non-overlapping arguments
      StmtOk Γ Λ d (.callExcl x1 m1 x2 m2) Γ Λ
  | block {Γ Λ d body Γ' Λ'}
      (hb : BlockOk Γ Λ (d + 1) body Γ' Λ') :
      StmtOk Γ Λ d (.block body) (Γ'.popDepth (d + 1)) (Λ'.popAt (d + 1))
  | ifLetScoped {Γ Λ d v isMut recv info inner body Γ' Λ'}
      (hfresh : OEnv.fresh Γ v = true)
      (hlook : OEnv.lookup Γ recv = some info)
      (hinit : info.init = true)
      (hty : info.ty = .opt inner)
      (hnotScoped : inner.isScoped = false)
      (haccess : if isMut then info.isMut = true ∧ LoanStack.canWrite Λ recv = true
                 else LoanStack.canRead Λ recv = true)
      (hb : BlockOk
              ((v, { ty := .ref isMut inner, isMut := false, depth := d + 1, init := true }) :: Γ)
              ({ owner := recv, isMut, depth := d + 1 } :: Λ)
              (d + 1) body Γ' Λ') :
      StmtOk Γ Λ d (.ifLetScoped v isMut recv body)
        (OEnv.popDepth (d + 1) Γ') (LoanStack.popAt (d + 1) Λ')

/-- Static block (statement list) judgment `Γ; Λ; d ⊢ body ⊣ Γ'; Λ'`. -/
inductive BlockOk : OEnv → LoanStack → Nat → List Stmt → OEnv → LoanStack → Prop where
  | nil {Γ Λ d} :
      BlockOk Γ Λ d [] Γ Λ
  | cons {Γ Λ d s ss Γ1 Λ1 Γ2 Λ2}
      (hs : StmtOk Γ Λ d s Γ1 Λ1)
      (hss : BlockOk Γ1 Λ1 d ss Γ2 Λ2) :
      BlockOk Γ Λ d (s :: ss) Γ2 Λ2

end

end BunnyHopper.CoreO
