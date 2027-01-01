import BunnyHopper.CoreO

/-! Executable regressions for the projected fragment, checked by `lake build`. -/
namespace BunnyHopper.CoreO.Projected.Examples

private def allVar : Nat → Bool := fun _ => true
private def accepts := check allVar 0 [] []
private def input : Field := ⟨⟨0, [.field 0]⟩, false⟩
private def output : Field := ⟨⟨0, [.field 1, .box]⟩, true⟩
private def sharedInput : Field := ⟨⟨0, [.shared, .box]⟩, false⟩
private def pool : Pool := fun _ => .node .box [.scalar 1]
private def frame (n flag : Int) : Obj := .node .fields [
  .node .fields [.scalar 3, .node .box [.scalar n], .scalar flag]]

-- The reference fields are fixed. The referent and ordinary flag are not.
private def writer : Block := .scope [input, output] (.seq (.read 1)
  (.seq (.replace ⟨0, [.field 2]⟩ (.scalar 0)) (.write 0 (.scalar 9))))
example : accepts writer = true := rfl
example : run pool (frame 1 1) [] writer = .ok (frame 9 0) := rfl
example : check (fun _ => false) 0 [] [] writer = false := rfl
example : check (fun _ => false) 0 [] []
    (.scope [{output with isMut := false}] (.read 0)) = true := rfl
example : accepts (.scope [output, output] .done) = false := rfl
example : accepts (.scope [input, input] .done) = true := rfl
example : accepts (.scope [output] (.seq (.read 0)
    (.replace ⟨0, [.field 1]⟩ (.scalar 0)))) = false := rfl
example : accepts (.seq (.scope [output] (.read 0))
    (.replace ⟨0, [.field 1]⟩ (.node .box [.scalar 2]))) = true := rfl

-- The reborrow uses the original slot, not a second syntactic owner.
example : accepts (.scope [output] (.reborrow 0 true
    (.replace output.place (.scalar 3)))) = false := rfl
example : accepts (.scope [output] (.reborrow 0 false
    (.scope [input] (.write 1 (.scalar 3))))) = false := rfl
example : accepts (.scope [output] (.seq (.reborrow 0 false (.read 0))
    (.write 0 (.scalar 3)))) = true := rfl
example : accepts (.scope [input] (.reborrow 0 true .done)) = false := rfl

private def atIndex (i : Nat) : Field := ⟨⟨0, [.element i]⟩, true⟩
example : accepts (.scope [atIndex 0, atIndex 1] .done) = false := rfl
example : accepts (.scope [atIndex 1] (.replace ⟨0, []⟩ (.node .buffer []))) = false := rfl
example : run pool (.node .fields [.node .buffer []]) []
    (.scope [atIndex 1] (.read 0)) = .trap := rfl

private def releaseOther : Block := .scope [sharedInput]
  (.seq (.replace ⟨1, []⟩ (.scalar 0)) (.read 0))
example : accepts releaseOther = true := rfl
example : run pool (.node .fields [.handle 4, .handle 4]) [] releaseOther =
    .ok (.node .fields [.handle 4, .scalar 0]) := rfl
example : accepts (.scope [{sharedInput with isMut := true}] .done) = false := rfl
example : accepts (.scope [sharedInput] (.replace ⟨0, []⟩ (.scalar 0))) = false := rfl
example : mayTransfer [sharedInput.loan 1] ⟨0, []⟩ true = false := rfl

private def args : List Input := [.receiver input, .ordinary, .scoped [output]]
private def env : OEnv := [(0, ⟨.pair .int (.box .int), true, 0, true⟩)]
example : forwarded args 1 = some output := rfl
example : forwarded args 2 = none := rfl
example : reserve env 0 [] args = some [output.loan 1, input.loan 1] := rfl
example : reserve [] 0 [] args = none := rfl
example : reserve env 0 [] [.receiver output, .scoped [output]] = none := rfl

-- The destination is nested in an optional; the sibling is a different
-- live box. The concrete write must not change its projected value.
private def cells : Store := ⟨[], [⟨.int, true, 0, .int 3⟩, ⟨.int, true, 0, .int 4⟩]⟩
private def pair : Val := .pair (.boxPtr 0) (.optSome (.boxPtr 1))
private def path : Path := [.field 1, .unwrap, .box]
example : put (HeapView.image cells.heap pair) path (.scalar 9) =
    some (HeapView.image (cells.writeHeap 1 (.int 9)).heap pair) := by
  have t : HeapView.Target (.pair (.box .int) (.opt (.box .int))) pair path 1 :=
    .right (.unwrap (.box 1))
  exact t.put_image (c := ⟨.int, true, 0, .int 4⟩) rfl (by decide) 9

