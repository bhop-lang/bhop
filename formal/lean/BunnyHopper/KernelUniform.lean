import Std

/-!
# Kernel Workgroup & Subgroup Uniformity (Spec §12.5)

Formalizes BunnyHopper's kernel uniformity analysis (`kir_check_uniformity` in
`bootstrap/src/kir.c`) against a multi-lane concrete semantics:

- **Taint lattice (`Taint`):** Tracks workgroup-variation (`wgVary`) and
  subgroup-variation (`sgVary`) separately, with the invariant `sgVary → wgVary`
  (anything that varies across lanes in a subgroup also varies across a workgroup).
- **Slice descriptor vs. element contents (`Env`):** Models `sliceDesc`
  separately from `sliceElems`, matching `cur[base]` vs. `cur[L + base]` in
  `kir.c`, so disjoint lane writes (`out[64 + local_idx] = ...`) taint
  `sliceElems` without tainting `sliceDesc`.
- **Subgroup broadcast (`bcast val srcLane`):** Propagates the lane-dependence
  of `srcLane` (`sgVary`), matching the fix to `KG_SUBGROUP_BROADCAST`.
- **Soundness Theorems:**
  - `checkExpr_sg_sound`: A subgroup-uniform expression evaluates identically on
    any two participating lanes in the same subgroup.
  - `checkExpr_wg_sound`: A workgroup-uniform expression evaluates identically on
    any two participating lanes in the same workgroup.
  - `checkStmt_trace_sound`: relative to the selected group, accepted
    statements preserve agreement and produce identical labeled collective traces.
    This fragment has total expressions, structured conditionals, no early exits
    and event-only tile stores. Memory publication and progress are outside it.
-/

namespace BunnyHopper.KernelUniform

/-- Abstract uniformity taint for a value or control-flow context. -/
structure Taint where
  wgVary : Bool
  sgVary : Bool
  deriving Repr, DecidableEq

namespace Taint

def uniform : Taint := ⟨false, false⟩
def wgOnly  : Taint := ⟨true, false⟩   -- e.g. `subgroup.index()`
def lane    : Taint := ⟨true, true⟩    -- e.g. `subgroup.lane()`, `workgroup.local_index()`

def join (a b : Taint) : Taint :=
  ⟨a.wgVary || b.wgVary, a.sgVary || b.sgVary⟩

def bcastOf (srcLane : Taint) : Taint :=
  ⟨true, srcLane.sgVary⟩

theorem join_sg_false {a b : Taint} (h : (join a b).sgVary = false) :
    a.sgVary = false ∧ b.sgVary = false := by
  unfold join at h
  cases ha : a.sgVary <;> cases hb : b.sgVary <;> simp_all

theorem join_wg_false {a b : Taint} (h : (join a b).wgVary = false) :
    a.wgVary = false ∧ b.wgVary = false := by
  unfold join at h
  cases ha : a.wgVary <;> cases hb : b.wgVary <;> simp_all

end Taint

/-- Core-K expressions for kernel uniformity verification. -/
inductive KExpr where
  | constInt  (n : Int)
  | wgId                       -- `workgroup.id_x()` (workgroup- & subgroup-uniform)
  | sgIdx                      -- `subgroup.index()` (subgroup-uniform, workgroup-varying)
  | sgLane                     -- `subgroup.lane()` (lane-varying)
  | localIdx                   -- `workgroup.local_index()` (lane-varying)
  | var       (x : Nat)        -- scalar local variable
  | sliceRead (idx : KExpr)    -- `out[idx]` (depends on `idx` + `sliceElems`)
  | bcast     (site : Nat) (val : KExpr) (srcLane : KExpr)  -- `subgroup.broadcast(val, srcLane)`
  | add       (a b : KExpr)
  | eq        (a b : KExpr)
  deriving Repr, DecidableEq

/-- Core-K statements for kernel uniformity verification. -/
inductive KStmt where
  | assign        (x : Nat) (e : KExpr)          -- `x = e`
  | sliceWrite    (idx : KExpr) (e : KExpr)      -- `out[idx] = e`
  | ifStmt        (cond : KExpr) (thn els : List KStmt)
  | wgBarrier (site : Nat)                                    -- `workgroup.barrier()`
  | tileFillStore (site : Nat) (val : KExpr) (off : KExpr)    -- `tile.fill(val).store(out, off, 8)`
  deriving Repr

/-- Abstract taint environment for a kernel body. -/
structure TaintEnv where
  vars       : Nat → Taint
  sliceDesc  : Taint
  sliceElems : Taint

def TaintEnv.init : TaintEnv :=
  { vars := fun _ => Taint.uniform
    sliceDesc := Taint.uniform
    sliceElems := Taint.uniform }

