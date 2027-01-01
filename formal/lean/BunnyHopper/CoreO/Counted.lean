import BunnyHopper.CoreO.HandleAccounting

/-! Sequential reference counting. `H` fixes immutable payloads for all
addresses, including future and retired ones. Only addresses in `live` may
be read. `roots` is a multiset of strong handles outside these payloads,
including handles awaiting destruction. Loans are never roots. -/
namespace BunnyHopper.CoreO.Projected.Counted

def children (H : Pool) (a : Nat) := handles (H a)

structure Heap where
  roots : List Nat
  live : List Nat
  retired : List Nat
  rc : Nat → Nat

def empty : Heap := ⟨[], [], [], fun _ => 0⟩

structure Good (H : Pool) (s : Heap) : Prop where
  unique : (s.live ++ s.retired).Nodup
  positive : ∀ a, a ∈ s.live ↔ 0 < s.rc a
  exactCount : ∀ a, s.rc a = s.roots.count a + (s.live.flatMap (children H)).count a

private def inc (rc : Nat → Nat) (a b : Nat) := rc b + if a == b then 1 else 0
private def dec (rc : Nat → Nat) (a b : Nat) := rc b - if a == b then 1 else 0

/-- Allocation moves existing handles into a new immutable payload. On the
    final release those handles move back to the destruction queue. No count
    is lost, even when a payload contains two handles to one allocation. -/
inductive Step (H : Pool) : Heap → Heap → Prop where
  | order {r r' l l' : List Nat} {d c} : r.Perm r' → l.Perm l' → Step H ⟨r,l,d,c⟩ ⟨r',l',d,c⟩
  | alloc {a r l d c} : a ∉ l ++ d →
      Step H ⟨children H a ++ r,l,d,c⟩ ⟨a :: r,a :: l,d,inc c a⟩
  | copy {a r l d c} : a ∈ r → Step H ⟨r,l,d,c⟩ ⟨a :: r,l,d,inc c a⟩
  | release {a r l d c} : 1 < c a → Step H ⟨a :: r,l,d,c⟩ ⟨r,l,d,dec c a⟩
  | final {a r l d c} : c a = 1 →
      Step H ⟨a :: r,a :: l,d,c⟩ ⟨children H a ++ r,l,a :: d,dec c a⟩

theorem Good.root {H s a} (ok : Good H s) (h : a ∈ s.roots) : a ∈ s.live := by
  rw [ok.positive, ok.exactCount]
  exact Nat.add_pos_left (List.count_pos_iff.mpr h) _

theorem Good.child {H s a b} (ok : Good H s) (ha : a ∈ s.live)
    (hb : b ∈ children H a) : b ∈ s.live := by
  rw [ok.positive, ok.exactCount]
  exact Nat.add_pos_right _ (List.count_pos_iff.mpr (List.mem_flatMap.mpr ⟨a, ha, hb⟩))

theorem preserve {H s t} (ok : Good H s) (step : Step H s t) : Good H t := by
  cases step with
  | order pr pl =>
    refine ⟨(pl.append_right _).nodup_iff.mp ok.unique, fun a =>
      pl.mem_iff.symm.trans (ok.positive a), ?_⟩
    intro b
    simpa only [pr.count_eq, (pl.flatMap_right (children H)).count_eq] using ok.exactCount b
  | @alloc a r l d c fresh =>
    refine ⟨List.nodup_cons.mpr ⟨fresh, ok.unique⟩, ?_, ?_⟩
    · intro b; by_cases eq : a = b
      · subst b; simp [inc]
      · simpa [inc, eq, Ne.symm eq] using ok.positive b
    · intro b
      have bal := ok.exactCount b
      simp only [inc, List.flatMap_cons, List.count_append, List.count_cons] at bal ⊢
      omega
  | @copy a r l d c src =>
    refine ⟨ok.unique, ?_, ?_⟩
    · intro b; by_cases eq : a = b
      · subst b; have live : a ∈ l := ok.root src; simp [inc, live]
      · simpa [inc, eq] using ok.positive b
    · intro b; have bal := ok.exactCount b
      simp only [inc, List.count_cons] at bal ⊢; omega
  | @release a r l d c many =>
    refine ⟨ok.unique, ?_, ?_⟩
    · intro b; by_cases eq : a = b
      · subst b; have live : a ∈ l := (ok.positive a).mpr (by change 0 < c a; omega)
        simp [dec, live]; omega
      · simpa [dec, eq] using ok.positive b
    · intro b; have bal := ok.exactCount b
      simp only [dec, List.count_cons] at bal ⊢; omega
  | @final a r l d c last =>
    have uniq : (a :: (l ++ d)).Nodup := ok.unique
    refine ⟨List.perm_middle.nodup_iff.mpr uniq, ?_, ?_⟩
    · intro b; by_cases eq : a = b
      · subst b
        have gone : a ∉ l := fun h => (List.nodup_cons.mp uniq).1 (List.mem_append_left _ h)
        simp [dec, last, gone]
      · simpa [dec, eq, Ne.symm eq] using ok.positive b
    · intro b; have bal := ok.exactCount b
      simp only [dec, List.flatMap_cons, List.count_append, List.count_cons] at bal ⊢
      omega

