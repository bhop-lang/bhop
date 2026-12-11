# Parallel & Large-Scale Build Architecture

This document describes the design for parallelizing `bhopc` (`-j N`) and scaling BunnyHopper builds from small packages to **1B+ line codebases**.

## 1. Design Goals & Non-Negotiable Invariants

Scaling to 1B+ LOC requires solving **horizontal parallelism** and **bounded memory / sublinear rebuilds** together. Even on a 128-core machine, a compiler cannot hold 1B lines of AST/KIR/LIR in RAM or re-read every object file on a single-line edit.

The architecture rests on four invariants:

1. **Strict determinism**: `-j 1` and `-j 64` must produce **bit-for-bit identical** objects, executables, module interfaces, and diagnostics. Workers never mutate shared tables in completion order; they write to per-job buffers/arenas that are merged in canonical order.
2. **Bounded peak memory**: Peak RSS must scale with `O(N * single_module)` rather than `O(total_LOC)`. Once a module's interface and object file are emitted, its AST, KIR, and LIR arenas are freed immediately.
3. **Sublinear incremental work**: Rebuilding after a local edit must touch only affected modules (via content-addressed module interfaces and object caches) and relink only $O(\log M)$ object groups.
4. **Unified local and distributed boundary**: The same per-module compilation boundary that `-j N` schedules across local threads must map 1:1 to remote build caches and distributed build systems (Bazel, Buck2, etc.).

## 2. CLI & Concurrency Budget

```sh
bhopc build -j 8 --backend=native --cache=auto
bhopc build --jobs=1 ...
```

- **`-j <N>` / `-j<N>` / `--jobs=<N>`**: Sets the concurrency limit `N` (default: `$BHOPC_JOBS`, else online CPU count). `-j 1` forces strictly single-threaded execution for debugging and reproducibility checks.
- **Single shared job budget**: In-process worker threads (parsing, checking, LIR optimization, native emission) and external child processes (`cc` for C shims / C backend, `ld -r`, `dsymutil`) draw from the same `N`-token pool so nested steps never oversubscribe cores.
- **Multi-target manifests**: Building multiple `[[bin]]` targets from `bhop.toml` shares the compiled library DAG once and emits/links final binaries in parallel under the same `N` budget.

## 3. Pipelined Compilation Architecture

BunnyHopper already has a strong incremental foundation in `bootstrap/src/incr.h`: run/token memos, module summaries with stub loading, per-declaration check memos, and `LINK_GROUP` ($O(\log M)$) partial linking. The parallel architecture extends this across the full native and C pipelines:

```text
  [1. File I/O + Lex + Parse]       parallel per .bhop file (private Arena per file)
                │
                ▼
  [2. Module Interface Check]       parallel per import-DAG wave (exports, types, layouts)
                │                   ──▶ emits compact binary .kmi summary
                ├──────────────────────────────────────────────┐
                ▼ (starts as soon as direct deps have .kmi)    │
  [3. Body Check + KIR Lower]       parallel per module        │ (overlapped across DAG)
                │                   (read-only dep .kmi,       │
                │                    thread-local CheckCtx)    │
                ▼                                              │
  [4. KIR Opt → LIR → Native Emit]  parallel per function/mod  │
                │                   ──▶ writes module.o,       │
                │                       FREES module Arena     │
                ▼
  [5. Hierarchical Link]            LINK_GROUP (ld -r) tree ──▶ final link
```

### 3.1 Pipelined DAG Scheduling
A downstream module `B` only needs upstream module `A`'s **exported interface** (public declarations, type layouts, contract conformances, inline/generic templates), never `A`'s function bodies or machine code. As soon as `A`'s interface phase produces `A.kmi`, `B` can begin body-checking while `A` is still lowering, optimizing, and emitting `A.o`. This eliminates long serial tails in deep dependency graphs.