-- A freshly allocated parent owns *two* handles to the same child. Its
-- final release must queue both; the child drops once, after the second.
private def nested : Pool := fun a => if a == 0 then .scalar 7 else .node .fields [.handle 0, .handle 0]
example : ∃ s, Counted.Reachable nested s ∧ s.roots = [1] ∧ s.rc 0 = 2 ∧
    ∃ z, Counted.Releases nested s z ∧ z.retired.Nodup ∧ 0 ∈ z.retired ∧ 1 ∈ z.retired := by
  have r : Counted.Reachable nested Counted.empty := .start
  have noKids : Counted.children nested 0 = [] := by simp [Counted.children, nested, handles]
  have double : Counted.children nested 1 = [0, 0] := by simp [Counted.children, nested, handles]
  have first := Counted.Step.alloc (H := nested) (a := 0) (c := Counted.empty.rc)
    (r := []) (l := []) (d := []) (by decide)
  rw [noKids] at first
  have child := r.next first
  have two := child.next (.copy (a := 0) (r := [0]) (by decide))
  have wrap := fun c : Nat → Nat => Counted.Step.alloc (H := nested) (a := 1) (c := c)
    (r := []) (l := [0]) (d := []) (by decide)
  simp only [double] at wrap
  have parent := two.next (wrap _)
  obtain ⟨z, steps, _, _, _, nd, gone⟩ := Counted.drain_exact parent
  exact ⟨_, parent, rfl, rfl, z, steps, nd, (gone 0 (by decide)).1, (gone 1 (by decide)).1⟩

-- Result 30 is derived from receiver 10; field 20 of a scoped argument
-- stays reserved even though it is not returned.
private def parents : LoanStack := [⟨0, true, 1, []⟩, ⟨1, false, 1, []⟩]
private def ret : Forwarding.Return := ⟨30, 10, [.field 1, .box], true⟩
private def call := Forwarding.compile allVar [10, 20] parents [.receiver 10, .scoped [20]]
example : call [ret] (.write 30 (.scalar 9)) =
    some (.scope [output] (.write 0 (.scalar 9))) := rfl
example : call [ret] (.read 10) = none := rfl
example : call [ret] (.read 20) = none := rfl
example : call [ret] (.replace ⟨1, []⟩ (.scalar 0)) = none := rfl
example : call [ret] (.replace ⟨0, [.field 0]⟩ (.scalar 0)) = none := rfl
example : call [ret, {ret with name := 31}] .done = none := rfl
example : call [{ret with source := 20}] .done = none := rfl
example : call [{ret with suffix := [.shared]}] .done = none := rfl
example : call [{ret with exclusive := false}] (.write 30 (.scalar 0)) = none := rfl
example : Forwarding.compile allVar [10, 20] parents [.ordinary] [ret] .done = none := rfl
example : call [⟨31, 20, [], false⟩] (.read 31) =
    some (.scope [⟨⟨1, []⟩, false⟩] (.read 0)) := rfl

-- A non-trapping instance of the three-way simulation: the result has
-- a different binding ID from the receiver and writes its boxed field.
private def holder : Slot := ⟨.pair .int (.box .int), 0, some (.pair (.int 3) (.boxPtr 0))⟩
private def start : Store := ⟨[(0, holder)], [⟨.int, true, 0, .int 1⟩]⟩
private def loans : LoanStack := [⟨0, true, 1, []⟩]
private def view (n : Int) := Obj.node .fields [.node .fields [.scalar 3, .node .box [.scalar n]]]
private def setBox : Block := .scope [output] (.write 0 (.scalar 9))

example : StoreOk 1 env loans (start.writeHeap 0 (.int 9)) ∧
    HeapView.Models pool (start.writeHeap 0 (.int 9)) (view 9) ∧ Valid pool (view 9) loans := by
  have ok : StoreOk 1 env loans start := by
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · exact ⟨rfl, rfl, rfl, by decide, by simp [OEnv.lookup], fun _ => rfl, trivial⟩
    · intro i c h; cases i <;> simp [start] at h
      subst c; decide
    · simp [UniqueBoxes, start, slotAddrs, holder, Store.ownedAddrs]
    · refine ⟨?_, trivial⟩
      intro v hv; cases hv
      exact ⟨trivial, ⟨⟨.int, true, 0, .int 1⟩, rfl, rfl, rfl, rfl, rfl, trivial⟩⟩
    · simp [LoansOk, LoanStack.BoundedBy, loans, OEnv.lookup, env]
  have model : HeapView.Models pool start (view 1) := by
    intro x s v m val
    simp [start] at m; obtain ⟨rfl, rfl⟩ := m; cases val; rfl
  have valid : Valid pool (view 1) loans := by
    refine ⟨?_, by simp [loans], by simp [loans]⟩
    intro l hl; simp [loans] at hl; subst l; exact ⟨_, rfl⟩
  have typed : Bridge.prepare env start setBox = some [(0, 9)] := rfl
  have compiled : Forwarding.compile allVar [10] loans [.receiver 10] [ret]
      (.write 30 (.scalar 9)) = some setBox := rfl
  have post := Bridge.named_sound ok model valid (s := Counted.empty) .start
    (by intro a; simp [strong, handles, view, Counted.empty]) compiled typed
  have result : run pool (view 1) [] setBox = .ok (view 9) := rfl
  rw [result] at post
  rcases post with fail | ⟨_, eq, store, rel, live, _⟩
  · contradiction
  · cases eq; exact ⟨store, rel, live⟩

end BunnyHopper.CoreO.Projected.Examples