def TaintEnv.setVar (env : TaintEnv) (x : Nat) (t : Taint) : TaintEnv :=
  { env with vars := fun y => if y == x then t else env.vars y }

def TaintEnv.taintElems (env : TaintEnv) (t : Taint) : TaintEnv :=
  { env with sliceElems := Taint.join env.sliceElems t }

def TaintEnv.join (a b : TaintEnv) : TaintEnv :=
  { vars := fun x => Taint.join (a.vars x) (b.vars x)
    sliceDesc := Taint.join a.sliceDesc b.sliceDesc
    sliceElems := Taint.join a.sliceElems b.sliceElems }

/-- Executable expression taint transfer function. -/
def checkExpr (env : TaintEnv) : KExpr → Taint
  | .constInt _      => Taint.uniform
  | .wgId            => Taint.uniform
  | .sgIdx           => Taint.wgOnly
  | .sgLane          => Taint.lane
  | .localIdx        => Taint.lane
  | .var x           => env.vars x
  | .sliceRead idx   => Taint.join (checkExpr env idx) (Taint.join env.sliceDesc env.sliceElems)
  | .bcast _ _ srcLane => Taint.bcastOf (checkExpr env srcLane)
  | .add a b         => Taint.join (checkExpr env a) (checkExpr env b)
  | .eq a b          => Taint.join (checkExpr env a) (checkExpr env b)

/-! Executable statement/program uniformity checker (mirrors `kir_check_uniformity`). -/
mutual
def checkStmt (pc : Taint) (env : TaintEnv) : KStmt → Option TaintEnv
  | .assign x e =>
      some (env.setVar x (Taint.join pc (checkExpr env e)))
  | .sliceWrite idx e =>
      let t := Taint.join pc (Taint.join env.sliceDesc (Taint.join (checkExpr env idx) (checkExpr env e)))
      some (env.taintElems t)
  | .ifStmt cond thn els => do
      let pc' := Taint.join pc (checkExpr env cond)
      let e1 ← checkStmts pc' env thn
      let e2 ← checkStmts pc' env els
      some (TaintEnv.join e1 e2)
  | .wgBarrier _ =>
      if pc.wgVary then none else some env
  | .tileFillStore _ val off =>
      let tv := checkExpr env val
      let toff := checkExpr env off
      if pc.sgVary || tv.sgVary || toff.sgVary || env.sliceDesc.sgVary then
        none
      else
        some env

def checkStmts (pc : Taint) (env : TaintEnv) : List KStmt → Option TaintEnv
  | [] => some env
  | s :: rest => do
      let env' ← checkStmt pc env s
      checkStmts pc env' rest
end

def checkProg (stmts : List KStmt) : Bool :=
  (checkStmts Taint.uniform TaintEnv.init stmts).isSome

/-! ### Multi-lane concrete semantics & soundness proofs -/

/-- Coordinates of one executing GPU lane. -/
structure Lane where
  wgId     : Int
  sgIdx    : Int
  sgLane   : Int
  localIdx : Int

def sameSubgroup (l₁ l₂ : Lane) : Prop :=
  l₁.wgId = l₂.wgId ∧ l₁.sgIdx = l₂.sgIdx

def sameWorkgroup (l₁ l₂ : Lane) : Prop :=
  l₁.wgId = l₂.wgId

/-- At each broadcast site the environment supplies the first active lane's
payload and a lookup of active source lanes' payloads. The snapshot abstracts
peer evaluation of the payload expression. -/
structure BroadcastSnapshot where
  payload : Nat → Int
  active : Nat → Bool
  first : Nat
  first_active : active first = true
  first_le : ∀ i, active i = true → first ≤ i

/-- Concrete per-lane execution state. `bcastOracle` models the subgroup shuffle
snapshot at a given `(site, wgId, sgIdx)` — deterministic for the same subgroup
and same `srcLane`. -/
structure LaneState where
  vars        : Nat → Int
  sliceDesc   : Int
  sliceElems  : Int → Int
  bcastOracle : Nat → Int → Int → BroadcastSnapshot

def evalExpr (l : Lane) (σ : LaneState) : KExpr → Int
  | .constInt n      => n
  | .wgId            => l.wgId
  | .sgIdx           => l.sgIdx
  | .sgLane          => l.sgLane
  | .localIdx        => l.localIdx
  | .var x           => σ.vars x
  | .sliceRead idx   => σ.sliceElems (σ.sliceDesc + evalExpr l σ idx)
  | .bcast site _ srcLane =>
      -- Each loop-free call site has its own payload snapshot. A missing lane
      -- selects the first active lane's value.
      let snapshot := σ.bcastOracle site l.wgId l.sgIdx
      let src := evalExpr l σ srcLane
      let i := if 0 ≤ src && snapshot.active src.toNat then src.toNat else snapshot.first
      snapshot.payload i
  | .add a b         => evalExpr l σ a + evalExpr l σ b
  | .eq a b          => if evalExpr l σ a == evalExpr l σ b then 1 else 0