### 3.2 Per-Worker Arenas & Thread-Local Contexts
Today `Compiler` owns a single arena (`c->arena`). For parallel execution:
- Shared state (`Program` module graph, frozen dependency interfaces, interned symbols) is **immutable** during parallel phases.
- Each worker owns a thread-local `WorkerCtx` containing:
  - A private scratch `Arena` (zero lock contention on allocations, bulk-freed when the job finishes).
  - A local diagnostic buffer, sorted and merged deterministically by `(file, line, col, kind)` after the phase joins.
  - A local generic-instantiation seed list, deduplicated and merged in canonical order.
- Per-module AST, KIR, and LIR live in a module-owned arena that is released immediately after emitting that module's `.o` and `.kmi`.

### 3.3 Generics at Scale
Monomorphized instances are keyed by `(generic_decl_id, canonical_type_args)` and hashed into content-addressed instance units:
- Instances are deduplicated globally before codegen (or emitted into sharded instance `.o` units cached independently in `--cache`).
- A common generic (e.g., `Vec<i64>`) is compiled once and reused across every module and target, rather than duplicated per importer.

### 3.4 Native Object Caching & Hierarchical Linking
- Extend `--cache` (currently C-backend-only) to `--backend=native` so each module emits its own relocatable native `.o` keyed by `(module_kir_hash, dep_iface_hashes, target, opt_level)`.
- Reuse `link_groups()` (`LINK_GROUP = 32` partial-link tree using `ld -r`) for native `.o` files. Editing one file in a million-module repository relinks only $O(\log M)$ intermediate groups plus the final executable.

### 3.5 Separate Compilation & Distributed Builds (`.kmi`)
Once modules compile strictly from `(module_sources, direct_dep_kmis)` to `(module.kmi, module.o)`:
- `bhopc` can expose a single-module compilation mode (`bhopc compile-module`) that never reads transitive source files.
- Local `-j N` builds and remote/distributed build farms (Bazel, Buck2, remote CAS) execute the exact same hermetic action graph.

## 4. Phased Implementation Plan

The design can be delivered in four incremental, independently testable milestones:

### Phase 1: `-j N` + Parallel Native Backend (`lir_opt` & `arch_emit`)
- Add `-j N` / `--jobs=N` CLI parsing and wire it into `run_shim_jobs()` and `run_jobs()`.
- Add a lightweight cross-platform thread pool (`bootstrap/src/pool.{h,c}`, pthreads on POSIX / Win32 threads on Windows).
- Parallelize `lir_opt_program()` and `arm64_emit_program()` / `x86_64_emit_program()` per function:
  - Each worker receives a private `Arena` and emits a per-function `NativeObj` slice (code bytes, relocations, symbols, DWARF line entries).
  - The main thread concatenates slices in deterministic function-index order and patches section offsets.
- **Verification**: Bit-for-bit identical `.o` output between `-j 1` and `-j N` across the conformance and benchmark suites.

### Phase 2: Per-Module Native `.o` & Native `--cache`
- Emit one native `.o` per module (plus sharded generic-instance `.o` units) instead of a single monolithic `program.o`.
- Enable `--cache` for `--backend=native`, reusing `incr_file_get`/`incr_file_put` and `link_groups()` partial linking.
- **Verification**: Incremental native rebuild tests in `tests/build/` verifying unchanged modules skip LIR/codegen and relinking is logarithmic.

### Phase 3: Parallel Frontend & Pipelined Module-DAG Checking
- Parallelize file reading, lexing, and parsing with per-file arenas; merge into canonical `SourceFile` order.
- Split mutable checker/lowerer state out of `Compiler` into thread-local `CheckCtx`.
- Schedule module interface checking per DAG wave, then pipeline body checking + KIR lowering + native emission per module, freeing each module's arena once its `.o` is written.
- **Verification**: Identical diagnostics and binaries under `-j 1` vs `-j N`; peak RSS benchmark on synthetic multi-thousand-module projects.

### Phase 4: Binary `.kmi` & Hermetic Single-Module Mode
- Define a versioned, deterministic binary format for module interfaces (`.kmi`) replacing text stub re-parsing.
- Add single-module compilation CLI (`bhopc compile-module`) taking `.bhop` inputs + direct dependency `.kmi` files and outputting `.kmi` + `.o`, enabling external distributed build systems to drive 1B+ LOC builds.
