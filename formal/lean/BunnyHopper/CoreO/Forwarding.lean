import BunnyHopper.CoreO.ProjectedCall

/-! Projected reborrows and forwarding from already-live inputs. Names are
unique binding IDs (a field of a scoped parameter has its own ID). We park
outer permissions, not their addresses, while the result is in use. The
continuation can name only result fields; ordinary owner operations still
have to respect *all* outer loans. No new owner is invented for a child. -/
namespace BunnyHopper.CoreO.Projected.Forwarding

inductive Arg where
  | receiver (name : Nat)
  | scoped (names : List Nat)
  | ordinary

def eligible (args : List Arg) : List Nat := args.flatMap fun
  | .receiver x => [x]
  | .scoped xs => xs
  | .ordinary => []

structure Return where
  name : Nat
  source : Nat
  suffix : Path
  exclusive : Bool

/-- `names` is parallel to the caller's existing loan stack. Resolve a
    borrowed parameter or receiver, not an ordinary argument or local. -/
def resolve (names : List Nat) (Λ : LoanStack) (args : List Arg) (r : Return) : Option Field := do
  if !(eligible args).contains r.source || names.contains r.name then none else
    let i ← names.findIdx? (· == r.source)
    let l ← Λ[i]?
    if r.exclusive && !l.isMut then none else
      some ⟨⟨l.owner, l.path ++ r.suffix⟩, r.exclusive⟩

theorem origin {names Λ args r f} (h : resolve names Λ args r = some f) :
    r.source ∈ eligible args ∧ r.name ∉ names ∧
    ∃ (i : Nat) (l : Loan), names[i]? = some r.source ∧ Λ[i]? = some l ∧
      f.place = ⟨l.owner, l.path ++ r.suffix⟩ ∧ f.isMut = r.exclusive ∧
      (f.isMut = true → l.isMut = true) := by
  unfold resolve at h
  split at h
  · contradiction
  rename_i guard
  simp at guard
  simp only [Option.bind_eq_bind, Option.bind_eq_some_iff] at h
  obtain ⟨i, hi, l, hl, h⟩ := h
  obtain ⟨lt, eq, _⟩ := List.findIdx?_eq_some_iff_getElem.mp hi
  split at h
  · contradiction
  rename_i mode
  cases h
  exact ⟨guard.1, guard.2, i, l, List.getElem?_eq_some_iff.mpr ⟨lt, beq_iff_eq.mp eq⟩,
    hl, rfl, rfl, by simpa using mode⟩

inductive Body where
  | done
  | seq (a b : Body)
  | read (name : Nat)
  | write (name : Nat) (value : Obj)
  | replace (p : Place) (value : Obj)

/-- Lower only result names. The owner-write check against parked loans is
    additional to the ordinary check on the projected result fields. -/
def lower (Λ : LoanStack) (results : List Nat) : Body → Option Block
  | .done => some .done
  | .seq a b => do return .seq (← lower Λ results a) (← lower Λ results b)
  | .read x => (results.findIdx? (· == x)).map Block.read
  | .write x w => (results.findIdx? (· == x)).map (fun i => .write i w)
  | .replace p w => if Λ.permits p true then some (.replace p w) else none

theorem suspended {names Λ args fs x} {rs : List Return} (ok : rs.mapM (resolve names Λ args) = some fs)
    (parent : x ∈ names) (w : Obj) : lower Λ (rs.map Return.name) (.read x) = none ∧
      lower Λ (rs.map Return.name) (.write x w) = none := by
  suffices x ∉ rs.map Return.name by
    have no : (rs.map Return.name).findIdx? (· == x) = none := by
      apply List.findIdx?_eq_none_iff.mpr
      intro y m; exact beq_eq_false_iff_ne.mpr (fun e => this (e ▸ m))
    simp [lower, no]
  induction rs generalizing fs with
  | nil => simp
  | cons r rs ih =>
    simp only [List.mapM_cons, Option.bind_eq_bind, Option.bind_eq_some_iff] at ok
    obtain ⟨f, hf, tail, ht, _⟩ := ok
    have ne : x ≠ r.name := fun e => (origin hf).2.1 (e ▸ parent)
    simp [ne, ih ht]

