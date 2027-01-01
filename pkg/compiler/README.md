# Self-hosted compiler (`pkg/compiler` / `bhopc`)

`pkg/compiler` is the self-hosted BunnyHopper compiler (`build/bhopc`, built and verified via a 3-stage bit-exact fixed point in `make compiler`). It provides `check`, `build`, `run`, `test`, `fmt`, `info`, and `lsp` subcommands, emitting native Mach-O (macOS ARM64) and ELF (Linux x86-64/AArch64, freestanding `x86_64-none`/`aarch64-none`) objects directly.

## Targets, backends, and optimization policies

- **Backend selection**: `build/bhopc` uses the native backend exclusively (`--backend=native` or omitted; `--backend=c` is rejected with exit 2 — use `bootstrap/build/bhopc --backend=c` for the C11 bootstrap C backend). Pass `--verbose` to log the effective backend, target, and optimization policy.
- **Targets**:
  - Hosted executable & object output: `aarch64-macos` (Mach-O), `aarch64-linux` (ELF), `x86_64-linux` (ELF).
  - Freestanding object-only output (`--emit-obj`, implies `--freestanding`, `--no-red-zone`, `--no-simd`): `x86_64-none`, `aarch64-none` (override with `--allow-simd`, `--code-model=kernel`).
  - Check-only targets: `aarch64-windows`, `x86_64-macos`.
