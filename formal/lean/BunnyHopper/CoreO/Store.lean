import BunnyHopper.CoreO.Loans

/-!
# Core-O: Stack-Ordered Store, Heap Boxes, and Reverse-Order Destruction

Models the runtime store `⟨slots, heap⟩` of `docs/formal-core.md` Part II §3.3:
- Frame slots are ordered by declaration depth (stack order).
- Heap cells (`Box[T]`) track `live : Bool` (for use-after-free detection) and
  `drops : Nat` (for **Corollary 1a: drop at most once**).
- Block exit destroys slots at depth `≥ d` in reverse declaration order,
  freeing owned `Box` cells and never freeing through `&T`/`&mut T`.
-/

namespace BunnyHopper.CoreO

/-- Runtime values in Core-O. -/
inductive Val where
  | int (n : Int)
  | bool (b : Bool)
  | boxPtr (addr : Nat)
  | optNone
  | optSome (v : Val)
  | pair (a b : Val)
  | refPtr (loc : Nat) (isMut : Bool)
  deriving DecidableEq, Repr

/-- A stack slot in the active frame. `val = none` means moved-out. -/
structure Slot where
  ty : OTy
  depth : Nat
  val : Option Val
  deriving DecidableEq, Repr

/-- A heap cell allocated by `Box[T].new`. -/
structure HeapCell where
  ty : OTy
  live : Bool
  drops : Nat
  val : Val
  deriving DecidableEq, Repr

/-- Runtime store: stack slots (newest at the head = reverse declaration order)
    and append-only heap table. -/
structure Store where
  slots : List (Nat × Slot)
  heap : List HeapCell
  deriving DecidableEq, Repr

namespace Store

def lookupSlot (σ : Store) (x : Nat) : Option Slot :=
  (σ.slots.find? (fun p => p.1 == x)).map Prod.snd

def updateSlot (σ : Store) (x : Nat) (f : Slot → Slot) : Store :=
  { σ with slots := σ.slots.map (fun p => if p.1 == x then (p.1, f p.2) else p) }

def pushSlot (σ : Store) (x : Nat) (s : Slot) : Store :=
  { σ with slots := (x, s) :: σ.slots }

def lookupHeap (σ : Store) (addr : Nat) : Option HeapCell :=
  σ.heap[addr]?

/-- Allocate a fresh live heap cell with `drops = 0`. -/
def allocHeap (σ : Store) (ty : OTy) (v : Val) : Nat × Store :=
  let addr := σ.heap.length
  (addr, { σ with heap := σ.heap ++ [{ ty, live := true, drops := 0, val := v }] })

/-- Write a value into a live heap cell. -/
def writeHeap (σ : Store) (addr : Nat) (v : Val) : Store :=
  { σ with heap := σ.heap.modify addr (fun c => { c with val := v }) }

/-- Free a heap cell (incrementing `drops` and setting `live := false`). -/
def freeHeapCell (σ : Store) (addr : Nat) : Store :=
  { σ with heap := σ.heap.modify addr (fun c => { c with live := false, drops := c.drops + 1 }) }

/-- Destroy a value recursively, freeing owned `Box` cells and leaving
    scoped references untouched (`spec 7.8, 7.10`). -/
def dropVal (σ : Store) : Val → Store
  | .int _ | .bool _ | .optNone | .refPtr _ _ => σ
  | .optSome v => dropVal σ v
  | .pair a b => dropVal (dropVal σ b) a
  | .boxPtr addr => σ.freeHeapCell addr

/-- Destroy and pop all slots at depth `≥ d` in reverse declaration order
    (head of `slots` is the most recently declared local, `spec 7.8`). -/
def popDepth (d : Nat) (σ : Store) : Store :=
  match _h : σ.slots with
  | [] => σ
  | (_, s) :: rest =>
      if s.depth ≥ d then
        let σRest : Store := { σ with slots := rest }
        let σDropped := match s.val with
          | some v => σRest.dropVal v
          | none => σRest
        popDepth d σDropped
      else
        σ
termination_by σ.slots.length
decreasing_by
  have hlen : ∀ (σ0 : Store) (v : Val), (σ0.dropVal v).slots = σ0.slots := by
    intro σ0 v
    induction v generalizing σ0 with
    | int _ | bool _ | optNone | refPtr _ _ => rfl
    | optSome _ ih => exact ih σ0
    | pair _ _ iha ihb => rw [dropVal, iha, ihb]
    | boxPtr _ => rfl
  cases hs : s.val with
  | none => simp [_h]
  | some _ => simp [hlen, _h]

/-- All heap addresses owned by a runtime value. -/
def ownedAddrs : Val → List Nat
  | .int _ | .bool _ | .optNone | .refPtr _ _ => []
  | .optSome v => ownedAddrs v
  | .pair a b => ownedAddrs a ++ ownedAddrs b
  | .boxPtr addr => [addr]

/-- **Corollary 1a invariant:** every heap cell has been dropped at most once,
    and is live iff `drops = 0`. -/
def DropAtMostOnce (σ : Store) : Prop :=
  ∀ (i : Nat) (c : HeapCell), σ.heap[i]? = some c → c.drops ≤ 1 ∧ (c.live = true ↔ c.drops = 0)

theorem lookupHeap_alloc_new (σ : Store) (ty : OTy) (v : Val) :
    (σ.allocHeap ty v).2.lookupHeap (σ.allocHeap ty v).1 =
    some { ty, live := true, drops := 0, val := v } := by
  simp [allocHeap, lookupHeap]

theorem lookupHeap_alloc_old (σ : Store) (ty : OTy) (v : Val) {addr : Nat}
    (hlt : addr < σ.heap.length) :
    (σ.allocHeap ty v).2.lookupHeap addr = σ.lookupHeap addr := by
  simp [allocHeap, lookupHeap, List.getElem?_append_left hlt]

end Store

end BunnyHopper.CoreO
