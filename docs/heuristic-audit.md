# Heuristic & Benchmark-Shaped Calibration Audit

Notes on hardcoded heuristic limits or benchmark-shaped patterns observed in `pkg/compiler/` during the x86-64 performance work, along with analysis-based replacements to consider.

## 1. `pkg/compiler/regalloc.bhop`

- **Lines 1105–1128 (`if (arm64)` remat overrides)**:
  - `if (f.slots[sr.slot as usize].size >= 4096)` (with `weights[r] >= 256`): disables `SlotAddr` rematerialization for large stack arrays. This is a proxy for "frame offset might exceed ARM64's 12-bit `ADD` immediate", not an actual frame-offset check.
    - *Proper fix*: compute frame layout (or an upper bound on stack offset) and disable rematerialization only when the actual resolved `slot_off` cannot be encoded in a single `ADD`/`SUB` immediate (and when `weights[r]` justifies holding a register over 2-instruction `ADD` materialization).
  - `if (blk_depth[bi] < 2 || blk.insts.len() < 4)` + `stores == 4` on a self-loop `.Ult`/`.Ule` latch: specifically targets 4x-unrolled byte-fill inner loops (e.g. `primes` / `subset-sum`) to keep a constant byte in a register.
    - *Proper fix*: cost-model constant rematerialization per target — keep a constant in a register when `materialize_cost * use_weight` beats the spill cost of the displaced register (which naturally handles 4x-unrolled byte stores without matching `stores == 4` or `blk_depth >= 2`).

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

## 3. `pkg/compiler/lir_opt.bhop`

- **Lines 157, 240, 352–358, 692 (`off >= -256 && off < 4096`, `imm < 4096`)**:
  - Encodes ARM64's 12-bit unsigned / 9-bit signed immediate limits directly in target-independent LIR passes (`AddImmOvf`, `Load`/`Store` offset folding).
  - *Proper fix*: parameterize by target immediate range (e.g. x86-64 supports full signed `i32` displacements and `imm32` ALU immediates) or fold unrestricted in LIR and legalize in each backend.

## 4. `pkg/compiler/lir_opt_cfg.bhop`

- **`if_conv_check_arm_ex` (line 29)**:
  - Hardcoded arm budget `max_n = if (allow_slot_load || prefer_selects) 6 else 3`.
  - *Proper fix*: estimate branch misprediction cost vs speculative execution cost of the arm instructions (latency/op count).