/-- Two lanes' states agree on all subgroup-uniform locations according to `env`. -/
def SgAgree (env : TaintEnv) (σ₁ σ₂ : LaneState) : Prop :=
  (∀ x, (env.vars x).sgVary = false → σ₁.vars x = σ₂.vars x) ∧
  (env.sliceDesc.sgVary = false → σ₁.sliceDesc = σ₂.sliceDesc) ∧
  (env.sliceElems.sgVary = false → ∀ i, σ₁.sliceElems i = σ₂.sliceElems i) ∧
  (σ₁.bcastOracle = σ₂.bcastOracle)

/-- Two lanes' states agree on all workgroup-uniform locations according to `env`. -/
def WgAgree (env : TaintEnv) (σ₁ σ₂ : LaneState) : Prop :=
  (∀ x, (env.vars x).wgVary = false → σ₁.vars x = σ₂.vars x) ∧
  (env.sliceDesc.wgVary = false → σ₁.sliceDesc = σ₂.sliceDesc) ∧
  (env.sliceElems.wgVary = false → ∀ i, σ₁.sliceElems i = σ₂.sliceElems i)

theorem checkExpr_sg_sound {env : TaintEnv} {l₁ l₂ : Lane} {σ₁ σ₂ : LaneState} {e : KExpr}
    (hsg : sameSubgroup l₁ l₂)
    (hag : SgAgree env σ₁ σ₂)
    (hu : (checkExpr env e).sgVary = false) :
    evalExpr l₁ σ₁ e = evalExpr l₂ σ₂ e := by
  induction e with
  | constInt n => rfl
  | wgId => exact hsg.1
  | sgIdx => exact hsg.2
  | sgLane => simp [checkExpr, Taint.lane] at hu
  | localIdx => simp [checkExpr, Taint.lane] at hu
  | var x => exact hag.1 x hu
  | sliceRead idx ih =>
      simp only [checkExpr] at hu
      have ⟨hidx, hrest⟩ := Taint.join_sg_false hu
      have ⟨hdesc, helem⟩ := Taint.join_sg_false hrest
      simp only [evalExpr]
      rw [hag.2.1 hdesc, ih hidx, hag.2.2.1 helem]
  | bcast site val srcLane _ ihSrc =>
      simp only [checkExpr, Taint.bcastOf] at hu
      simp only [evalExpr]
      rw [hag.2.2.2, hsg.1, hsg.2, ihSrc hu]
  | add a b iha ihb =>
      simp only [checkExpr] at hu
      have ⟨ha, hb⟩ := Taint.join_sg_false hu
      simp only [evalExpr, iha ha, ihb hb]
  | eq a b iha ihb =>
      simp only [checkExpr] at hu
      have ⟨ha, hb⟩ := Taint.join_sg_false hu
      simp only [evalExpr, iha ha, ihb hb]

theorem checkExpr_wg_sound {env : TaintEnv} {l₁ l₂ : Lane} {σ₁ σ₂ : LaneState} {e : KExpr}
    (hwg : sameWorkgroup l₁ l₂)
    (hag : WgAgree env σ₁ σ₂)
    (hu : (checkExpr env e).wgVary = false) :
    evalExpr l₁ σ₁ e = evalExpr l₂ σ₂ e := by
  induction e with
  | constInt n => rfl
  | wgId => exact hwg
  | sgIdx => simp [checkExpr, Taint.wgOnly] at hu
  | sgLane => simp [checkExpr, Taint.lane] at hu
  | localIdx => simp [checkExpr, Taint.lane] at hu
  | var x => exact hag.1 x hu
  | sliceRead idx ih =>
      simp only [checkExpr] at hu
      have ⟨hidx, hrest⟩ := Taint.join_wg_false hu
      have ⟨hdesc, helem⟩ := Taint.join_wg_false hrest
      simp only [evalExpr]
      rw [hag.2.1 hdesc, ih hidx, hag.2.2 helem]
  | bcast _ _ _ _ _ => simp [checkExpr, Taint.bcastOf] at hu
  | add a b iha ihb =>
      simp only [checkExpr] at hu
      have ⟨ha, hb⟩ := Taint.join_wg_false hu
      simp only [evalExpr, iha ha, ihb hb]
  | eq a b iha ihb =>
      simp only [checkExpr] at hu
      have ⟨ha, hb⟩ := Taint.join_wg_false hu
      simp only [evalExpr, iha ha, ihb hb]

