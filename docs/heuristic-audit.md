# Heuristic & Benchmark-Shaped Calibration Audit

Notes on hardcoded heuristic limits or benchmark-shaped patterns observed in `pkg/compiler/` during the x86-64 performance work, along with analysis-based replacements to consider.

## 1. `pkg/compiler/regalloc.bhop` *(addressed)*

- Replaced the two benchmark-shaped `if (arm64)` remat overrides with:
  - Estimated `LirSlot` frame offsets (`off < 0 || off >= 4096`) instead of `slot.size >= 4096`.
  - Loop-weighted register-only constant use cost (`non_imm_weight >= 1024`) instead of matching `stores == 4` on a self-loop `.Ult`/`.Ule` latch.
  - Spill-to-remat fallback: if linear scan spills a promoted constant or slot address under high register pressure, it falls back to rematerialization instead of allocating a spill slot.

## 2. `pkg/compiler/lir_opt_vec.bhop`

- **`opt_vec_i32_min_3load` (line 792)**:
  - Pattern-matches the exact 3-load recurrence `best = min(best, dp[i][k] + dp[k+1][j] + dim[i] * dim[k+1] * dim[j+1])` (`matrix-chain`).
  - *Proper fix*: generalize into a standard SLP / loop-vectorizer reduction pass over affine-indexed `i32` loads + `Add`/`Mul`/`Min`/`Max` expression trees.
- **`opt_vec_i32_minmax` / `opt_vec_i32_minmax_down` (lines 124, 573)** and **`opt_vec_byte_count` (line 1270)**:
  - Separate hand-written loop matchers for forward/backward `a[j] = min/max(a[j], via + b[j])` (`floyd-warshall`, `knapsack`) and byte-equality counting (`primes`).
  - *Proper fix*: unify into a general affine loop vectorization framework (dependence distance check + vectorizable op legality + strip-mining).
- **`opt_simd_dot` (line 1)**:
  - Checks `f.codegen_limits.unroll != 4` and exact block instruction counts (`size == 6`, `size == 8`, `n == 2 || n == 3`).
  - *Proper fix*: match the dataflow DAG (induction variable + two affine loads + mul + add reduction) rather than exact block instruction counts.

## 3. `pkg/compiler/lir_opt.bhop` *(addressed)*

- Parameterized load/store displacement bounds (`mem_off_min`, `mem_off_max`) and overflow-checked immediate bounds (`alu_imm_min`, `alu_imm_max`) via `LirPipelineOptions`, using `[-2147483648, 2147483647]` on x86-64 and ARM64's `[-256, 4095]` / `[0, 4095]` on ARM64/ARM32.

## 4. `pkg/compiler/lir_opt_cfg.bhop`

- **`if_conv_check_arm_ex` (line 29)**:
  - Hardcoded arm budget `max_n = if (allow_slot_load || prefer_selects) 6 else 3`.
  - *Proper fix*: estimate branch misprediction cost vs speculative execution cost of the arm instructions (latency/op count).
