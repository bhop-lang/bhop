import Std

/-!
# Kernel Tile Transfer Bounds (Spec §12.5)

Formalizes the whole-rectangle tile transfer precondition used identically across
the C, native CPU, Metal, and PTX backends:

1. `rectangleFits`: On mathematical natural numbers, checking the last element
   of a nonempty rectangle is equivalent to checking every element.
2. `transferFitsU64`: Fixed-width 64-bit unsigned precondition handling empty
   rectangles, transposed orientation (`load_t_or`), unsigned multiply/add
   overflow, and slice length.
3. `transferFitsSplit32`: The exact division-free 32-bit split formula emitted
   by the Metal backend (`_bhop_tile_bounds_ok` in `msl_emit.c`).
4. `transferFitsU64_iff_pointwise`: Proves `transferFitsU64` holds iff every
   touched memory element `(r, c)` in the active rectangle has a representable
   64-bit address strictly below `sliceLen`.
5. `transferFitsSplit32_eq`: Proves `transferFitsSplit32 = transferFitsU64` for
   all 64-bit inputs and tile dimensions `M, N ≤ 16`.
-/

namespace BunnyHopper.KernelTile

def u64Max : Nat := 2 ^ 64 - 1
def u64Mod : Nat := 2 ^ 64
def u32Mod : Nat := 2 ^ 32

def address (base stride row col : Nat) : Nat := base + row * stride + col

theorem rectangleFits (base stride lastRow lastCol limit : Nat) :
    address base stride lastRow lastCol < limit ↔
    ∀ r ≤ lastRow, ∀ c ≤ lastCol, address base stride r c < limit := by
  constructor
  · intro h r hr c hc
    have hm := Nat.mul_le_mul_right stride hr
    unfold address at *
    omega
  · intro h
    exact h lastRow (Nat.le_refl _) lastCol (Nat.le_refl _)

/-- Parameters of a cooperative tile memory transfer (`load`, `load_or`,
`load_t_or`, `store`, `store_bounds`). -/
structure TileTransfer where
  rows       : Nat
  cols       : Nat
  transposed : Bool
  offset     : UInt64
  stride     : UInt64
  validRows  : UInt64
  validCols  : UInt64
  sliceLen   : UInt64
  deriving Repr, DecidableEq

/-- Logical memory row/column dimensions of the tile (swapped when transposed). -/
def memRows (t : TileTransfer) : Nat := if t.transposed then t.cols else t.rows
def memCols (t : TileTransfer) : Nat := if t.transposed then t.rows else t.cols

/-- Active rectangle dimensions in memory coordinates. -/
def activeRows (t : TileTransfer) : Nat := min (memRows t) t.validRows.toNat
def activeCols (t : TileTransfer) : Nat := min (memCols t) t.validCols.toNat

/-- Executable whole-rectangle precondition with explicit 64-bit overflow checks
(mirrors `cgen.c`, `bhop_rt.c`, and `ptx_emit.c`). -/
def transferFitsU64 (t : TileTransfer) : Bool :=
  let ar := activeRows t
  let ac := activeCols t
  if ar == 0 || ac == 0 then
    true
  else
    let rlast := ar - 1
    let clast := ac - 1
    let rspan := rlast * t.stride.toNat
    if rspan ≥ u64Mod then false
    else
      let lastOff := rspan + clast
      if lastOff ≥ u64Mod then false
      else
        let lastIdx := t.offset.toNat + lastOff
        if lastIdx ≥ u64Mod then false
        else decide (lastIdx < t.sliceLen.toNat)

/-- Exact division-free 32-bit split precondition emitted in MSL
(`_bhop_tile_bounds_ok` in `bootstrap/src/msl_emit.c`). -/
def transferFitsSplit32 (t : TileTransfer) : Bool :=
  let ar := activeRows t
  let ac := activeCols t
  if ar == 0 || ac == 0 then
    true
  else
    let rlast := ar - 1
    let s := t.stride.toNat
    let hi := rlast * (s / u32Mod)
    if hi ≥ u32Mod then false
    else
      let lo := rlast * (s % u32Mod)
      let hiSh := hi * u32Mod
      if hiSh > u64Max - lo then false
      else
        let rspan := hiSh + lo
        let clast := ac - 1
        if rspan > u64Max - clast then false
        else
          let lastOff := rspan + clast
          if t.offset.toNat > u64Max - lastOff then false
          else decide (t.offset.toNat + lastOff < t.sliceLen.toNat)

