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
- **IR verification flags**:
  - `--verify-kir`: verifies KIR structural and stage-boundary invariants at `kir-lower` (`Initial`), `kir-flow` (`FlowElaborated`), and `kir-opt` (`Optimized`). (Richer semantic pass contracts such as call-arity/mode and arithmetic-policy preservation are tracked in `#73`.)
  - `--verify-lir`: verifies LIR structural and analysis-preservation invariants around every LIR optimization pass.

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