- **Optimization policies**:
  - `--opt=debug` / `--no-opt`: skips KIR/LIR optimization passes while keeping flow checks, drop elaboration, and full language semantics (`--opt=debug` adds DWARF debug info).
  - Default (`--opt=1`, no `--opt` flag): KIR inlining/specialization + standard LIR pipeline (`Propagate`, `SimplifyCfg`, `Licm`, `LocalCse`, `LateOpt`, `Dce`, `Layout`).
  - `--opt=2` / `--opt=3`: KIR inlining/specialization + advanced SSA LIR pipeline (`Vectors`, `EarlyMem`, `Sroa`, `Sccp`, `Gvn`, `Ranges`, `Licm`, `LocalCse`, `LateOpt`, `Dce`, `Layout`).
  - `--region-opt=off|observe|apply` (`build`/`run`): use ordinary budgets (default), report suggested adjustments without changing code, or apply adaptive budgets to the same native passes. See [adaptive policy and replay](BACKEND.md#adaptive-optimization-policy).
- **IR verification flags**:
  - `--verify-kir`: verifies KIR structural and stage-boundary invariants at `kir-lower` (`Initial`), `kir-flow` (`FlowElaborated`), and `kir-opt` (`Optimized`). (Richer semantic pass contracts such as call-arity/mode and arithmetic-policy preservation are tracked in `#73`.)
  - `--verify-lir`: verifies LIR structural and analysis-preservation invariants around every LIR optimization pass.

## Memory and sanitizer tests

Use `--sanitize=leak` on `build`, `run` or `test` to link standalone
LeakSanitizer through the host C compiler. It requires a hosted executable for
this machine, not `--emit-obj`, cross compilation or a freestanding target.
Set `CC` to a compiler with `-fsanitize=leak` support (on macOS, use upstream
LLVM Clang rather than Apple Clang). `LSAN_OPTIONS` controls the external
runtime. A leak normally causes a nonzero exit; `run` propagates that status.

```sh
CC=clang build/bhopc run --opt=3 --sanitize=leak tests/sanitize/bound.bhop
CC=clang build/bhopc test --sanitize=leak pkg/compiler
build/bhopc build -g --opt=3 -o build/probe tests/sanitize/bound.bhop
valgrind --leak-check=full --error-exitcode=99 build/probe
```

`-g` emits DWARF without changing the optimization policy. `--sanitize=leak`
implies `-g`. Debug builds keep native frame pointers and emit ELF call-frame
records for external stack walkers. Inlined calls may not have separate frames.
Use `make compiler STAGE_DEBUG=-g` for symbols in the compiler and runtime too.

From the repository root, `make sanitize` rebuilds Stage 3 with those symbols
and checks both the compiler and standalone programs in `tests/sanitize`.
With a current compiler build, iterate without rebuilding:

```sh
python3 tools/sanitize.py --opt debug --opt 1 --opt 3
python3 tools/sanitize.py --scope program tests/sanitize/issue-186.bhop
python3 tools/sanitize.py --mode memcheck --scope compiler tests/sanitize/issue-185.bhop
python3 tools/sanitize.py --mode c-asan --scope program
python3 tools/sanitize.py --mode c-tsan --scope compiler
```

Pass the same options via `make sanitize SANITIZE_ARGS='...'`. Use a host Clang
with sanitizer runtimes (`CC` selects the executable; on macOS use LLVM Clang
if Apple Clang rejects `detect_leaks=1`). Memcheck requires Valgrind on Linux.

| Mode | Compiler process | Program process |
| --- | --- | --- |
| `leak` (default) | Relink Stage 3 and native runtime with standalone LSan | Use the native driver's `--sanitize=leak` |
| `asan` | Relink Stage 3 and native runtime with ASan/LSan | Emit a native object with normal Stage 3 and link with the native runtime and ASan/LSan |
| `memcheck` | Run normal Stage 3 under Memcheck | Run its ordinary executable under Memcheck |
| `c-asan` | Build `pkg/compiler` with Stage 0 `--backend=c --sanitize` | Same C backend and ASan/UBSan flags on the fixture, **not** native code |
| `c-tsan` | Stage 0 `--backend=c --sanitize=thread` | Same C backend with TSan/UBSan; use threaded workloads |

Native object emission bypasses Clang. Linking ASan checks intercepted allocator
operations and leaks, **not** arbitrary native loads/stores, arithmetic or races.
Use Memcheck for native invalid accesses and uninitialized reads; use the C
modes for compiler-inserted checks in generated C and the C runtime. A clean C
control does not establish native correctness. Building the instrumented C
compiler is expensive; `--scope program` skips it.

Each compiler check emits an object but never runs it. Each program check
builds independently, so compiler leaks cannot mask program failures. `--opt`
selects the fixture optimization level (default `debug`), not the compiler's own
build policy. Supply single-file programs needing no arguments and expecting
exit zero. Inspect `build/sanitize/<mode>/<index>-<case>-<opt>/*.log` for exact
commands and diagnostics. Use `--out` for separate runs. Any failing check
makes the runner exit nonzero; there is no leak allowlist.

Linux x86-64 self-host CI gates all program fixtures, including #185–187,
under native LSan, native Memcheck and C ASan. `bound.bhop` is the control
for #186; `scope.bhop` exercises spawn/join and the C task handle ABI.
Stage 3 LSan checks also gate the fixtures, benchmark packages and selected
positive conformance cases, plus self-compilation. Run the latter two locally:

```sh
python3 tools/sanitize.py --scope compiler --workloads --opt debug --opt 3
python3 tools/sanitize.py --scope compiler --opt 3 pkg/compiler/cmd/bhopc-ng
```

Compiler scope accepts package directories and never runs the generated code.
The scheduled/manual compiler Memcheck survey remains non-blocking.

## Compilation pipeline and phase contracts

```
SourceFile(s) + BackendPlan (target, runtime, output, opt, verify flags)
  -> lexer.bhop / parser.bhop         (AstModule per file, UTF-8 byte spans)
  -> program.bhop                     (target-filtered directory/import loading, overlays for LSP)
  -> sema.bhop / roots.bhop           (CheckedProgram: types, symbols, cross-file aliases, body_order)
  -> kir_lower.bhop                   (KirModule [Initial]: typed CFG, KirPlace projections)
  -> kir_flow.bhop / effects.bhop     (KirModule [FlowElaborated]: definite init, moves, drops, effects)
  -> kir_opt.bhop / kir_verify.bhop   (KirModule [Optimized]: policy-preserving inlining & specialization)
  -> kir_to_lir.bhop                  (LirModule: CPU virtual registers, frame slots, wrapping variants)
  -> lir_pipeline.bhop / lir_opt.bhop (optimized LirModule, verified via lir_verify.bhop)
  -> aot.bhop / macho_emit / elf_emit (AOTObject -> bytes; freestanding reuses validated object)
  -> cmd/bhopc-ng/build.bhop          (pkg/* native shim/manifest compilation + host link)
```

See [BACKEND.md](BACKEND.md) for detailed stage invariants, the host/device boundary, and freestanding constraints. [PARTITIONING.md](PARTITIONING.md) proposes bounded compilation with whole-program planning; it describes a design under review, not the current pipeline.

## Contributor test recipes

All commands run from the repository root and match `Makefile` and `.github/workflows/self-host.yml`:

```sh
# 1. Build verified Stage-3 self-hosted compiler (Stage 2 == Stage 3 bit-exact)
make -j4 compiler

# 2. Compiler unit & integration tests (includes production BackendPlan, KIR verifier,
#    freestanding single-emit, and LIR execution oracle tests)
./build/bhopc test pkg/compiler

# 3. Driver, differential, parallel determinism/ABI, and malformed-input/LSP suites
make test-ng-regressions

# 4. Conformance suites across optimization policies
make conformance                  # --opt=3 (advanced)
make conformance-default          # default policy (no --opt flag)
make conformance-debug PATTERN='tests/conformance/12-kernels/*'

# 5. Standalone reproduction across policies and verification flags
./build/bhopc build --opt=1 --verify-kir --verify-lir file.bhop -o /tmp/out
python3 tests/driver/differential-variants.py --compiler ./build/bhopc --bootstrap bootstrap/build/bhopc
python3 tests/driver/parallel-determinism-and-abi.py --compiler ./build/bhopc
python3 tests/driver/robustness-corpus.py --compiler ./build/bhopc
```

For fast per-iteration rebuilds of `pkg/compiler` during development, see the utility-compiler recipe in `AGENTS.md`.

### Adding a regression test

- **Language / frontend / optimizer bug**: add a conformance test under `tests/conformance/<chapter>/` following `docs/test-contract.md`, verify it fails before the fix under the affected `--opt` policy, and passes across `debug`, `1`, `2`, and `3`.
- **CLI / `bhopc test` / `bhopc lsp` bug**: add a case to `tests/driver/bhopc-ng-regressions.py`.
- **KIR / LIR pass invariant**: add a unit test in `pkg/compiler/kir_verify_test.bhop` or `pkg/compiler/lir_oracle_test.bhop`.

## Historical milestones

- **Front-end Bring-up (`acf3181` → `34878e9`)**: Early check-only measurements progressed from 1,592/2,761 to 1,856/2,762 front-end passes before full KIR/LIR lowering and native Mach-O/ELF codegen were completed.
- **Self-Hosting Fixed Point & Review Hardening (`5abdba1` → `main`)**: Reached bit-exact Stage 2 == Stage 3 self-hosting across macOS ARM64, Linux x86-64, and Linux ARM64, with CI gating full conformance under default (`--opt=1`) and `--opt=3`, plus the debug kernel conformance subset, differential, parallel determinism, C ABI, KIR structural verification, LIR execution oracle, and malformed-input/LSP recovery suites.