/-- Pointwise safety predicate: every touched element in the active rectangle
has an exact mathematical address that fits in `UInt64` and is `< sliceLen`. -/
def PointwiseSafe (t : TileTransfer) : Prop :=
  ∀ r < activeRows t, ∀ c < activeCols t,
    address t.offset.toNat t.stride.toNat r c < t.sliceLen.toNat ∧
    address t.offset.toNat t.stride.toNat r c < u64Mod

theorem transferFitsU64_iff_pointwise (t : TileTransfer) :
    transferFitsU64 t = true ↔ PointwiseSafe t := by
  unfold transferFitsU64 PointwiseSafe
  by_cases hempty : activeRows t = 0 ∨ activeCols t = 0
  · have hcond : (activeRows t == 0 || activeCols t == 0) = true := by
      rcases hempty with h | h <;> simp [h]
    simp only [hcond, ↓reduceIte]
    constructor
    · intro _ r hr c hc
      rcases hempty with h | h <;> omega
    · intro _; trivial
  · have har : activeRows t ≠ 0 := fun h => hempty (Or.inl h)
    have hac : activeCols t ≠ 0 := fun h => hempty (Or.inr h)
    have hcond : (activeRows t == 0 || activeCols t == 0) = false := by
      simp [har, hac]
    simp only [hcond, Bool.false_eq_true, ↓reduceIte]
    constructor
    · intro h
      split at h
      · contradiction
      · rename_i h1
        split at h
        · contradiction
        · rename_i h2
          split at h
          · contradiction
          · rename_i h3
            have h4 : t.offset.toNat + ((activeRows t - 1) * t.stride.toNat + (activeCols t - 1)) < t.sliceLen.toNat :=
              of_decide_eq_true h
            have hlim : address t.offset.toNat t.stride.toNat (activeRows t - 1) (activeCols t - 1) < t.sliceLen.toNat := by
              unfold address; omega
            have hu64 : address t.offset.toNat t.stride.toNat (activeRows t - 1) (activeCols t - 1) < u64Mod := by
              unfold address; omega
            intro r hr c hc
            have hle_r : r ≤ activeRows t - 1 := by omega
            have hle_c : c ≤ activeCols t - 1 := by omega
            exact ⟨(rectangleFits _ _ _ _ _).mp hlim r hle_r c hle_c,
                   (rectangleFits _ _ _ _ _).mp hu64 r hle_r c hle_c⟩
    · intro h
      have hlast := h (activeRows t - 1) (by omega) (activeCols t - 1) (by omega)
      unfold address at hlast
      obtain ⟨hlt_len, hlt_u64⟩ := hlast
      have h1 : ¬((activeRows t - 1) * t.stride.toNat ≥ u64Mod) := by omega
      have h2 : ¬((activeRows t - 1) * t.stride.toNat + (activeCols t - 1) ≥ u64Mod) := by omega
      have h3 : ¬(t.offset.toNat + ((activeRows t - 1) * t.stride.toNat + (activeCols t - 1)) ≥ u64Mod) := by omega
      simp only [h1, h2, h3, ↓reduceIte]
      exact decide_eq_true (by omega)