/-- An active result slot is a projection of a parked loan, with no
    permission escalation. Read-only projections may share a parent. -/
def Derived (outer inner : LoanStack) : Prop :=
  ∀ c ∈ inner, ∃ l ∈ outer, ∃ p, c.place = ⟨l.owner, l.path ++ p⟩ ∧
    (c.isMut = true → l.isMut = true)

theorem derived {names Λ args rs fs ls wr d}
    (ok : List.mapM (resolve names Λ args) rs = some fs)
    (acq : capture wr d [] fs.reverse = some ls) : Derived Λ ls := by
  rw [capture_layout acq, List.append_nil, List.map_reverse, List.reverse_reverse]
  clear acq
  induction rs generalizing fs with
  | nil => simp [List.mapM_nil] at ok; subst fs; simp [Derived]
  | cons r rs ih =>
    simp only [List.mapM_cons, Option.bind_eq_bind, Option.bind_eq_some_iff, pure, Option.some.injEq] at ok
    obtain ⟨f, hf, tail, ht, rfl⟩ := ok
    intro c m
    rcases List.mem_cons.mp m with rfl | old
    · obtain ⟨_, _, i, l, _, hl, eq, _, mode⟩ := origin hf
      exact ⟨l, List.mem_of_getElem? hl, r.suffix, eq, mode⟩
    · exact ih ht _ old

private theorem prefix_live {H v p q w} (h : get H v (p ++ q) = some w) :
    ∃ x, get H v p = some x := by
  induction p generalizing v with
  | nil => exact ⟨v, rfl⟩
  | cons b p ih =>
    cases v with
    | scalar => contradiction
    | handle a => cases b <;> try contradiction
                  exact ih h
    | node k xs =>
      simp only [List.cons_append, get, Option.bind_eq_bind, Option.bind_eq_some_iff] at h
      obtain ⟨i, hi, y, hy, rest⟩ := h
      obtain ⟨x, hx⟩ := ih rest
      exact ⟨x, by simp [get, hi, hy, hx]⟩

private theorem extend_disjoint {p q : Path} (apart : Path.overlap p q = false) (tail : Path) :
    Path.overlap (p ++ tail) q = false := by
  induction p generalizing q with
  | nil => contradiction
  | cons b p ih =>
    cases q with
    | nil => contradiction
    | cons c q =>
      by_cases eq : b.key = c.key
      · simp [Path.overlap, eq] at apart ⊢; exact ih apart
      · simp [Path.overlap, eq]

