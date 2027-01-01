import BunnyHopper.CoreO.ProjectedBlock

/-! Read loans and read reborrows preserve the actual borrowed value, not
just the validity of the path. In particular, the static freeze mask must
track reference indices when a nested scope prepends new reference fields. -/
namespace BunnyHopper.CoreO.Projected

private theorem separate_indices {H v Λ} {i j : Nat} {l r : Loan} (valid : Valid H v Λ)
    (hi : Λ[i]? = some l) (hj : Λ[j]? = some r) (ne : i ≠ j) (writer : r.isMut = true) :
    r.place.overlap l.place = false := by
  obtain ⟨bi, rfl⟩ := List.getElem?_eq_some_iff.mp hi
  obtain ⟨bj, rfl⟩ := List.getElem?_eq_some_iff.mp hj
  have pairs := List.pairwise_iff_getElem.mp valid.exclusive
  rcases Nat.lt_or_gt_of_ne ne with lt | gt
  · rw [Place.overlap_symm]; exact pairs i j bi bj lt (.inr writer)
  · exact pairs j i bj bi gt (.inl writer)

theorem read_stable {H v Λ wr d frozen body i l v'} (valid : Valid H v Λ)
    (slotAt : Λ[i]? = some l) (readOnly : l.isMut = false ∨ i ∈ frozen)
    (accepted : check wr d Λ frozen body = true)
    (ran : run H v (Λ.map Loan.place) body = .ok v') :
    get H v' (route l.place) = get H v (route l.place) := by
  induction body generalizing v v' Λ d frozen i with
  | done => rw [Result.ok.inj ran]
  | read => rw [run] at ran; split at ran <;> simp_all
  | seq a b ia ib =>
    simp only [check, Bool.and_eq_true] at accepted
    rw [run] at ran
    cases first : run H v (Λ.map Loan.place) a with
    | trap | stuck => simp [first] at ran
    | ok mid =>
      rw [first] at ran
      have safe := block_sound valid accepted.1
      rw [first] at safe
      cases safe with
      | ok vm =>
        exact (ib vm slotAt readOnly accepted.2 ran).trans
          (ia valid slotAt readOnly accepted.1 first)
  | scope fs body ih =>
    simp only [check] at accepted
    cases acq : capture wr (d+1) Λ fs with
    | none => simp [acq] at accepted
    | some ls =>
      rw [acq] at accepted
      rw [run] at ran; split at ran
      · rename_i present
        simp only [List.all_eq_true, Option.isSome_iff_exists] at present
        rw [← capture_refs acq] at ran
        have index : ls[i + fs.length]? = some l := by
          rw [capture_layout acq, List.getElem?_append_right (by simp)]
          simpa using slotAt
        exact ih (capture_valid valid acq present) index
          (readOnly.imp_right (fun m => List.mem_map_of_mem (f := (· + fs.length)) m)) accepted ran
      · contradiction
  | write j w =>
    cases hj : Λ[j]? with
    | none => simp [check, hj] at accepted
    | some r =>
      simp [check, hj] at accepted
      have ne : i ≠ j := by
        intro eq; subst j
        rw [slotAt] at hj; cases hj
        simp [accepted.1, accepted.2] at readOnly
      obtain ⟨mid, step, _, _, _⟩ := valid.store_ref (List.mem_of_getElem? hj) accepted.1 w
      simp [run, List.getElem?_map, hj, step] at ran
      subst v'
      apply disjoint_write H step
      rw [overlap_route]; exact separate_indices valid slotAt hj ne accepted.1
  | replace p w =>
    simp [check] at accepted
    rw [run] at ran
    split at ran
    · contradiction
    · split at ran
      · contradiction
      · rename_i mid step
        cases ran
        apply disjoint_write H step
        rw [overlap_route, Place.overlap_symm]
        exact LoanStack.permits_iff.mp accepted.2 l (List.mem_of_getElem? slotAt) (.inl rfl)
  | reborrow j excl body ih =>
    simp only [check] at accepted
    split at accepted
    · contradiction
    · apply ih valid slotAt _ (Bool.and_eq_true_iff.mp accepted).2 ran
      split
      · exact readOnly
      · exact readOnly.imp_right (List.mem_cons_of_mem _)

/-- Even a mutable parent cannot change while it is reborrowed for reading. -/
theorem read_reborrow_stable {H v Λ wr d frozen body i l v'} (valid : Valid H v Λ)
    (slotAt : Λ[i]? = some l)
    (accepted : check wr d Λ frozen (.reborrow i false body) = true)
    (ran : run H v (Λ.map Loan.place) (.reborrow i false body) = .ok v') :
    get H v' (route l.place) = get H v (route l.place) := by
  simp [check, slotAt] at accepted
  exact read_stable valid slotAt (.inr (List.mem_cons_self ..)) accepted ran

end BunnyHopper.CoreO.Projected