/-- Equivalence of Metal's division-free 32-bit split check with `transferFitsU64`
for all tiles with `activeRows t ≤ 2^32` (always true for cooperative tiles `M, N ≤ 16`). -/
theorem transferFitsSplit32_eq (t : TileTransfer) (hrows : activeRows t ≤ u32Mod) :
    transferFitsSplit32 t = transferFitsU64 t := by
  unfold transferFitsSplit32 transferFitsU64
  by_cases hempty : activeRows t = 0 ∨ activeCols t = 0
  · have hcond : (activeRows t == 0 || activeCols t == 0) = true := by
      rcases hempty with h | h <;> simp [h]
    simp [hcond]
  · have har : activeRows t ≠ 0 := fun h => hempty (Or.inl h)
    have hac : activeCols t ≠ 0 := fun h => hempty (Or.inr h)
    have hcond : (activeRows t == 0 || activeCols t == 0) = false := by
      simp [har, hac]
    simp only [hcond, Bool.false_eq_true, ↓reduceIte]
    let rlast := activeRows t - 1
    let clast := activeCols t - 1
    let s := t.stride.toNat
    have hrlast_lt : rlast < u32Mod := by omega
    have hs_decomp : s = (s / u32Mod) * u32Mod + s % u32Mod := by
      have h := Nat.div_add_mod s u32Mod
      rw [Nat.mul_comm] at h
      exact h.symm
    have hrspan_eq : rlast * s = rlast * (s / u32Mod) * u32Mod + rlast * (s % u32Mod) := by
      calc rlast * s
          = rlast * ((s / u32Mod) * u32Mod + s % u32Mod) := by rw [← hs_decomp]
        _ = rlast * ((s / u32Mod) * u32Mod) + rlast * (s % u32Mod) := Nat.mul_add _ _ _
        _ = rlast * (s / u32Mod) * u32Mod + rlast * (s % u32Mod) := by rw [Nat.mul_assoc]
    have hlo_lt : rlast * (s % u32Mod) < u64Mod := by
      have hmod : s % u32Mod < u32Mod := Nat.mod_lt s (by unfold u32Mod; omega)
      have hprod : rlast * (s % u32Mod) < u32Mod * u32Mod :=
        Nat.mul_lt_mul_of_lt_of_lt hrlast_lt hmod
      have hu64 : u32Mod * u32Mod = u64Mod := by unfold u32Mod u64Mod; decide
      omega
    have hu64_max : u64Max + 1 = u64Mod := by unfold u64Max u64Mod; decide
    have hu32_sq : u32Mod * u32Mod = u64Mod := by unfold u32Mod u64Mod; decide
    have hrspan_eq' : (activeRows t - 1) * t.stride.toNat =
        (activeRows t - 1) * (t.stride.toNat / u32Mod) * u32Mod + (activeRows t - 1) * (t.stride.toNat % u32Mod) :=
      hrspan_eq
    have hlo_lt' : (activeRows t - 1) * (t.stride.toNat % u32Mod) < u64Mod := hlo_lt
    by_cases hhi : (activeRows t - 1) * (t.stride.toNat / u32Mod) ≥ u32Mod
    · have hge : (activeRows t - 1) * t.stride.toNat ≥ u64Mod := by
        have h1 : (activeRows t - 1) * (t.stride.toNat / u32Mod) * u32Mod ≥ u32Mod * u32Mod :=
          Nat.mul_le_mul_right u32Mod hhi
        omega
      simp only [hhi, hge, ↓reduceIte]
    · simp only [hhi, ↓reduceIte]
      by_cases hsum : (activeRows t - 1) * (t.stride.toNat / u32Mod) * u32Mod > u64Max - (activeRows t - 1) * (t.stride.toNat % u32Mod)
      · have hge : (activeRows t - 1) * t.stride.toNat ≥ u64Mod := by omega
        simp only [hsum, hge, ↓reduceIte]
      · have hlt : ¬((activeRows t - 1) * t.stride.toNat ≥ u64Mod) := by omega
        simp only [hsum, hlt, ↓reduceIte]
        have hclast_le : activeCols t - 1 ≤ u64Max := by
          have : activeCols t ≤ t.validCols.toNat := Nat.min_le_right _ _
          have : t.validCols.toNat < u64Mod := t.validCols.toNat_lt_size
          omega
        by_cases h2 : (activeRows t - 1) * (t.stride.toNat / u32Mod) * u32Mod + (activeRows t - 1) * (t.stride.toNat % u32Mod) > u64Max - (activeCols t - 1)
        · have h2' : (activeRows t - 1) * t.stride.toNat + (activeCols t - 1) ≥ u64Mod := by omega
          simp only [h2, h2', ↓reduceIte]
        · have h2' : ¬((activeRows t - 1) * t.stride.toNat + (activeCols t - 1) ≥ u64Mod) := by omega
          simp only [h2, h2', ↓reduceIte]
          by_cases h3 : t.offset.toNat > u64Max - ((activeRows t - 1) * (t.stride.toNat / u32Mod) * u32Mod + (activeRows t - 1) * (t.stride.toNat % u32Mod) + (activeCols t - 1))
          · have h3' : t.offset.toNat + ((activeRows t - 1) * t.stride.toNat + (activeCols t - 1)) ≥ u64Mod := by omega
            simp only [h3, h3', ↓reduceIte]
          · have h3' : ¬(t.offset.toNat + ((activeRows t - 1) * t.stride.toNat + (activeCols t - 1)) ≥ u64Mod) := by omega
            simp only [h3, h3', ↓reduceIte]
            rw [← hrspan_eq']

end BunnyHopper.KernelTile