/-- Single-lane operational execution of statements, recording a trace of
executed synchronization / tile events for lockstep verification. -/
inductive KEvent where
  | wgBarrier (site : Nat)
  | tileFillStore (site : Nat) (val off desc : Int)
  deriving Repr, DecidableEq

def execStmt (l : Lane) (σ : LaneState) : KStmt → LaneState × List KEvent
  | .assign x e =>
      let v := evalExpr l σ e
      ({ σ with vars := fun y => if y == x then v else σ.vars y }, [])
  | .sliceWrite idx e =>
      let i := σ.sliceDesc + evalExpr l σ idx
      let v := evalExpr l σ e
      ({ σ with sliceElems := fun j => if j == i then v else σ.sliceElems j }, [])
  | .ifStmt cond thn els =>
      if evalExpr l σ cond != 0 then execStmts l σ thn else execStmts l σ els
  | .wgBarrier site =>
      (σ, [.wgBarrier site])
  | .tileFillStore site val off =>
      (σ, [.tileFillStore site (evalExpr l σ val) (evalExpr l σ off) σ.sliceDesc])
where
  execStmts (l : Lane) (σ : LaneState) : List KStmt → LaneState × List KEvent
    | [] => (σ, [])
    | s :: rest =>
        let (σ1, ev1) := execStmt l σ s
        let (σ2, ev2) := execStmts l σ1 rest
        (σ2, ev1 ++ ev2)

inductive Group where
  | subgroup | workgroup

def Taint.varies (t : Taint) : Group → Bool
  | .subgroup => t.sgVary
  | .workgroup => t.wgVary

@[simp] theorem varies_join (a b : Taint) (g : Group) :
    (a.join b).varies g = (a.varies g || b.varies g) := by cases g <;> rfl

theorem join_false {a b : Taint} {g : Group} (h : (a.join b).varies g = false) :
    a.varies g = false ∧ b.varies g = false := by simpa using h

def events (g : Group) (evs : List KEvent) : List KEvent :=
  evs.filter fun e => match g, e with
    | .subgroup, .tileFillStore .. | .workgroup, .wgBarrier .. => true
    | _, _ => false

def SameGroup (g : Group) := match g with
  | .subgroup => sameSubgroup
  | .workgroup => sameWorkgroup

def Agree (g : Group) (env : TaintEnv) (a b : LaneState) : Prop :=
  (∀ x, (env.vars x).varies g = false → a.vars x = b.vars x) ∧
  (env.sliceDesc.varies g = false → a.sliceDesc = b.sliceDesc) ∧
  (env.sliceElems.varies g = false → ∀ i, a.sliceElems i = b.sliceElems i) ∧
  a.bcastOracle = b.bcastOracle

theorem expr_sound {g env a b x y e} (hl : SameGroup g x y) (ha : Agree g env a b)
    (hu : (checkExpr env e).varies g = false) : evalExpr x a e = evalExpr y b e := by
  cases g with
  | subgroup => exact checkExpr_sg_sound hl ha hu
  | workgroup => exact checkExpr_wg_sound hl ⟨ha.1, ha.2.1, ha.2.2.1⟩ hu

variable {g : Group}

/-- Helper: `SgAgree` is monotonic under `TaintEnv.join`. -/
theorem agree_join_left {e1 e2 : TaintEnv} {σ₁ σ₂ : LaneState}
    (h : Agree g e1 σ₁ σ₂) : Agree g (TaintEnv.join e1 e2) σ₁ σ₂ := by
  refine ⟨?_, ?_, ?_, h.2.2.2⟩
  · intro x hx; exact h.1 x (join_false hx).1
  · intro hd; exact h.2.1 (join_false hd).1
  · intro he i; exact h.2.2.1 (join_false he).1 i

theorem agree_join_right {e1 e2 : TaintEnv} {σ₁ σ₂ : LaneState}
    (h : Agree g e2 σ₁ σ₂) : Agree g (TaintEnv.join e1 e2) σ₁ σ₂ := by
  refine ⟨?_, ?_, ?_, h.2.2.2⟩
  · intro x hx; exact h.1 x (join_false hx).2
  · intro hd; exact h.2.1 (join_false hd).2
  · intro he i; exact h.2.2.1 (join_false he).2 i

