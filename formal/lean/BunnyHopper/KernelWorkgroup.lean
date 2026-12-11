import Std

/-! Chapter 12.5. One workgroup, one full one-dimensional subgroup, initialized
u32 inputs. Reductions range over the active payloads. The singleton theorem
specializes both the physical geometry and the active set. -/
namespace BunnyHopper.KernelWorkgroup

inductive Op where
  | wgId | localId | wgSize | sgIndex | lane | sgSize
  | sum | minimum | maximum | broadcast (src : Nat) | count | prefixCount | barrier
  deriving Repr

def cpu (x : UInt32) : Op → UInt32
  | .wgId | .localId | .sgIndex | .lane | .prefixCount => 0
  | .wgSize | .sgSize => 1
  | .count => if x == 0 then 0 else 1
  | .sum | .minimum | .maximum | .broadcast _ | .barrier => x

def participants (xs : List UInt32) : UInt32 :=
  (xs.countP (fun n => n != 0)).toUInt32

/-- At each step every lane observes the same pre-step payload vector.
The barrier passes the lane's scalar state through unchanged. -/
def device (xs : List UInt32) (op : Op) : List UInt32 :=
  xs.zipIdx.map fun (x, i) => match op with
    | .wgId | .sgIndex => 0
    | .localId | .lane => i.toUInt32
    | .wgSize | .sgSize => xs.length.toUInt32
    | .sum => xs.foldl (· + ·) 0
    | .minimum => xs.foldl min x
    | .maximum => xs.foldl max x
    | .broadcast src => xs[src]?.getD (xs.headD 0)
    | .count => participants xs
    | .prefixCount => participants (xs.take i)
    | .barrier => x

theorem singleton_step (x : UInt32) (op : Op) : device [x] op = [cpu x op] := by
  cases op <;> simp [device, cpu, participants, List.zipIdx]
  case minimum => simp [min]
  case maximum => simp [max]
  case broadcast src => cases src <;> simp
  case count => by_cases h : x = 0 <;> simp [h]

theorem singleton_program (program : List Op) (x : UInt32) :
    program.foldl device [x] = [program.foldl cpu x] := by
  induction program generalizing x with
  | nil => rfl
  | cons op rest ih => simp only [List.foldl_cons, singleton_step, ih]

/-! One initialized workgroup cell, one producer, one consumer. A producer
write is pending until both lanes arrive at the same barrier. The scheduler
may interleave the lanes arbitrarily. Failure aborts this *logical* execution;
it carries no successful read result. -/
inductive Producer where | ready | wrote | waiting deriving DecidableEq
inductive Consumer where | ready | waiting deriving DecidableEq
inductive State where
  | before (p : Producer) (c : Consumer) (visible : UInt32) (pending : Option UInt32)
  | released (visible : UInt32)
  | done (observed : UInt32)
  | failed

inductive Step (value : UInt32) : State → State → Prop where
  | write : Step value (.before .ready c old none) (.before .wrote c old (some value))
  | producerArrives : Step value (.before .wrote c old pending) (.before .waiting c old pending)
  | consumerArrives : Step value (.before p .ready old pending) (.before p .waiting old pending)
  | release : Step value (.before .waiting .waiting old (some pending)) (.released pending)
  | read : Step value (.released visible) (.done visible)
  | abort : Step value (.before p c old pending) .failed

inductive Reach (old value : UInt32) : State → Prop where
  | start : Reach old value (.before .ready .ready old none)
  | next : Reach old value s → Step value s t → Reach old value t

def Invariant (old value : UInt32) : State → Prop
  | .before p _ visible pending =>
    visible = old ∧ pending = (if p = .ready then none else some value)
  | .released v | .done v => v = value
  | .failed => True

theorem reachable_invariant {old value s} (h : Reach old value s) : Invariant old value s := by
  induction h with
  | start => simp [Invariant]
  | next _ step ih => cases step <;> simp_all [Invariant]

theorem handoff {old value observed} (h : Reach old value (.done observed)) : observed = value :=
  reachable_invariant h

/-- Finite protocol: every transition consumes at least one remaining step. -/
def stepsLeft : State → Nat
  | .before p c _ _ =>
      (match p with | .ready => 2 | .wrote => 1 | .waiting => 0) +
      (match c with | .ready => 1 | .waiting => 0) + 2
  | .released _ => 1
  | .done _ | .failed => 0

theorem step_decreases {value s t} (step : Step value s t) : stepsLeft t < stepsLeft s := by
  cases step <;> simp [stepsLeft] <;> omega

/-- At every reachable pre-release state a non-failing transition is enabled. -/
theorem before_progress {old value p c visible pending}
    (h : Reach old value (.before p c visible pending)) :
    ∃ t, Step value (.before p c visible pending) t ∧ t ≠ .failed := by
  have inv := (reachable_invariant h).2
  cases p <;> simp at inv <;> subst pending
  · exact ⟨_, .write, by simp⟩
  · exact ⟨_, .producerArrives, by simp⟩
  · cases c with
    | ready => exact ⟨_, .consumerArrives, by simp⟩
    | waiting => exact ⟨_, .release, by simp⟩

theorem consumer_can_arrive_first (old value : UInt32) : Reach old value (.done value) :=
  .next (.next (.next (.next (.next .start .consumerArrives) .write) .producerArrives) .release) .read

/-- The issued write alone leaves the old value visible. Reading this state
without synchronizing would not establish the handoff guarantee. -/
theorem pending_before_barrier (old value : UInt32) :
    Reach old value (.before .wrote .ready old (some value)) := .next .start .write

theorem failed_terminal {value s} : ¬ Step value .failed s := by intro h; cases h

end BunnyHopper.KernelWorkgroup
