import BunnyHopper.CoreO.Shared
import BunnyHopper.CoreO.Soundness

/-!
# Core-O: scoped call summaries and the original stack invariant

Fresh call inputs are already resolved to *caller* storage. A scoped argument
is flattened in field order; an ordinary argument contributes no source. A
result can select an input reference, not introduce a new place. Selection
names an existing capability; it never pushes another exclusive loan. This
models forwarding, not arbitrary callee evaluation or subobject returns.
-/
namespace BunnyHopper.CoreO.Projected

inductive Input where
  | receiver (self : Field)
  | scoped (fields : List Field)
  | ordinary
  deriving Repr

def Input.sources : Input → List Field
  | .receiver f => [f]
  | .scoped fs => fs
  | .ordinary => []

def sources (args : List Input) := args.flatMap Input.sources

/-- An index into the flattened *borrowed* inputs, not a local ID. -/
def forwarded (args : List Input) (i : Nat) := (sources args)[i]?

def writableRoot (Γ : OEnv) (x : Nat) : Bool :=
  ((Γ.lookup x).map SlotInfo.isMut).getD false

/-- Only initialized, already declared owning slots can anchor fresh loans.
    Reborrows of existing references use the enclosing permission instead. -/
def named (Γ : OEnv) (f : Field) : Bool :=
  match Γ.lookup f.place.root with
  | none => false
  | some info => info.init && !info.ty.isScoped

def reserve (Γ : OEnv) (d : Nat) (Λ : LoanStack) (args : List Input) : Option LoanStack :=
  if (sources args).all (named Γ) then capture (writableRoot Γ) (d+1) Λ (sources args)
  else none

private theorem reserved {Γ d Λ args ls} (ok : reserve Γ d Λ args = some ls) :
    (∀ f ∈ sources args, named Γ f = true) ∧
    capture (writableRoot Γ) (d+1) Λ (sources args) = some ls := by
  unfold reserve at ok
  split at ok
  · rename_i all; exact ⟨List.all_eq_true.mp all, ok⟩
  · contradiction

/-- No modification of the typed store at acquisition. In particular its
    recursive `AllValsOk` over strictly earlier suffixes still holds. -/
theorem reserve_storeOk {Γ d Λ args ls σ} (h : StoreOk d Γ Λ σ)
    (ok : reserve Γ d Λ args = some ls) :
    StoreOk (d+1) Γ ls σ ∧ ls.popAt (d+1) = Λ := by
  obtain ⟨names, acq⟩ := reserved ok
  refine ⟨?_, capture_pop h.loansOk.1 acq⟩
  rw [capture_layout acq]
  refine ⟨h.aligned.weakenDepth (Nat.le_succ d), h.dropOnce, h.uniqueBoxes,
    AllValsOk.mono_loans (fun _ m => List.mem_append_right _ m) h.valsOk, ?_, ?_⟩
  · intro l m
    rcases List.mem_append.mp m with fresh | old
    · obtain ⟨f, _, rfl⟩ := List.mem_map.mp (List.mem_reverse.mp fresh)
      exact Nat.le_refl _
    · exact Nat.le_succ_of_le (h.loansOk.1 l old)
  · intro l m
    rcases List.mem_append.mp m with fresh | old
    · obtain ⟨f, hf, rfl⟩ := List.mem_map.mp (List.mem_reverse.mp fresh)
      have hn := names f hf
      unfold named at hn
      split at hn
      · contradiction
      · rename_i info he
        exact ⟨info, he, (Bool.and_eq_true_iff.mp hn).1,
          Nat.le_succ_of_le (slotsAligned_depth_le h.aligned he)⟩
    · exact h.loansOk.2 l old

/-- Applies to *each* input even when the result forwards only one. The
    owner precedes the result binding (it is in the caller's prior stack),
    is initialized, and remains protected in the original access mode. -/
theorem input_outlives {Γ d Λ args ls σ f} (h : StoreOk d Γ Λ σ)
    (ok : reserve Γ d Λ args = some ls) (m : f ∈ sources args) :
    f.loan (d+1) ∈ ls ∧ ls.canWrite f.place.root = false ∧
    ∃ s ∈ σ.slots, s.1 = f.place.root ∧ s.2.depth < d+1 ∧ s.2.val.isSome = true := by
  have mem := capture_covers (reserved ok).2 m
  obtain ⟨info, look, init, _⟩ := (reserve_storeOk h ok).1.loansOk.2 _ mem
  obtain ⟨s, _, _, dep, live, hs⟩ := aligned_lookup h.aligned look
  have root := LoanStack.protects_ancestor mem (p := []) (rest := f.place.path) rfl
  rw [LoanStack.permits_root_write] at root
  exact ⟨mem, root, (f.place.root, s), hs, rfl, dep ▸ Nat.lt_succ_of_le
    (slotsAligned_depth_le h.aligned look), live init⟩

/-- At every successful continuation boundary the forwarded field still
    denotes live storage. The same holds for any other input selection. -/
theorem forwarded_live {Γ d Λ args ls H v i f body frozen v'}
    (ok : reserve Γ d Λ args = some ls) (selected : forwarded args i = some f)
    (valid : Valid H v Λ) (present : ∀ g ∈ sources args, ∃ x, get H v (route g.place) = some x)
    (checked : check (writableRoot Γ) (d+1) ls frozen body = true)
    (ran : run H v (ls.map Loan.place) body = .ok v') :
    ∃ x, get H v' (route f.place) = some x := by
  have acq := (reserved ok).2
  have safe := block_sound (capture_valid valid acq present) checked
  rw [ran] at safe
  cases safe with
  | ok hv => exact hv.live _ (capture_covers acq (List.mem_of_getElem? selected))

end BunnyHopper.CoreO.Projected