inductive Reachable (H : Pool) : Heap → Prop where
  | start : Reachable H empty
  | next {s t} : Reachable H s → Step H s t → Reachable H t

theorem Reachable.good {H s} (r : Reachable H s) : Good H s := by
  induction r with
  | start => constructor <;> simp [empty]
  | next _ step ih => exact preserve ih step

/-- `retired` is a drop log, not a set: a duplicate would be a double free. -/
theorem drop_once {H s} (r : Reachable H s) :
    s.retired.Nodup ∧ ∀ a ∈ s.retired, s.rc a = 0 := by
  have nd := List.nodup_append.mp r.good.unique
  refine ⟨nd.2.1, ?_⟩
  intro a ha
  have dead : a ∉ s.live := fun m => nd.2.2 _ m _ ha rfl
  exact Nat.eq_zero_of_not_pos (fun p => dead ((r.good.positive a).mpr p))

/-- Release of a real root always progresses. The unique last handle
    retires its cell; all other releases preserve the live list. -/
theorem release_progress {H s a} (r : Reachable H s) (m : a ∈ s.roots) :
    ∃ t, Reachable H t ∧ (∃ u, Step H s u ∧ Step H u t) ∧
      t.rc a + 1 = s.rc a ∧ (a ∈ t.retired ↔ s.rc a = 1) ∧
      (∀ b, b ≠ a → t.rc b = s.rc b) ∧
      (∀ b, (s.roots.erase a).count b ≤ t.roots.count b) ∧
      (t.live.length < s.live.length ∨
        (t.live.length = s.live.length ∧ t.roots.length < s.roots.length)) := by
  have live := r.good.root m
  have pos := (r.good.positive a).mp live
  have perm : Step H s _ := .order (List.perm_cons_erase m) (List.perm_cons_erase live)
  have order := r.next perm
  have ls := (List.perm_cons_erase live).length_eq
  have rs := (List.perm_cons_erase m).length_eq
  simp only [List.length_cons] at ls rs
  have neq : ∀ b, b ≠ a → dec s.rc a b = s.rc b := by
    intro b ne; simp [dec, Ne.symm ne]
  by_cases last : s.rc a = 1
  · refine ⟨_, order.next (.final last), ⟨_, perm, .final last⟩,
      by simp [dec, last], by simp [last], neq, ?_, .inl ?_⟩
    · intro b; simp [List.count_append]
    · change (s.live.erase a).length < s.live.length; omega
  · have still : a ∉ s.retired := fun h => (List.nodup_append.mp r.good.unique).2.2 _ live _ h rfl
    have many : 1 < s.rc a := by omega
    refine ⟨_, order.next (.release many), ⟨_, perm, .release many⟩,
      by simp [dec]; omega, by simp [still, last], neq, fun _ => Nat.le_refl _, .inr ⟨ls.symm, ?_⟩⟩
    change (s.roots.erase a).length < s.roots.length; omega

/-- Each shared edge actually visited by a read must have a positive count,
    including edges reached through an arbitrary chain of immutable payloads. -/
def backed (H : Pool) (s : Heap) : Obj → Path → Prop
  | _, [] => True
  | .handle a, .shared :: p => 0 < s.rc a ∧ backed H s (H a) p
  | .node k xs, b :: p => ∃ i v, slot k b = some i ∧ xs[i]? = some v ∧ backed H s v p
  | _, _ => False

theorem read_backed {H s v p w} (ok : Good H s)
    (owned : ∀ a ∈ handles v, a ∈ s.live) (read : get H v p = some w) : backed H s v p := by
  induction p generalizing v with
  | nil => trivial
  | cons b p ih =>
    cases v with
    | scalar => contradiction
    | handle a =>
      cases b <;> try contradiction
      have live := owned a (by simp [handles])
      exact ⟨(ok.positive a).mp live, ih (fun _ m => ok.child live m) read⟩
    | node k xs =>
      simp only [get, Option.bind_eq_bind, Option.bind_eq_some_iff] at read
      obtain ⟨i, hi, y, hy, rest⟩ := read
      rw [backed]
      refine ⟨i, y, hi, hy, ih ?_ rest⟩
      intro a ha; apply owned
      rw [handles]; exact List.mem_flatMap.mpr ⟨y, List.mem_of_getElem? hy, ha⟩

