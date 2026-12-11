import Std

/-! Disjoint-chunk permissions for spec §11.6. Lengths and indices count elements;
    region endpoints are byte offsets within the underlying allocation. -/
namespace BunnyHopper.Parallel

/-- The runtime rejects zero stride even for an empty target. -/
def chunkCount (len stride : Nat) : Option Nat :=
  if stride = 0 then none else some (if len = 0 then 0 else (len - 1) / stride + 1)

/-- The first binding fixes the dispatch count. All remaining bindings must agree. -/
def preflight (first : Nat × Nat) (rest : List (Nat × Nat)) : Option Nat := do
  let n ← chunkCount first.1 first.2
  if rest.all (fun (len, stride) => chunkCount len stride == some n) then some n else none

theorem preflight_ok {first rest n} :
    preflight first rest = some n ↔
      ∀ b ∈ first :: rest, chunkCount b.1 b.2 = some n := by
  unfold preflight
  cases h : chunkCount first.1 first.2 with
  | none => simp [h]
  | some m =>
    simp only [bind, Option.bind]
    split <;> simp_all [List.all_eq_true]
    rintro rfl
    assumption

theorem index_valid {len stride n k : Nat} (hc : chunkCount len stride = some n) :
    k < n ↔ k * stride < len := by
  by_cases hs : stride = 0
  · simp [chunkCount, hs] at hc
  by_cases hl : len = 0
  · simp [chunkCount, hs, hl] at hc
    omega
  simp [chunkCount, hs, hl] at hc
  have := Nat.le_div_iff_mul_le (x := k) (y := len - 1) (by omega : 0 < stride)
  omega

/-- The lowering tests the remainder before adding stride, avoiding endpoint overflow. -/
def stop (len stride k : Nat) : Nat :=
  let lo := k * stride
  if len - lo < stride then len else lo + stride

theorem stop_eq {len stride k : Nat} (h : k * stride ≤ len) :
    stop len stride k = min len ((k + 1) * stride) := by
  simp only [stop, Nat.add_mul, Nat.one_mul]
  split <;> omega

/-- For every admitted binding the count and evaluated endpoints fit whenever the
    length fits. In the full-chunk branch this bounds the actual addition. -/
theorem dispatch_bounds {first : Nat × Nat} {rest : List (Nat × Nat)}
    {n len stride k limit : Nat}
    (plan : preflight first rest = some n)
    (binding : (len, stride) ∈ first :: rest) (worker : k < n) (fits : len ≤ limit) :
    n ≤ limit ∧ k * stride < len ∧ stop len stride k ≤ limit := by
  have hc : chunkCount len stride = some n := preflight_ok.mp plan (len, stride) binding
  have hlo := (index_valid hc).mp worker
  have hs : stride ≠ 0 := by
    intro hz
    simp [chunkCount, hz] at hc
  have hl : len ≠ 0 := by omega
  simp [chunkCount, hs, hl] at hc
  have := Nat.div_le_self (len - 1) stride
  rw [stop_eq (by omega)]
  omega

/-- Every in-range element belongs to its quotient-indexed chunk, including the tail. -/
theorem covers {len stride n i : Nat} (hc : chunkCount len stride = some n) (hi : i < len) :
    i / stride < n ∧ (i / stride) * stride ≤ i ∧ i < stop len stride (i / stride) := by
  have hs : 0 < stride := by
    cases stride with
    | zero => simp [chunkCount] at hc
    | succ => omega
  have hlo := (Nat.le_div_iff_mul_le hs).mp (Nat.le_refl (i / stride))
  have hhi := (Nat.div_lt_iff_lt_mul hs).mp (Nat.lt_succ_self (i / stride))
  change i < (i / stride + 1) * stride at hhi
  exact ⟨(index_valid hc).mpr (by omega), hlo, by rw [stop_eq (by omega)]; omega⟩

structure Region where
  alloc : Nat
  lo : Nat
  hi : Nat

