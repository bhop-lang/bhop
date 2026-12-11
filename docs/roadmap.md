# Roadmap

This roadmap is tentative. Phases overlap; the order reflects dependencies.

## Phase 0: Specification

- Complete draft 0 of the specification.
- Resolve the items in [open-questions.md](open-questions.md) that affect the
  core language.
- Write a formal semantics of the core language, possibly in Lean. A small
  language makes this feasible, and it later serves as the basis of the
  verifier.

## Phase 1: Bootstrap compiler

The first compiler is written in C. C is available everywhere, compiles
quickly, and keeps the bootstrap chain short. It generates C, and the system C
compiler does the optimization. Its milestones and test suite are planned in
[bootstrap-plan.md](bootstrap-plan.md). It is the BunnyHopper compiler for the
foreseeable future: rewriting it in BunnyHopper is a long-term goal, not the next
step (see [Self-hosting](#self-hosting-long-term) below).

- Lexer, parser and module interface extraction, with data-oriented internal
  representations (flat arrays, interned identifiers, arena allocation).
- Type checker, move and borrow checker, kernel and purity checks.
- C code generation, and a simple runtime with one OS thread per task.
- C header import through libclang, with nullability mapping (spec 13.4).
- Content-addressed build cache with early cutoff.
- The core tier of the standard library ([std.md](std.md)).
- Test suite derived from the specification.

## Self-hosting (long term)

The compiler rewritten in BunnyHopper, using owned, index-based data structures
per compilation unit and `parallel for` over modules, with the C compiler
retired once the BunnyHopper compiler can build itself from a released binary.
This remains a goal, with no date. What comes first is learning how the
language is to use in practice, and the bootstrap compiler is enough for
that:

- sample apps and real programs, which keep finding design changes;
- performance work on generated code and the standard library;
- developer tools: a language server, and a tool interface for coding
  agents that gives them the compiler's diagnostics and the documentation;
- a chain of verification starting from the formal core
  ([formal-core.md](formal-core.md)) in Lean, which may change how the
  self-hosted compiler is built.

Phase 3's native backends belong to the self-hosted compiler and wait with
it.

## Phase 2: Runtime

The production runtime replaces the bootstrap compiler's simple one, without
changing the meaning of any program.

- Runtime: per-task allocator (aligned chunks), reference counting, per-task
  cycle collector, `freeze`, panics.
- Task runtime: M:N work-stealing scheduler, task stacks with guard pages,
  cooperative scheduling with yields at function entry that a monitor thread
  requests, handling of blocking C
  calls, pinned tasks, scopes and cancellation.
- I/O driver on io_uring (Linux), kqueue (macOS, BSD) and IOCP (Windows);
  channels and `select`.

## Phase 3: Native backends

Both belong to the self-hosted compiler, and neither uses LLVM (see
[optimization.md](optimization.md)).

- A fast non-optimizing backend generating machine code directly for x86-64
  and AArch64, with incremental linking or per-module dynamic linking for
  development builds.
- An optimizing backend for release builds: SSA optimizations, rewrite-rule
  instruction selection, register allocation.
- Bounds-check elimination, escape analysis and reference count optimization
  using BunnyHopper's semantics.
- Function-level caching and cross-module inlining decided by the compiler,
  with no link-time optimization step.
- Random program generation and differential testing across modes and targets.

## Phase 4: Standard foundation and first-party libraries

Designed in [std.md](std.md), with the current boundary migration tracked in
[small-stdlib-plan.md](small-stdlib-plan.md).

- Keep foundational values, I/O, synchronization and runtime capabilities in std.
- Add safe, cancellable descriptor readiness to `std/os`. Build TCP/UDP and
  address values in `pkg/net`, starting with numeric addresses on Unix.
- Provide HTTP, TLS, crypto, compression and higher-level network policy as
  first-party packages, not additions to the standard foundation.
- CLI, JSON, logging and deterministic parallel reduction already live in pkg.
  Compiler/build tools can use these packages without promoting them into std.

### First-party packages and the package system

The language, compiler and std are released together. First-party packages may
ship with that distribution while remaining above the standard foundation
(see [std.md](std.md) section 2): `pkg/ai`, `pkg/term`, `pkg/image` and
`pkg/audio` are the first candidates, studied in
[ai-provider-study.md](ai-provider-study.md). Bundled `pkg/...` discovery is available; dependency manifests and versioned
resolution remain future work, shared by first-party and third-party packages. Its design starts with a study of package identity apart from checkout
paths, manifests, local path dependencies, locked resolution and native
library inputs. A public registry comes later. The packages are the study's
workloads. `pkg/ai` comes first, built as a sample application over
`pkg/net`, `pkg/http`, `pkg/tls` and an SSE decoder.

- [x] Discover compiler-distributed `pkg/*` through the companion `pkg/`
  directory of the selected std distribution. Application-local modules take
  precedence as whole modules; packages receive no std privileges. Resolution
  follows the existing executable/`BHOPC_STD` selection rather than the working
  directory. Installed distributions must keep `lib/std` and `pkg` together.
- [ ] Design manifests, dependency identities and versioned resolution without
  conflating this bundled fallback with a package registry or dependency solver.

## Phase 5: GPU compute

1. Kernel IR with structured control flow.
2. NVIDIA backend: PTX text generated by the compiler.
3. Metal backend: Metal Shading Language source text.
4. `std/gpu`: devices, buffers, launches, intrinsics; target capability tables.
5. Later: SPIR-V (Vulkan, Intel, mobile) and AMDGPU.

## Phase 6: Verification

| Tier | Scope | Status |
|---|---|---|
| 0 | Contracts parsed, type-checked, and checked at run time in debug builds | with phase 1 |
| 1 | Static verification of plain and owned values, borrows, slices, kernels, `pure` functions and frozen data, using an SMT solver (Z3 or cvc5), with results cached per function | first verifier |
| 1+ | Exporting unproven obligations to Lean, translating pure BunnyHopper functions into Lean definitions | after tier 1 |
| 2 | Functions that read `ref` objects without modifying them, treated as snapshots | planned |
| 3 | Functions that modify shared `ref` graphs, using a heap logic (separation logic or dynamic frames) | research |

Code outside the supported tier is trusted: its contract is assumed by callers,
and checked at run time in debug builds.

## Later language additions

Candidates for after v1, considered only for demonstrated needs:
low-precision machine learning types
(`f8e4m3`, `f8e5m2`) and destructuring of struct fields in patterns. See
[open-questions.md](open-questions.md).