theorem loan_backed {H s v Λ l} (r : Reachable H s) (valid : Valid H v Λ)
    (roots : ∀ a, strong v a ≤ s.roots.count a) (m : l ∈ Λ) : backed H s v (route l.place) := by
  obtain ⟨w, hw⟩ := valid.live _ m
  apply read_backed r.good _ hw
  intro a ha
  exact r.good.root (List.count_pos_iff.mp (Nat.lt_of_lt_of_le (List.count_pos_iff.mpr ha) (roots a)))

/-- No subset of the live graph is a self-sustaining cycle: every nonempty
    subset has a member with no incoming edge from that subset. -/
private def Acyclic (H : Pool) (l : List Nat) :=
  ∀ P : Nat → Prop, (∃ a ∈ l, P a) →
    ∃ a ∈ l, P a ∧ ∀ b ∈ l, P b → a ∉ children H b

private theorem Acyclic.sub {H l l'} (h : Acyclic H l) (sub : ∀ a ∈ l', a ∈ l) :
    Acyclic H l' := by
  rintro P ⟨a, ha, pa⟩
  obtain ⟨b, _, ⟨hb, pb⟩, src⟩ := h (fun x => x ∈ l' ∧ P x) ⟨a, sub _ ha, ha, pa⟩
  exact ⟨b, hb, pb, fun c hc pc => src _ (sub _ hc) ⟨hc, pc⟩⟩

private theorem acyclic {H s} (r : Reachable H s) : Acyclic H s.live := by
  induction r with
  | start => simp [Acyclic, empty]
  | next prev step ih =>
    cases step with
    | order _ perm => exact ih.sub (fun _ m => perm.mem_iff.mpr m)
    | copy | release => exact ih
    | final => exact ih.sub (fun _ m => List.mem_cons_of_mem _ m)
    | @alloc a r l d c fresh =>
      have absent : a ∉ l := fun m => fresh (List.mem_append_left _ m)
      rintro P ⟨b, hb, pb⟩
      by_cases pa : P a
      · refine ⟨a, List.mem_cons_self .., pa, ?_⟩
        intro x hx _ edge
        rcases List.mem_cons.mp hx with rfl | old
        · exact absent (prev.good.root (List.mem_append_left _ edge))
        · exact absent (prev.good.child old edge)
      · have old : b ∈ l := (List.mem_cons.mp hb).resolve_left (fun eq => pa (eq ▸ pb))
        obtain ⟨x, hx, px, src⟩ := ih P ⟨b, old, pb⟩
        refine ⟨x, List.mem_cons_of_mem _ hx, px, ?_⟩
        intro y hy py
        exact src y ((List.mem_cons.mp hy).resolve_left (fun eq => pa (eq ▸ py))) py

theorem no_leak {H s} (r : Reachable H s) (done : s.roots = []) : s.live = [] := by
  apply Classical.byContradiction
  intro remaining
  obtain ⟨a, ha, _, src⟩ := acyclic r (fun _ => True) (by
    cases h : s.live with
    | nil => contradiction
    | cons x xs => exact ⟨x, List.mem_cons_self .., trivial⟩)
  have pos := (r.good.positive a).mp ha
  rw [r.good.exactCount, done, List.count_nil, Nat.zero_add] at pos
  obtain ⟨b, hb, edge⟩ := List.mem_flatMap.mp (List.count_pos_iff.mp pos)
  exact src _ hb trivial edge

inductive Releases (H : Pool) : Heap → Heap → Prop where
  | done {s} : Releases H s s
  | more {s u t z a} : Step H s u → Step H u t → t.rc a + 1 = s.rc a →
      (∀ b, b ≠ a → t.rc b = s.rc b) → Releases H t z → Releases H s z

/-- Finite teardown, including destruction cascades from nested handles.
    Last release can grow the queue, but strictly decreases live cells. -/
theorem drain {H s} (r : Reachable H s) :
    ∃ z, Releases H s z ∧ Reachable H z ∧ z.roots = [] ∧ z.live = [] ∧ z.retired.Nodup := by
  cases h : s.roots with
  | nil => exact ⟨s, .done, r, h, no_leak r h, (drop_once r).1⟩
  | cons a rest =>
    obtain ⟨t, rt, ⟨u, first, second⟩, less, _, other, _, smaller⟩ :=
      release_progress (a := a) r (by simp [h])
    obtain ⟨z, more, post⟩ := drain rt
    exact ⟨z, .more first second less other more, post⟩
termination_by (s.live.length, s.roots.length)
decreasing_by
  rcases smaller with lt | ⟨eq, lt⟩
  · exact Prod.Lex.left _ _ lt
  · rw [eq]; exact Prod.Lex.right _ lt

/-- No transition can silently lose an allocation or remove an entry from
    the retirement log. Combined with drain and drop_once this gives exact
    retirement of each formerly live cell, not merely an empty live list. -/
theorem Step.accounted {H s t} (step : Step H s t) (a : Nat)
    (old : a ∈ s.live ∨ a ∈ s.retired) : a ∈ t.live ∨ a ∈ t.retired := by
  cases step with
  | order _ perm => exact old.imp_left perm.mem_iff.mp
  | copy | release => exact old
  | alloc => exact old.imp_left (List.mem_cons_of_mem _)
  | final => simp only [List.mem_cons] at old ⊢; grind

theorem drain_exact {H s} (r : Reachable H s) :
    ∃ z, Releases H s z ∧ Reachable H z ∧ z.roots = [] ∧ z.live = [] ∧
      z.retired.Nodup ∧ ∀ a ∈ s.live, a ∈ z.retired ∧ z.rc a = 0 := by
  obtain ⟨z, path, rz, roots, live, nd⟩ := drain r
  refine ⟨z, path, rz, roots, live, nd, ?_⟩
  intro a ha
  have follow : ∀ {u t}, Releases H u t → a ∈ u.live ∨ a ∈ u.retired →
      a ∈ t.live ∨ a ∈ t.retired := by
    intro u t steps
    induction steps with
    | done => exact id
    | more first second _ _ _ ih => exact fun m => ih (second.accounted a (first.accounted a m))
  have gone := (follow path (.inl ha)).resolve_left (by simp [live])
  exact ⟨gone, (drop_once rz).2 _ gone⟩

/-- Copying into an empty destination is a retain, not a new allocation.
    An owning handle is required at the source, not a raw address. -/
theorem copy_frame {H s v v' Λ src dst a} (r : Reachable H s) (valid : Valid H v Λ)
    (roots : ∀ b, strong v b ≤ s.roots.count b)
    (owned : Projection.shared ∉ route src) (source : get H v (route src) = some (.handle a))
    (blank : get H v (route dst) = some (.scalar 0))
    (allowed : Λ.permits dst true = true)
    (step : put v (route dst) (.handle a) = some v') :
    ∃ t, Step H s t ∧ Reachable H t ∧ t.rc a = s.rc a + 1 ∧
      (∀ b, strong v' b ≤ t.roots.count b) ∧ Valid H v' Λ := by
  have srcMem := List.count_pos_iff.mp (Nat.lt_of_lt_of_le (handle_live owned source) (roots a))
  have copy : Step H s _ := .copy srcMem
  refine ⟨_, copy, r.next copy, by simp [inc], ?_, valid.replace allowed step⟩
  intro b
  have h := put_balance blank step b
  have enough := roots b
  simp only [strong, handles, List.count_cons, List.count_nil] at h enough ⊢
  omega

/-- An allowed release in the projected frame is implemented by a real
    decrement. Ownership accounting still covers every remaining loan. -/
theorem release_frame {H s v v' Λ q a} (r : Reachable H s) (valid : Valid H v Λ)
    (roots : ∀ b, strong v b ≤ s.roots.count b)
    (src : get H v (route q) = some (.handle a)) (allowed : Λ.permits q true = true)
    (step : put v (route q) (.scalar 0) = some v') :
    ∃ t, Reachable H t ∧ (∃ u, Step H s u ∧ Step H u t) ∧ t.rc a + 1 = s.rc a ∧
      (∀ b, strong v' b ≤ t.roots.count b) ∧ ∀ l ∈ Λ, backed H t v' (route l.place) := by
  have balance := put_balance src step
  have pos : 0 < strong v a := by
    have h := balance a
    simp only [strong, handles, List.count_cons_self, List.count_nil] at h ⊢; omega
  obtain ⟨t, rt, path, less, _, _, bound, _⟩ := release_progress r
    (List.count_pos_iff.mp (Nat.lt_of_lt_of_le pos (roots a)))
  have cover : ∀ b, strong v' b ≤ t.roots.count b := by
    intro b
    apply Nat.le_trans _ (bound b)
    have h := balance b
    have enough := roots b
    simp only [strong, handles, List.count_cons, List.count_nil, List.count_erase] at h enough ⊢
    omega
  exact ⟨t, rt, path, less, cover, fun _ m => loan_backed rt (valid.replace allowed step) cover m⟩

end BunnyHopper.CoreO.Projected.Counted