def Region.Contains (r : Region) (alloc offset : Nat) : Prop :=
  r.alloc = alloc ∧ r.lo ≤ offset ∧ offset < r.hi

def Region.Disjoint (a b : Region) : Prop :=
  ∀ alloc offset, a.Contains alloc offset → b.Contains alloc offset → False

/-- A possibly offset view; width is the element size in bytes. -/
structure Target where
  alloc : Nat
  base : Nat
  len : Nat
  width : Nat
  stride : Nat

def Target.region (t : Target) : Region :=
  ⟨t.alloc, t.base, t.base + t.len * t.width⟩

def Target.chunk (t : Target) (k : Nat) : Region :=
  ⟨t.alloc, t.base + (k * t.stride) * t.width,
    t.base + stop t.len t.stride k * t.width⟩

theorem chunk_within {t : Target} {k a p : Nat} (h : (t.chunk k).Contains a p) :
    t.region.Contains a p := by
  obtain ⟨ha, hlo, hhi⟩ := h
  have hstop : stop t.len t.stride k ≤ t.len := by
    by_cases hz : t.stride = 0
    · simp [stop, hz]
    · simp only [stop]; split <;> omega
  have := Nat.mul_le_mul_right t.width hstop
  exact ⟨ha, by simp only [Target.chunk, Target.region] at hlo ⊢; omega, by
    simp [Target.region, Target.chunk] at hhi ⊢; omega⟩

theorem chunks_disjoint (t : Target) {i j : Nat} (hij : i < j) :
    (t.chunk i).Disjoint (t.chunk j) := by
  intro a p hi hj
  have hend : stop t.len t.stride i ≤ (i + 1) * t.stride := by
    simp only [stop, Nat.add_mul, Nat.one_mul]; split <;> omega
  have h := Nat.mul_le_mul_right t.width (Nat.le_trans hend (Nat.mul_le_mul_right t.stride hij))
  have h1 := hi.2.2
  have h2 := hj.2.1
  simp only [Target.chunk] at h1 h2
  omega

/-- Different output bindings may be subviews of the same allocation. -/
theorem outputs_disjoint {t u : Target} (h : t.region.Disjoint u.region) (i j : Nat) :
    (t.chunk i).Disjoint (u.chunk j) :=
  fun a p ht hu => h a p (chunk_within ht) (chunk_within hu)

theorem capture_disjoint {t : Target} {read : Region} (h : t.region.Disjoint read) (i : Nat) :
    (t.chunk i).Disjoint read :=
  fun a p ht hr => h a p (chunk_within ht) hr

/-- Splitting exclusive output views preserves the no-mutable-alias rule (§11.6).
    A mutable grant is identified by its binding position and logical chunk index.
    Read captures may overlap each other. The parent grants are suspended during
    the split; only the derived grants and shared reads are available to workers. -/
theorem parallel_no_mutable_alias
    {bindings : Nat} (target : Fin bindings → Target) (reads : Region → Prop)
    (exclusive : ∀ b c, b ≠ c → (target b).region.Disjoint (target c).region)
    (shared : ∀ b r, reads r → (target b).region.Disjoint r)
    {b : Fin bindings} {i alloc offset : Nat}
    (writable : ((target b).chunk i).Contains alloc offset) :
    (∀ c j, ((target c).chunk j).Contains alloc offset → b = c ∧ i = j) ∧
    (∀ r, reads r → ¬ r.Contains alloc offset) := by
  constructor
  · intro c j other
    by_cases same : b = c
    · subst c
      refine ⟨rfl, ?_⟩
      rcases Nat.lt_trichotomy i j with lt | eq | gt
      · exact False.elim (chunks_disjoint (target b) lt alloc offset writable other)
      · exact eq
      · exact False.elim (chunks_disjoint (target b) gt alloc offset other writable)
    · exact False.elim (outputs_disjoint (exclusive b c same) i j alloc offset writable other)
  · intro r hr
    exact capture_disjoint (shared b r hr) i alloc offset writable

end BunnyHopper.Parallel