/-- Re-establish the suspended parent's validity after a child write. -/
private theorem restore_write {H v v' Λ ls c w} (outer : Valid H v Λ)
    (sub : Derived Λ ls) (m : c ∈ ls) (ex : c.isMut = true)
    (step : put v (route c.place) w = some v') (read : get H v' (route c.place) = some w) :
    Valid H v' Λ := by
  obtain ⟨l, hl, tail, eq, mode⟩ := sub c m
  have path : route c.place = route l.place ++ tail := by rw [eq]; rfl
  rw [path] at step read
  refine ⟨?_, outer.writable, outer.exclusive⟩
  intro r hr
  by_cases same : r = l
  · subst r; exact prefix_live read
  have apart : Path.overlap (route l.place) (route r.place) = false := by
    rw [overlap_route]
    have pairs := List.pairwise_iff_getElem.mp outer.exclusive
    obtain ⟨i, hi, rfl⟩ := List.getElem_of_mem hl
    obtain ⟨j, hj, rfl⟩ := List.getElem_of_mem hr
    rcases Nat.lt_trichotomy i j with lt | e | gt
    · exact pairs i j hi hj lt (.inl (mode ex))
    · subst j; contradiction
    · rw [Place.overlap_symm]; exact pairs j i hj hi gt (.inr (mode ex))
  rw [disjoint_write H step (extend_disjoint apart tail)]
  exact outer.live _ hr

/-- The result environment is temporary. Successful execution restores all
    outer loans, not only the input chosen for the result. -/
theorem restore {H v v' Λ ls wr d names src code} (outer : Valid H v Λ)
    (inner : Valid H v ls) (sub : Derived Λ ls) (compiled : lower Λ names src = some code)
    (checked : check wr d ls [] code = true) (ran : run H v (ls.map Loan.place) code = .ok v') :
    Valid H v' Λ := by
  induction src generalizing v v' code with
  | done => simp [lower] at compiled; subst code; cases ran; exact outer
  | read x =>
    simp [lower, Option.map_eq_some_iff] at compiled
    obtain ⟨i, _, rfl⟩ := compiled
    rw [run] at ran; split at ran
    · cases ran; exact outer
    · contradiction
  | write x w =>
    simp [lower, Option.map_eq_some_iff] at compiled
    obtain ⟨i, _, rfl⟩ := compiled
    cases hit : ls[i]? with
    | none => simp [check, hit] at checked
    | some l =>
      simp [check, hit] at checked
      have m := List.mem_of_getElem? hit
      obtain ⟨mid, step, read, _, _⟩ := inner.store_ref m checked w
      simp [run, List.getElem?_map, hit, step] at ran; subst v'
      exact restore_write outer sub m checked step read
  | replace p w =>
    simp only [lower] at compiled
    split at compiled
    · rename_i allow
      cases compiled; rw [run] at ran; split at ran
      · contradiction
      · split at ran
        · contradiction
        · rename_i mid step; cases ran; exact outer.replace allow step
    · contradiction
  | seq a b ia ib =>
    simp only [lower, Option.bind_eq_bind, Option.bind_eq_some_iff, pure, Option.some.injEq] at compiled
    obtain ⟨ca, ha, cb, hb, rfl⟩ := compiled
    simp only [check, Bool.and_eq_true] at checked
    rw [run] at ran
    cases first : run H v (ls.map Loan.place) ca with
    | trap | stuck => simp [first] at ran
    | ok mid =>
      rw [first] at ran
      have safe := block_sound inner checked.1
      rw [first] at safe
      cases safe with
      | ok vm => exact ib (ia outer inner ha checked.1 first) vm hb checked.2 ran

/-- The checked continuation contains only projected runtime places. `capture`
    here checks the returned fields against *one another*, not against their
    suspended parents. Permission to mutate comes from `resolve`, not from a
    fresh mutable-owner test. Owner operations still use `wr` and `Λ`. -/
def compile (wr : Nat → Bool) (names : List Nat) (Λ : LoanStack) (args : List Arg)
    (rs : List Return) (src : Body) : Option Block := do
  guard (names.length == Λ.length && decide names.Nodup && decide (eligible args).Nodup &&
    (eligible args).all (names.contains ·) && decide (rs.map Return.name).Nodup)
  let fs ← rs.mapM (resolve names Λ args)
  let ls ← capture (fun _ => true) 1 [] fs.reverse
  let body ← lower Λ (rs.map Return.name) src
  if check wr 1 ls [] body then some (.scope fs.reverse body) else none

/-- No runtime loan checks. Only the initial projection may fail (bounds,
    presence, shape) or a fresh owner projection in the continuation. -/
theorem sound {H v Λ wr names args rs src code} (outer : Valid H v Λ)
    (accepted : compile wr names Λ args rs src = some code) : Safe H Λ (run H v [] code) := by
  simp only [compile, Option.bind_eq_bind, Option.bind_eq_some_iff] at accepted
  obtain ⟨_, _, fs, resolved, ls, acq, body, compiled, accepted⟩ := accepted
  split at accepted
  · rename_i checked
    cases accepted
    rw [run]; split
    · rename_i present
      simp only [List.all_eq_true, Option.isSome_iff_exists] at present
      have inner := capture_valid (Valid.empty H v) acq present
      have safe := block_sound inner checked
      have layout := capture_refs acq
      simp only [List.map_nil] at layout
      rw [← layout]
      generalize result : run H v (ls.map Loan.place) body = res at safe ⊢
      cases safe with
      | trap => exact .trap
      | ok => exact .ok (restore outer inner (derived resolved acq) compiled checked result)
    · exact .trap
  · contradiction

end BunnyHopper.CoreO.Projected.Forwarding
