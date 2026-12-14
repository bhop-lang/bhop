# Self-hosted compiler

`bhopc-ng check` accepts a file or module directory. `bhopc-ng build <input> -o <executable>` type-checks the program and runs KIR flow analysis, LIR optimization, native object emission and host linking. The build currently uses the runtime archive under `bootstrap/build/runtime` in the distribution containing `lib/std`. Scalar calls and control flow work on the supported host targets. The executable body plan starts at the root module’s main function, follows resolved references and destructors into imported modules, and assigns the selected bodies their KIR function indices. Application bodies are type-checked before selection.

## Selecting the compilation target

`check` and `build` default to the host. Pass `--target=<arch>-<os>` to select source files, conditional imports and declarations, and layout before checking. `build -o` links only for the host. To produce a relocatable object without running a linker:

```sh
build/bhopc-ng check --target=x86_64-linux path/to/module
build/bhopc-ng build --target=x86_64-linux --emit-obj program.o path/to/module
```

The object writers support `aarch64-macos` (Mach-O), `aarch64-linux` and `x86_64-linux` (ELF). `aarch64-windows` and `x86_64-macos` are check-only. Object builds can omit `main` when a function is marked `@export("symbol")` or `@used`, or when `@used` retains supported static data. `pub` alone does not request emission. For example:

```bhop
@export("answer") pub fn answer_impl() i64 { return 42; }
```

Native exports currently support register-passed scalar integer and boolean arguments and scalar integer, boolean or void returns. By default they call hosted runtime attachment hooks. `--emit-obj` alone does not remove hosted dependencies. To require a runtime-independent object:

```sh
build/bhopc-ng build --target=x86_64-linux --freestanding --emit-obj answer.o answer.bhop
```

This mode skips thread attachment and rejects implicit runtime helpers, including helpers introduced by checked arithmetic or narrow argument conversions. It does not provide startup code, a linker script, or a target-specific interrupt ABI. Do not combine `--emit-obj` with `-o`, linker flags or C inputs.

`@used` selects a declaration and requests linker retention of its section. Data symbols stay local. The native backend supports scalar integer and boolean global reads and writes, hosted scalar `once let` and `task_local var`, and static images for explicit arrays, tuples, records and exported function pointers. `@section("name")` selects a custom data section; it does not select a root. See `BACKEND.md` for limits.

See [the backend architecture](BACKEND.md) for the host/device split, stage contracts, bootstrap optimization map and remaining integration work.

## Reproducing the front-end measurement

From the repository root, with the bootstrap compiler built:

```sh
mkdir -p build
BHOPC_STD="$PWD/lib/std" bootstrap/build/bhopc build pkg/compiler/cmd/bhopc-ng -o build/bhopc-ng
python3 tests/run.py --frontend-only --jobs 2 --compiler build/bhopc-ng
python3 tests/run.py --frontend-only --jobs 2 --compiler bootstrap/build/bhopc
```

Pass a chapter directory to either invocation to narrow the run. The runner compares severity, slug, file and line for every expected diagnostic, rejects unexpected and duplicate diagnostics, validates ranges and checks the process exit status. Directory fixtures count once. Parse-mode fixtures stop after parsing. For fixtures with runtime expectations this mode checks the input source only. Use the normal conformance runner with a build-capable compiler to measure execution.

## Front-end results

Measured on macOS ARM64 against the fixture tree at `acf3181`. Each column counts fixtures. Bootstrap passed all 2,761 under the same command.

| Chapter | Local main at acf3181 | After refactoring | Fixtures |
|---|---:|---:|---:|
| 02 lexical | 44 | 44 | 57 |
| 03 types | 170 | 172 | 215 |
| 04 declarations | 175 | 182 | 214 |
| 05 expressions | 337 | 337 | 449 |
| 06 statements | 155 | 155 | 190 |
| 07 memory | 147 | 184 | 267 |
| 07 ownership | 0 | 0 | 2 |
| 08 generics | 105 | 117 | 346 |
| 09 errors | 67 | 67 | 146 |
| 10 modules | 3 | 14 | 32 |
| 11 concurrency | 101 | 104 | 190 |
| 12 kernels | 35 | 36 | 73 |
| 13 C interop | 10 | 18 | 69 |
| 14 contracts | 15 | 15 | 43 |
| A grammar | 84 | 85 | 86 |
| Standard library | 144 | 152 | 382 |
| **Total** | **1,592** | **1,682** | **2,761** |

The 1,682 passes comprise 651 of 1,411 check/parse fixtures and 1,031 of 1,350 sources of executable fixtures. For 07-memory those figures are 61/139 and 123/128. The earlier scratch semantic harness skipped parse-mode cases, walked individual source files including directory-fixture helpers, and considered a negative test successful when the first expected error slug appeared anywhere. For example, `06-statements/defer-block-argument-jumps.bhop` reports that slug elsewhere but misses it on line 35.

On the 2,762 fixtures at `34878e9`, the interface and generic-bound changes increased front-end passes from 1,688 to 1,817. All previously passing fixtures still pass. Chapter 08 increased from 117 to 205 of 346. Bootstrap passed all 2,762 front-end checks.

Finite instantiation brings the same fixture tree to 1,856/2,762 front-end passes, including 244/346 in chapter 08 and all 56 `finite-*` fixtures. The normal runner passes 770/2,762. The CLI at this measurement implements `check` only.

## Architecture and remaining gaps

- **Module loading and symbols.** The loader assigns a source ID to each file and resolves its import edges. Semantic analysis collects module declarations, resolves signatures, and checks bodies with per-file import aliases and expression tables. Symbol metadata carries facts such as generic arity across file boundaries. Interface requirements and generic bounds carry resolved types from their declarations. The checker specializes them with the use site's arguments and checks method visibility there. Constant evaluation still uses the declaring file's AST. Cross-file forward references need an explicit declaration-resolution order.
- **Standard library imports.** The normal checker uses installed library declarations and signatures for name and type lookup. It suppresses diagnostics from those semantic passes on imported standard modules and skips their bodies. Local module diagnostics propagate. The whole-program library entry point checks bodies in every module.
- **Ownership.** The checker follows inline fields, variants and wrappers to classify owned and scoped values. It rejects whole-place replacement of scoped values. Lexical loans and partial moves still need control-flow analysis in the CLI. For example, the checker accepts forbidden owner mutation in `07-ownership/lexical-slice-borrow-conflict.bhop`. The library's KIR flow pass already tracks initialization and moves for the subset that lowers.
- **Lowering and execution.** AST-to-KIR lowering returns a source-located error for unsupported statements, expressions and call targets. Direct bounded integer range loops through 64 bits lower to native control flow, including reversal, enumeration and labeled jumps. Stored ranges, stepped ranges and collection traversal still need lowering. Native package tests exercise arithmetic, control flow, aggregate moves and calls on small linked programs. Full source semantics still exceed what KIR and both machine-code emitters implement. The AOT emitters check signed 64-bit addition, subtraction, multiplication and negation. Link generated programs with the bootstrap runtime archive, which calls the generated `bhop_main` and reports arithmetic panics. LIR lacks source locations for those panics. Narrower integer widths and unsigned overflow still need type-aware lowering.