/-- Divergent-branch frame lemma: when `pc.varies g = true`, any accepted statement
emits no observed collective events and preserves agreement on all variables that remain
uniform at the selected scope after `checkStmt`. -/
theorem checkStmt_div_no_event {pc : Taint} {env env' : TaintEnv} {l : Lane} {σ : LaneState} {s : KStmt}
    (hpc : pc.varies g = true)
    (hok : checkStmt pc env s = some env') :
    events g (execStmt l σ s).2 = [] ∧
    (∀ x, (env'.vars x).varies g = false → (execStmt l σ s).1.vars x = σ.vars x) ∧
    (env'.sliceDesc.varies g = false → (execStmt l σ s).1.sliceDesc = σ.sliceDesc) ∧
    (env'.sliceElems.varies g = false → ∀ i, (execStmt l σ s).1.sliceElems i = σ.sliceElems i) ∧
    ((execStmt l σ s).1.bcastOracle = σ.bcastOracle) := by
  match s with
  | .assign x e =>
      simp only [checkStmt, Option.some.injEq] at hok
      subst hok
      refine ⟨rfl, ?_, fun _ => rfl, fun _ _ => rfl, rfl⟩
      intro y hy
      simp only [TaintEnv.setVar, execStmt] at hy ⊢
      by_cases hxy : y == x
      · simp [hxy, hpc] at hy
      · simp [hxy]
  | .sliceWrite idx e =>
      simp only [checkStmt, Option.some.injEq] at hok
      subst hok
      refine ⟨rfl, fun _ _ => rfl, fun _ => rfl, ?_, rfl⟩
      intro he
      simp [TaintEnv.taintElems, hpc] at he
  | .wgBarrier site =>
      cases g <;> simp_all [checkStmt, Taint.varies, execStmt, events]
  | .tileFillStore site val off =>
      cases g <;> simp_all [checkStmt, Taint.varies, execStmt, events]
  | .ifStmt cond thn els =>
      simp only [checkStmt, Bind.bind, Option.bind] at hok
      split at hok
      · contradiction
      · rename_i e1 h1
        dsimp only at hok
        split at hok
        · contradiction
        · rename_i e2 h2
          simp only [Option.some.injEq] at hok
          subst hok
          have hpc' : (Taint.join pc (checkExpr env cond)).varies g = true := by
            simp [hpc]
          have ih1 := checkStmts_div_no_event hpc' h1 (l := l) (σ := σ)
          have ih2 := checkStmts_div_no_event hpc' h2 (l := l) (σ := σ)
          simp only [execStmt]
          split
          · refine ⟨ih1.1, ?_, ?_, ?_, ih1.2.2.2.2⟩
            · intro x hx; exact ih1.2.1 x (join_false hx).1
            · intro hd; exact ih1.2.2.1 (join_false hd).1
            · intro he i; exact ih1.2.2.2.1 (join_false he).1 i
          · refine ⟨ih2.1, ?_, ?_, ?_, ih2.2.2.2.2⟩
            · intro x hx; exact ih2.2.1 x (join_false hx).2
            · intro hd; exact ih2.2.2.1 (join_false hd).2
            · intro he i; exact ih2.2.2.2.1 (join_false he).2 i
where
  checkStmts_div_no_event {pc : Taint} {env env' : TaintEnv} {l : Lane} {σ : LaneState} {ss : List KStmt}
      (hpc : pc.varies g = true)
      (hok : checkStmts pc env ss = some env') :
      events g (execStmt.execStmts l σ ss).2 = [] ∧
      (∀ x, (env'.vars x).varies g = false → (execStmt.execStmts l σ ss).1.vars x = σ.vars x) ∧
      (env'.sliceDesc.varies g = false → (execStmt.execStmts l σ ss).1.sliceDesc = σ.sliceDesc) ∧
      (env'.sliceElems.varies g = false → ∀ i, (execStmt.execStmts l σ ss).1.sliceElems i = σ.sliceElems i) ∧
      ((execStmt.execStmts l σ ss).1.bcastOracle = σ.bcastOracle) := by
    match ss with
    | [] =>
        simp only [checkStmts, Option.some.injEq] at hok
        subst hok
        exact ⟨rfl, fun _ _ => rfl, fun _ => rfl, fun _ _ => rfl, rfl⟩
    | s :: rest =>
        simp only [checkStmts, Bind.bind, Option.bind] at hok
        split at hok
        · contradiction
        · rename_i em hm
          have h1 := checkStmt_div_no_event hpc hm (l := l) (σ := σ)
          have h2 := checkStmts_div_no_event hpc hok (l := l) (σ := (execStmt l σ s).1)
          have hmono := checkStmts_div_mono hpc hok
          simp only [execStmt.execStmts, events, List.filter_append]
          refine ⟨?_, ?_, ?_, ?_, ?_⟩
          · simp only [events] at h1 h2; rw [h1.1, h2.1]; rfl
          · intro x hx
            rw [h2.2.1 x hx, h1.2.1 x (hmono.1 x hx)]
          · intro hd
            rw [h2.2.2.1 hd, h1.2.2.1 (hmono.2.1 hd)]
          · intro he i
            rw [h2.2.2.2.1 he i, h1.2.2.2.1 (hmono.2.2 he) i]
          · rw [h2.2.2.2.2, h1.2.2.2.2]
  checkStmt_div_mono {pc : Taint} {env env' : TaintEnv} {s : KStmt}
      (hpc : pc.varies g = true)
      (hok : checkStmt pc env s = some env') :
      (∀ x, (env'.vars x).varies g = false → (env.vars x).varies g = false) ∧
      (env'.sliceDesc.varies g = false → env.sliceDesc.varies g = false) ∧
      (env'.sliceElems.varies g = false → env.sliceElems.varies g = false) := by
    match s with
    | .assign x e =>
        simp only [checkStmt, Option.some.injEq] at hok; subst hok
        refine ⟨?_, id, id⟩
        intro y hy
        simp only [TaintEnv.setVar] at hy
        by_cases hxy : y == x
        · simp [hxy, hpc] at hy
        · simp [hxy] at hy; exact hy
    | .sliceWrite _ _ =>
        simp only [checkStmt, Option.some.injEq] at hok; subst hok
        exact ⟨fun _ h => h, id, fun h => (join_false h).1⟩
    | .wgBarrier site =>
        simp only [checkStmt] at hok
        split at hok <;> simp_all
    | .tileFillStore site val off =>
        simp only [checkStmt] at hok
        split at hok <;> simp_all
    | .ifStmt cond thn els =>
        simp only [checkStmt, Bind.bind, Option.bind] at hok
        split at hok <;> try contradiction
        rename_i e1 h1
        dsimp only at hok
        split at hok <;> try contradiction
        rename_i e2 h2
        simp only [Option.some.injEq] at hok; subst hok
        have hpc' : (Taint.join pc (checkExpr env cond)).varies g = true := by
          simp [hpc]
        have m1 := checkStmts_div_mono hpc' h1
        exact ⟨fun x hx => m1.1 x (join_false hx).1,
               fun hd => m1.2.1 (join_false hd).1,
               fun he => m1.2.2 (join_false he).1⟩
  checkStmts_div_mono {pc : Taint} {env env' : TaintEnv} {ss : List KStmt}
      (hpc : pc.varies g = true)
      (hok : checkStmts pc env ss = some env') :
      (∀ x, (env'.vars x).varies g = false → (env.vars x).varies g = false) ∧
      (env'.sliceDesc.varies g = false → env.sliceDesc.varies g = false) ∧
      (env'.sliceElems.varies g = false → env.sliceElems.varies g = false) := by
    match ss with
    | [] =>
        simp only [checkStmts, Option.some.injEq] at hok; subst hok
        exact ⟨fun _ h => h, id, id⟩
    | s :: rest =>
        simp only [checkStmts, Bind.bind, Option.bind] at hok
        split at hok <;> try contradiction
        rename_i em hm
        have m1 := checkStmt_div_mono hpc hm
        have m2 := checkStmts_div_mono hpc hok
        exact ⟨fun x hx => m1.1 x (m2.1 x hx),
               fun hd => m1.2.1 (m2.2.1 hd),
               fun he => m1.2.2 (m2.2.2 he)⟩

/-- Accepted structured statements preserve agreement and have equal collective
site traces at the selected scope. Subgroup traces also record tile operands. -/
theorem checkStmt_trace_sound {pc : Taint} {env env' : TaintEnv} {l₁ l₂ : Lane}
    {σ₁ σ₂ : LaneState} {s : KStmt}
    (hgroup : SameGroup g l₁ l₂)
    (hag : Agree g env σ₁ σ₂)
    (hok : checkStmt pc env s = some env') :
    events g (execStmt l₁ σ₁ s).2 = events g (execStmt l₂ σ₂ s).2 ∧
    Agree g env' (execStmt l₁ σ₁ s).1 (execStmt l₂ σ₂ s).1 := by
  by_cases hpc : pc.varies g = true
  · have h1 := checkStmt_div_no_event hpc hok (l := l₁) (σ := σ₁)
    have h2 := checkStmt_div_no_event hpc hok (l := l₂) (σ := σ₂)
    have hm := checkStmt_div_no_event.checkStmt_div_mono hpc hok
    refine ⟨by rw [h1.1, h2.1], ?_, ?_, ?_, by rw [h1.2.2.2.2, h2.2.2.2.2, hag.2.2.2]⟩
    · intro x hx; rw [h1.2.1 x hx, h2.2.1 x hx, hag.1 x (hm.1 x hx)]
    · intro hd; rw [h1.2.2.1 hd, h2.2.2.1 hd, hag.2.1 (hm.2.1 hd)]
    · intro he i; rw [h1.2.2.2.1 he i, h2.2.2.2.1 he i, hag.2.2.1 (hm.2.2 he) i]
  · have hpcf : pc.varies g = false := by cases h : pc.varies g <;> simp_all
    match s with
    | .assign x e =>
        simp only [checkStmt, Option.some.injEq] at hok; subst hok
        refine ⟨rfl, ?_, hag.2.1, hag.2.2.1, hag.2.2.2⟩
        intro y hy
        simp only [TaintEnv.setVar, execStmt] at hy ⊢
        by_cases hxy : y == x
        · simp only [hxy, ↓reduceIte] at hy ⊢
          have he := (join_false hy).2
          exact expr_sound hgroup hag he
        · simp only [hxy, Bool.false_eq_true, ↓reduceIte] at hy ⊢
          exact hag.1 y hy
    | .sliceWrite idx e =>
        simp only [checkStmt, Option.some.injEq] at hok; subst hok
        refine ⟨rfl, hag.1, hag.2.1, ?_, hag.2.2.2⟩
        intro he i
        simp only [TaintEnv.taintElems] at he
        have ⟨he0, ht⟩ := join_false he
        have ⟨_, hdesc_rest⟩ := join_false ht
        have ⟨hdesc, hidx_e⟩ := join_false hdesc_rest
        have ⟨hidx, hval⟩ := join_false hidx_e
        simp only [execStmt]
        rw [hag.2.1 hdesc, expr_sound hgroup hag hidx, expr_sound hgroup hag hval, hag.2.2.1 he0 i]
    | .wgBarrier site =>
        simp only [checkStmt] at hok
        split at hok <;> try contradiction
        simp only [Option.some.injEq] at hok; subst hok
        exact ⟨rfl, hag⟩
    | .tileFillStore site val off =>
        simp only [checkStmt] at hok
        split at hok <;> try contradiction
        rename_i hcond
        simp only [Option.some.injEq] at hok; subst hok
        refine ⟨?_, hag⟩
        cases g with
        | workgroup => rfl
        | subgroup =>
          simp only [Bool.or_eq_true, not_or, Bool.not_eq_true] at hcond
          simp only [execStmt, events, List.filter]
          rw [checkExpr_sg_sound hgroup hag hcond.1.1.2,
              checkExpr_sg_sound hgroup hag hcond.1.2, hag.2.1 hcond.2]
    | .ifStmt cond thn els =>
        simp only [checkStmt, Bind.bind, Option.bind] at hok
        split at hok <;> try contradiction
        rename_i e1 h1
        dsimp only at hok
        split at hok <;> try contradiction
        rename_i e2 h2
        simp only [Option.some.injEq] at hok; subst hok
        by_cases hc : (checkExpr env cond).varies g = true
        · have hpc' : (Taint.join pc (checkExpr env cond)).varies g = true := by
            simp [hc]
          have d1a := checkStmt_div_no_event.checkStmts_div_no_event hpc' h1 (l := l₁) (σ := σ₁)
          have d1b := checkStmt_div_no_event.checkStmts_div_no_event hpc' h2 (l := l₁) (σ := σ₁)
          have d2a := checkStmt_div_no_event.checkStmts_div_no_event hpc' h1 (l := l₂) (σ := σ₂)
          have d2b := checkStmt_div_no_event.checkStmts_div_no_event hpc' h2 (l := l₂) (σ := σ₂)
          have m1 := checkStmt_div_no_event.checkStmts_div_mono hpc' h1
          have m2 := checkStmt_div_no_event.checkStmts_div_mono hpc' h2
          simp only [execStmt]
          split <;> split
          · refine ⟨by rw [d1a.1, d2a.1], ?_, ?_, ?_, by rw [d1a.2.2.2.2, d2a.2.2.2.2, hag.2.2.2]⟩
            · intro x hx; have hx1 := (join_false hx).1; rw [d1a.2.1 x hx1, d2a.2.1 x hx1, hag.1 x (m1.1 x hx1)]
            · intro hd; have hd1 := (join_false hd).1; rw [d1a.2.2.1 hd1, d2a.2.2.1 hd1, hag.2.1 (m1.2.1 hd1)]
            · intro he i; have he1 := (join_false he).1; rw [d1a.2.2.2.1 he1 i, d2a.2.2.2.1 he1 i, hag.2.2.1 (m1.2.2 he1) i]
          · refine ⟨by rw [d1a.1, d2b.1], ?_, ?_, ?_, by rw [d1a.2.2.2.2, d2b.2.2.2.2, hag.2.2.2]⟩
            · intro x hx; have ⟨hx1, hx2⟩ := join_false hx; rw [d1a.2.1 x hx1, d2b.2.1 x hx2, hag.1 x (m1.1 x hx1)]
            · intro hd; have ⟨hd1, hd2⟩ := join_false hd; rw [d1a.2.2.1 hd1, d2b.2.2.1 hd2, hag.2.1 (m1.2.1 hd1)]
            · intro he i; have ⟨he1, he2⟩ := join_false he; rw [d1a.2.2.2.1 he1 i, d2b.2.2.2.1 he2 i, hag.2.2.1 (m1.2.2 he1) i]
          · refine ⟨by rw [d1b.1, d2a.1], ?_, ?_, ?_, by rw [d1b.2.2.2.2, d2a.2.2.2.2, hag.2.2.2]⟩
            · intro x hx; have ⟨hx1, hx2⟩ := join_false hx; rw [d1b.2.1 x hx2, d2a.2.1 x hx1, hag.1 x (m1.1 x hx1)]
            · intro hd; have ⟨hd1, hd2⟩ := join_false hd; rw [d1b.2.2.1 hd2, d2a.2.2.1 hd1, hag.2.1 (m1.2.1 hd1)]
            · intro he i; have ⟨he1, he2⟩ := join_false he; rw [d1b.2.2.2.1 he2 i, d2a.2.2.2.1 he1 i, hag.2.2.1 (m1.2.2 he1) i]
          · refine ⟨by rw [d1b.1, d2b.1], ?_, ?_, ?_, by rw [d1b.2.2.2.2, d2b.2.2.2.2, hag.2.2.2]⟩
            · intro x hx; have hx2 := (join_false hx).2; rw [d1b.2.1 x hx2, d2b.2.1 x hx2, hag.1 x (m2.1 x hx2)]
            · intro hd; have hd2 := (join_false hd).2; rw [d1b.2.2.1 hd2, d2b.2.2.1 hd2, hag.2.1 (m2.2.1 hd2)]
            · intro he i; have he2 := (join_false he).2; rw [d1b.2.2.2.1 he2 i, d2b.2.2.2.1 he2 i, hag.2.2.1 (m2.2.2 he2) i]
        · have hcf : (checkExpr env cond).varies g = false := by cases h : (checkExpr env cond).varies g <;> simp_all
          have hcond_eq := expr_sound hgroup hag hcf
          simp only [execStmt, hcond_eq]
          split
          · have ih := checkStmts_trace_sound hgroup hag h1
            exact ⟨ih.1, agree_join_left ih.2⟩
          · have ih := checkStmts_trace_sound hgroup hag h2
            exact ⟨ih.1, agree_join_right ih.2⟩
where
  checkStmts_trace_sound {pc : Taint} {env env' : TaintEnv} {l₁ l₂ : Lane}
      {σ₁ σ₂ : LaneState} {ss : List KStmt}
      (hgroup : SameGroup g l₁ l₂)
      (hag : Agree g env σ₁ σ₂)
      (hok : checkStmts pc env ss = some env') :
      events g (execStmt.execStmts l₁ σ₁ ss).2 = events g (execStmt.execStmts l₂ σ₂ ss).2 ∧
      Agree g env' (execStmt.execStmts l₁ σ₁ ss).1 (execStmt.execStmts l₂ σ₂ ss).1 := by
    match ss with
    | [] =>
        simp only [checkStmts, Option.some.injEq] at hok; subst hok
        exact ⟨rfl, hag⟩
    | s :: rest =>
        simp only [checkStmts, Bind.bind, Option.bind] at hok
        split at hok <;> try contradiction
        rename_i em hm
        have ih1 := checkStmt_trace_sound hgroup hag hm
        have ih2 := checkStmts_trace_sound hgroup ih1.2 hok
        simp only [execStmt.execStmts, events, List.filter_append]
        simp only [events] at ih1 ih2
        exact ⟨by rw [ih1.1, ih2.1], ih2.2⟩

/-- The executable oracle's acceptance implies equality of the observed traces
for the whole loop-free program. Site labels identify lexical occurrences. -/
theorem checkProg_trace_sound {g ss l₁ l₂ σ₁ σ₂}
    (hgroup : SameGroup g l₁ l₂) (hinit : Agree g TaintEnv.init σ₁ σ₂)
    (accepted : checkProg ss = true) :
    events g (execStmt.execStmts l₁ σ₁ ss).2 = events g (execStmt.execStmts l₂ σ₂ ss).2 := by
  cases h : checkStmts Taint.uniform TaintEnv.init ss with
  | none => simp [checkProg, h] at accepted
  | some _ => exact (checkStmt_trace_sound.checkStmts_trace_sound hgroup hinit h).1

end BunnyHopper.KernelUniform
