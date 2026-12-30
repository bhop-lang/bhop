# Agent Error Audit: BunnyHopper vs. C Compiler Authoring

*Baseline measurement: December 6 – December 30, 2026 (44 agent conversations)*

This report documents an empirical investigation of the compile-time and runtime mistakes made by AI coding agents while writing BunnyHopper (`.bhop`) compared to writing C (`.c`/`.h`) in the same compiler-authoring domain (`pkg/compiler/` vs. `bootstrap/` and `runtime/`).

The goal is twofold:
1. Identify the highest-leverage language, standard-library, diagnostic, and internal-API improvements (tracked in issues [#238](https://github.com/bhop-lang/bhop/issues/238), [#239](https://github.com/bhop-lang/bhop/issues/239), [#240](https://github.com/bhop-lang/bhop/issues/240), and [#241](https://github.com/bhop-lang/bhop/issues/241)).
2. Establish a **reproducible baseline** so we can re-run the exact same script after those improvements land and measure the impact.

---

## 1. Methodology & Reproducibility

All metrics in this report are produced by [`tools/analyze_transcript_errors.py`](../tools/analyze_transcript_errors.py).

### How mistakes are detected
- **Input:** Antigravity CLI conversation logs (`transcript_full.jsonl` when present, otherwise `transcript.jsonl`) under `~/.gemini/antigravity-cli/brain/*/.system_generated/logs/`.
- **Edit volume normalization:** Counts `edit_file` / `write_file` (and legacy `replace_file_content` / `write_to_file`) tool calls and replacement/content lines, bucketed into:
  - `c_compiler`: `.c`/`.h` files in `bootstrap/` and `runtime/` (excludes generated C files from `--backend=c` in `/tmp` or `build/cache`).
  - `bhop_compiler`: `.bhop` files in `pkg/compiler/`.
  - `bhop_all`: all `.bhop` files (excluding intentional negative test fixtures in `tests/conformance/` and `negative.bhop`).
- **Compile errors:** Parsed strictly from failed command outputs (`exit_code != 0`, `"Command exited with code N"`, or legacy pre-Dec-13 build `GENERIC` outputs where `exit_code` was not recorded as a top-level field), ignoring `rg`/`grep`/`git` commands.
  - BunnyHopper: `file.bhop:line:col: error[slug]: message`
  - C: `file.[ch]:line:col: error:` and `-Werror` warnings that aborted compilation.
  - **Deduplication:** Deduplicated per conversation by `(basename, line, slug/severity, message)` so retrying the same broken build does not double-count.
- **Runtime failures:**
  - BunnyHopper: `panic[kind]: ...` followed by `at file.bhop:line:col`.
  - C: `SIGSEGV`, `Segmentation fault`, `SIGBUS`, `SIGABRT`, `AddressSanitizer`, `UndefinedBehaviorSanitizer`, `Assertion ... failed`, etc.

### Re-running the analysis

```sh
# Reproduce the full all-time baseline (C vs. BunnyHopper):
python3 tools/analyze_transcript_errors.py --days 0

# Measure a post-fix window (e.g. last 14 days or after a specific date):
python3 tools/analyze_transcript_errors.py --days 14
python3 tools/analyze_transcript_errors.py --since 2027-01-01 --json > after.json
```

---

## 2. Headline Comparison: C vs. BunnyHopper Compiler Authoring

Across all 44 conversations (Dec 6 – Dec 30, 2026), the editing volume in the C bootstrap compiler and the self-hosted BunnyHopper compiler is closely matched (~3,000 edits each):

| Cohort | Convs | Edits | Lines edited/written | Failed builds | Unique errors | Errors / 100 edits | Errors / 1k lines | Failed builds / 100 edits |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **C (`bootstrap/` + `runtime/`)** | 9 | 3,017 | 107,277 | 130 | 495 | **16.4** | **4.6** | **4.3** |
| **BunnyHopper (`pkg/compiler/`)** | 6 | 3,131 | 156,256 | 427 | 2,098 | **67.0** | **13.4** | **13.6** |
| **BunnyHopper (all `.bhop`)** | 12 | 4,279 | 248,106 | 705 | 3,215 | **75.1** | **13.0** | **16.5** |
| *Ratio (`bhop_compiler` / `c_compiler`)* | — | *1.04x* | *1.46x* | *3.28x* | *4.24x* | ***4.1x*** | ***2.9x*** | ***3.2x*** |

### Key takeaway
Writing BunnyHopper currently triggers roughly **2.9x more compile errors per 1,000 lines** (and **3.2x more failed builds per edit**) than writing C in the same compiler domain. That gap splits into three roughly equal parts:
1. **Syntax & keyword novelty** (~21x more syntax errors per line than C).
2. **Compile-time safety & strictness rules that C lacks** (~30% of BunnyHopper errors — ownership, aliasing, parameter-only views, strict typing, module visibility).
3. **API / name-lookup churn and naming inconsistencies** (`unknown-member` + `undefined-name` account for 49.5% of BunnyHopper compiler errors and 71.9% of C compiler errors).

### The runtime tradeoff
The stricter compile-time checks directly eliminated memory-safety crashes at runtime:

- **C (`bootstrap/` + `runtime/`):** **35** memory-safety / UB crashes (`SIGSEGV` 15, `AddressSanitizer` 7, `SIGBUS` 6, `Segmentation fault` 5, `SIGABRT` 1, `UBSan` 1).
- **BunnyHopper (`pkg/compiler/`):** **0** memory-safety crashes; **32** localized checked panics (`index-out-of-bounds` 24, `conversion-out-of-range` 6, `unwrap-null` 2) plus **49** explicit invariant `panic(...)` assertions (e.g., SSA verifier checks). Across all `.bhop` code, `panic[conversion-out-of-range]` occurred **9×** (repeatedly from casting negative signed `i64` bitmasks with `as u64` instead of `unsafe { bitcast[u64](x) }`).

---

## 3. BunnyHopper Error Breakdown (All `.bhop`, 3,215 unique errors)

### Top compiler error slugs

| Rank | Error slug | Count | Share | Category |
|---:|---|---:|---:|---|
| 1 | `unknown-member` | 691 | 21.5% | API / name-lookup |
| 2 | `undefined-name` | 631 | 19.6% | API / name-lookup |
| 3 | `type-mismatch` | 356 | 11.1% | Type / call-arity |
| 4 | `syntax-error` | 175 | 5.4% | Syntax / keywords |
| 5 | `move-out-of-place` | 101 | 3.1% | Ownership / moves |
| 6 | `overlapping-arguments` | 99 | 3.1% | Aliasing |
| 7 | `not-public` | 96 | 3.0% | Visibility |
| 8 | `parameter-only-type` | 86 | 2.7% | Views / slices |
| 9 | `invalid-operand-type` | 80 | 2.5% | Operators (e.g. `str + str` 28×) |
| 10 | `missing-field` | 79 | 2.5% | Struct literals |
| 11 | `missing-expected-type` | 78 | 2.4% | Bare `.Variant` / `null` context |
| 12 | `index-not-usize` | 57 | 1.8% | `for (i in 0..N)` defaults to `i64` |
| 13 | `unsupported-lowering` | 50 | 1.6% | Compiler lowering |
| 14 | `use-after-move` | 43 | 1.3% | Ownership / moves |
| 15 | `mut-of-immutable` | 43 | 1.3% | Mutability |
| 16 | `lexical-reference-use` | 31 | 1.0% | Scoped borrows (`Map.get_ref`) |
| 17 | `unsafe-required` | 30 | 0.9% | Globals / pointers / bitcast |
| 18 | `use-before-assign` | 23 | 0.7% | Definite assignment |
| 19 | `invalid-conversion` | 22 | 0.7% | `as` vs `math.truncate`/`bitcast` |

For comparison, C compiler errors (495 total) were overwhelmingly **71.9% name/member lookup** (`undefined-name` 292, `unknown-member` 64), with only **3** `syntax-error`s (`0.6%`) across 107k lines.

---

## 4. Deep Dive: Syntax Familiarity

Of the **175** unique `syntax-error`s (~46 of which were single-line parser-recovery cascades of `expected top-level declaration`), the real syntax mistakes concentrate in two areas:

1. **Reserved keywords colliding with everyday identifiers:**
   - `out` (5+ explicit hits): the most common systems/compiler output variable name (`var out = ...`).
   - `where` (5 hits: 3× as identifier, 2× in parameter/call position).
   - `scope` (5 hits across identifier/expression/field positions).
   - `volatile` (2 hits), `edit` (1), `asm` (1).
2. **Rust / Go control-flow bleed:**
   - Block `if` expressions (`11×`: `expected an expression, found '{'`).
   - Missing parentheses on `if` / `if let` (`9×`: `if x {` or `if let x = y {`).
   - `mut` inside patterns (`2×`).

---

## 5. Deep Dive: API & Name-Lookup Mistakes

### Standard library & built-in container mismatches

| Type / Module | Repeatedly guessed names (observed counts) | Current API / diagnostic gap |
|---|---|---|
| **`Map[K, V]`** | `.get(k)` (**14×**), `.contains_key(k)` (**3×**), `.has(k)` (**3×**), `.set(k, v)` (**2×**) | Only has `get_ref`/`get_mut` (which also triggers `lexical-reference-use` 26× on simple value maps like `Map[str, u32]`), `contains`, `insert`. |
| **`List[T]` / sequences** | `unknown sequence method` (**23×**), `.items` (**13×**) | `.items` is Zig bleed (BunnyHopper uses `list[..]`); `sema_fields.bhop:545` omits the attempted method name. |
| **`StringBuilder`** | `.push_byte(...)`, `.push_str(...)`, `.append_str(...)`, `.to_str()` (**18×**) | Has `push` + `push_char` + `finish` but no `push_byte`; `sema_fields.bhop:682` prints generic `StringBuilder has no such method`. |
| **`str`** | `.byte_at(i)` (**9×**), `.as_bytes()` (**2×**), `.concat(...)` (**1×**) | Has `byte_len()`, `find_bytes()`, `slice_bytes_from()`, but no `byte_at(i)`. |
| **`std/time`** | `Duration.from_millis` (**6×**), `Instant.now` (**4×**) | Uses `Duration.from_millis(...)` and free `time.now()`. |
| **`std/os.Command`** | `.status()` (**3×**), `.run()` (**2×**) | Only has `start()` and `output()`; no `status()` for exit-code-only execution. |
| **`pkg/term.KeyCode`** | `.Esc` (**5×**) | Spelled `.Escape`. |

### Internal `pkg/compiler/` naming inconsistencies
- **Per-backend assembler divergence (165 misses):** `Arm32Asm` (86×), `Arm64Asm` (64×), and `X64Asm` (15×) use different method names for identical operations (`vreg_in` vs `x64_vreg_in` vs `load_vreg32`, `words` vs `code`, `bl_sym` vs `call_sym`).
- **Mixed abbreviations in `LirOp` (52 misses):** `.Call` (15×), `.Shl` (13×), `.Shr` (10×), `.AddImm`/`.SubImm` (4×), `.Nop` (2×) — `LirOp` mixes `ShlImm` with `ShiftLeft`/`ShiftRight`.
- **Asymmetric helpers:** `SignedRange` has `union_with` but no `intersect` (7× misses).

---

## 6. Action Plan & Tracked Issues

1. **[#239 — Contextual (soft) keywords](https://github.com/bhop-lang/bhop/issues/239):** Convert `out`, `where`, `scope`, and `edit` to contextual keywords while keeping the grammar LALR(1) conflict-free.
2. **[#240 — Stdlib API redesign](https://github.com/bhop-lang/bhop/issues/240):** Redesign/extend `Map` (`get`), `StringBuilder` (`push_byte`), `str` (`byte_at`), `std/time` (`Instant.now`), `std/os.Command` (`status`), and `KeyCode` so canonical APIs align with expectations without PHP-style alias sprawl.
3. **[#238 — `unknown-member` diagnostics & `@suggest_for`](https://github.com/bhop-lang/bhop/issues/238):** Always report the receiver type and attempted member name; add error-path closest-match suggestions for built-ins, user structs, enums, and modules; introduce a compiler-checked `@suggest_for(...)` attribute (with duplicate and real-member collision checks) to bridge cross-language habits without bloating the callable API.
4. **[#241 — Internal compiler naming consistency](https://github.com/bhop-lang/bhop/issues/241):** Standardize register/emitter helper names across `Arm64Asm`, `X64Asm`, and `Arm32Asm`, plus `LirOp` and `SignedRange` conventions.

### Target metrics for follow-up audit
After landing #238–#241, re-run `python3 tools/analyze_transcript_errors.py --since <date>` and compare:
- `bhop_all` **Errors / 1k lines** (baseline: **13.0**) and **Failed builds / 100 edits** (baseline: **16.5**).
- `syntax-error` keyword collisions (`out`/`where`/`scope`/`edit`, baseline: **15+**).
- `unknown-member` misses on `Map`, `List`, `StringBuilder`, `str`, `std/time`, `std/os.Command` (baseline: **103**).
- `unknown-member` misses on `Arm32Asm`/`Arm64Asm`/`X64Asm`/`LirOp` (baseline: **217**).
