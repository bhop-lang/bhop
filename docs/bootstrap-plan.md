# Bootstrap compiler plan

This document plans the first BunnyHopper compiler, written in C. Its job is to
compile the second BunnyHopper compiler, written in BunnyHopper. It is not the
compiler that delivers the language's long-term goals (very fast incremental
builds, GPU kernels, verification); those belong to the self-hosted compiler.
Self-hosting (milestone 11) is a long-term goal with no date
([roadmap.md](roadmap.md#self-hosting-long-term)); until then, the bootstrap
compiler is the BunnyHopper compiler.

The bootstrap compiler should be as simple as it can be while implementing the
language faithfully. Where a simpler design gives the same observable
behavior, it is preferred, even if it is slower.

The current library boundary places logging and JSON in first-party
`pkg/log` and `pkg/json`. Dated milestone reports below retain their historical
std names; see [the migration plan](small-stdlib-plan.md) for the current boundary.

## 1. Scope

### In scope

Everything the self-hosted compiler and its standard library need:

- the full syntax (chapter 2, and every construct parses even before it is
  implemented);
- plain, owned and managed types, generics, interfaces and `dyn`
  (chapters 3–8);
- errors, optionals, panics, `defer` and `errdefer` (chapter 9);
- modules, module interfaces and the content-addressed build cache with early
  cutoff (chapter 10);
- task heaps, `freeze`, `share`, `shared`, dynamic exclusivity and the cycle
  collector (chapter 7);
- tasks, scopes, cancellation, channels, `select`, `Mutex`, `Atomic`
  (chapter 11), with a simplified runtime (see 2.4);
- `kernel fn` checks, `parallel for` on CPU threads, and `kprint`
  (chapter 12, CPU only);
- `unsafe`, C header import and `@export` (chapter 13);
- contracts checked at run time in debug builds (chapter 14; no verifier).

### Out of scope

- GPU backends and `std/gpu`.
- The verifier.
- A native machine code backend. The bootstrap compiler generates C (see 2.3).
- Compile speed beyond "reasonable". The architecture follows the
  data-oriented design the self-hosted compiler will use, so the lessons carry
  over, but the bootstrap compiler is not tuned.

### Done means

1. The self-hosted compiler, built by the bootstrap compiler (stage 1), builds
   itself (stage 2), and stage 2 builds itself again (stage 3). Stage 2 and
   stage 3 output are bit-identical.
2. The conformance test suite (section 4) passes on both the bootstrap and the
   self-hosted compiler, unchanged.

## 2. Architecture

### 2.1 Pipeline

```
source ─▶ tokens ─▶ AST ─▶ names resolved ─▶ module interface (hashed)
                                      │
                                      ▼
                         type-checked bodies ─▶ KIR ─▶ checks ─▶ C ─▶ cc ─▶ link
```

- **Lexer and parser.** Hand-written recursive descent with precedence
  climbing, following [Appendix A](../spec/A-grammar.md). The grammar is
  LALR(1) and free of conflicts, as checked by `tools/grammar/check.py`, so
  every parsing decision needs at most one token of lookahead and no symbol
  table. The AST is stored in
  flat arrays indexed by 32-bit node IDs, with interned identifiers.
- **Interface extraction.** Computed from the AST alone, as 10.3 requires, and
  hashed. This step is implemented early, because it keeps the compiler honest
  about the property the whole language is built around.
- **Type checking.** Per module against imported interfaces; per function body
  independently, with type inference by unification within the body (spec
  8.2).
- **KIR (BunnyHopper intermediate representation).** A control-flow graph of basic
  blocks with explicit places, moves, copies, drops, retains and releases,
  close to Rust's MIR. Every flow-sensitive rule runs on KIR: definite
  assignment, moves and last-use moves, second-class escape checks, returned
  borrows, drop elaboration, `errdefer`, reference count insertion and
  exclusivity check elision. KIR is also where the self-hosted compiler's
  native backend will plug in later.
- **C emission.** One C file per module, from KIR.
- **Driver.** Runs the system C compiler and linker, and manages the build
  cache.

### 2.2 Implementation conventions

- C11, plus GCC/Clang builtins for overflow checks. Depends only on libc and
  pthreads. Builds with a short Makefile.
- Arena allocation throughout; the compiler frees nothing until it exits.
- No global mutable state outside an explicit compiler context, so module
  compilation can later run on several threads.
- Diagnostics carry a stable *slug* (such as `use-before-assign`) in addition to
  their message. Slugs are part of the compiler's external contract and are
  listed in `docs/diagnostics.md`, each with the spec section it enforces.
  Messages can be reworded freely.
- `--diagnostics=json` prints machine-readable diagnostics for the test runner.

### 2.3 Generating C

Generating C instead of machine code gives a working end-to-end compiler
quickly, gets optimization from the C compiler, and makes C interoperability
almost free: imported C types and functions are emitted by name, with the
original header included, so the bootstrap compiler never computes C struct
layouts.

Generated C must not have undefined behavior for any safe BunnyHopper program:

- integer overflow is checked with `__builtin_*_overflow` and wrapping
  operators are done in unsigned arithmetic;
- shifts, division and conversions are guarded as the spec requires;
- generated files compile with `-fno-strict-aliasing`, since `unsafe` code may
  cast pointers.

Generated C carries `#line` directives, so debuggers, C compiler messages and
panic stack traces refer to `.bhop` source lines rather than to generated code.

The test runner can compile every test with `-fsanitize=undefined,address`
(see 4.6), which catches undefined behavior in emitted code.

The native backends belong to the self-hosted compiler (roadmap phase 3).

### 2.4 Runtime

The runtime is written in C and linked into every program. The self-hosted
compiler reuses it at first.

- **Memory:** aligned per-task chunks with a header holding the owning task
  or frozen group and a frozen flag; non-atomic reference counts, and atomic
  counts for frozen groups; `freeze` with its self-containment check;
  per-task cycle collection by trial deletion; iterative destruction of long
  chains; exclusivity marks.
- **Errors and panics:** error return trace buffer per task; panic message and
  stack trace, then abort.
- **Tasks:** at first, each task is an OS thread. The language's semantics do
  not depend on tasks being lightweight, so this is a valid implementation,
  just a costly one. Scopes, cancellation, deadlines, channels and `select` are
  built on mutexes and condition variables. The M:N scheduler with its own
  stacks replaces this after the bootstrap (section 3, After the bootstrap)
  without changing any test.
- **`parallel for`:** a fixed thread pool. Running iterations in any order is
  allowed by the spec.

### 2.5 C header import

The bootstrap compiler reads headers through libclang, as the specification
requires (13.4), and translates functions, structs, unions, enums, typedefs
and global variables, plus object-like macros whose value is an integer or
string literal. Everything it cannot translate is skipped, and using a skipped
name reports which declaration was skipped and why. Writing a C parser is out
of scope, for the bootstrap compiler and for every later one.

Until the package manifest exists, include directories, macros and
libraries are passed on the command line (`-I`, `-D`, `-L`, `-l`;
test-contract section 1), for every header alike.

### 2.6 Repository layout

```
bootstrap/     the C compiler (bhopc)
runtime/       the C runtime, shared by both compilers
lib/std/       the standard library, in BunnyHopper
tests/
  conformance/<chapter>/   language tests, one rule per file (section 4)
  build/                   build cache and incremental compilation scenarios
  oracle/                  generators that check semantics against reference models
  run.py                   the test runner
docs/diagnostics.md        diagnostic slugs and the spec sections they enforce
```

## 3. Milestones

Each milestone ends with programs that run end to end and the conformance tests
for its chapters passing. Tests for a milestone are written from the spec
before the milestone is implemented (see 4.1).

| # | Milestone | Covers | Exit criteria |
|---|---|---|---|
| 0 | Foundations | test runner, diagnostics with slugs, driver skeleton, spec gaps in section 5 resolved | runner can run a test that fails |
| 1 | Syntax | lexer, parser for the whole language following Appendix A | every example in the spec parses; syntax error tests pass |
| 2 | Plain core | primitives, `vec`, `mat`, `complex`, `f16`, `bf16` and swizzles, structs, enums, untagged unions, arrays, slices, distinct types, tuples, functions, control flow, `if` and `match` expressions, `match` with guards, ranges, the built-in methods of arrays, slices and ranges (`len`, `contains`, `rev`, `step`), untyped constants and their types from expected types and later uses, traps, definite assignment, modules, module-level `var` and `let`, `@packed`, `@align`, `@extensible`, `@deprecated`, C emission, C header import (functions and primitive types), `kprint` with primitive arguments and `{}` placeholders | "hello, world" with `kprint`; arithmetic oracle passes |
| 3 | Errors | error unions, `try`, `catch`, `fail`, `errdefer`, `defer`, optionals, `??`, optional chaining (`?.`, `?[`), `!`, panics, error traces, contracts and `where` refinements of distinct types (run-time checks), explicit error wrappers | chapter 9 and 14 (run-time) tests pass |
| 4 | Generics | monomorphization, type inference of type arguments within bodies (expected types, later uses, function literal parameters), interfaces, constraints, derivable interfaces, `dyn`, `shared dyn`, user-defined methods and generic methods, declared kinds, `Iterator` and the `for` protocol, argument packs and forwarding them, `io.print`, format specifications in `kprint`, `fn` closures that borrow (passed as parameters, called, with types taken from the parameter type) | chapter 8 tests pass; `kprint` and `io.print` accept user types |
| 5 | Ownership | owned types, moves, last-use moves, `drop`, `take`, borrows, returned borrows, second-class rules, view structs, N-dimensional views and splitting (`split_at`, `split_rows`, `split_cols`), tuple results of borrows, the borrow rules of `fn` closures' captures, decorators | chapter 7.1–7.6 tests pass; `List` (with `List.from`), `Map`, `StringBuilder` in `std` |
| 6 | Managed memory | `ref`, `str`, reference counting, task heaps, `freeze`, `share`, `shared`, per-field exclusivity, cycle collection, `Weak[T]`, `once let`, `ref fn`, `shared fn` | chapter 7 tests pass; sanitizer run is clean |
| 7 | Separate compilation | interface hashing, build cache, early cutoff, deterministic output | `tests/build` scenarios pass; the build scaling tests ([test-contract.md](test-contract.md#6-scaling-tests) 6) pass: a rebuild after one body edit is flat in program size, and a build from an empty cache linear |
| 8 | Concurrency | tasks as threads, scopes, cancellation, channels, `select`, `Mutex`, `Atomic`, `task_local var`, `once let` across tasks, `parallel for`, `par.reduce`, kernel checks, closures in kernels, deferred `kprint` | chapter 11 and 12 (CPU) tests pass |
| 9 | Full C interop | structs, unions, enums, bitfields, `static inline` shims, variadic calls, nullability, `@export`, foreign-thread calls, values of raw pointer types | chapter 13 tests pass; std file and process APIs work over libc; the damaged-cache build scenario passes |
| 10 | Standard library | the std modules the self-hosted compiler needs and no milestone has given yet: `Set`, `Deque`, `Box`, `SortedMap`, `SortedSet` and `PriorityQueue` (`pkg/collections`, originally std), `parse_int`, `sort`, `Error` `is` and downcasts, `Error`'s `context`, `cause` and `trace` (spec 9.5; the `{}` form of an error with context and the type `trace()` returns are specified together with them), `Condvar`, `Semaphore`, the `time.deadline` decorator (std 7), `pkg/log` (library section 10) with the `Encoder` data model and `Encode` for the built-in types its field values need (std 9.2), the APIs milestone 9 deferred (`os.args_bytes`, `os.env_all`, `time.Timestamp` and `Metadata.modified`, `fs.Dir`, `io.eprint`, filling a `List`'s spare capacity), and whatever a survey of the compiler's needs adds | their std tests pass |
| 11 | Self-hosting (deferred, see below) | the compiler rewritten in BunnyHopper | stage 2 = stage 3; suite passes on both compilers |

Status: milestones 0–5 are in bhopc. Milestone 4 part 1 (methods,
generics and monomorphization, constant parameters, inference, interfaces,
constraints and conformance, borrowing `fn` closures) and part 2 (derived
`Eq`, `Ord`, `Clone` and `Format`, formatting and `io.print`, format
specifications, `dyn I` and `dyn mut I`, argument packs, the `for`
protocol) pass the milestone 4 suite, except one test in dispute
(`tests/DISPUTES.md`). `shared dyn` waits for `shared` (milestone 6), and
deriving `Hash`, `Encode` and `Decode` is not implemented yet.
Milestone 5 part 1 is in bhopc: owned types, moves and `use-after-move`,
`drop` and drop glue, `take` and `replace`, `match (move e)`, `split_at`,
and `List`, `Map` and `StringBuilder` written in BunnyHopper in
`lib/std/prelude/` (bootstrap/DESIGN.md 5.6). Part 2 is in bhopc too:
`&T` references and the `Map` methods that return them, view structs,
N-dimensional views and their splits, the borrow checker
(bootstrap/DESIGN.md 5.7, 5.8), decorators and `pure fn` closure types
(4.12). The milestone 5 suite passes. Every scaling test of `tests/scale/`
that bhopc can compile (all but `scope_spawn`, which waits for tasks)
grows linearly, in `bhopc check` and in
`bhopc build` with gcc and clang. Milestone 6 part 1 is in bhopc: `ref T`,
`new` and `try_new`, reference counting with last-use moves, iterative
destruction, `?ref` niches, `==` and `same`, `Weak`, `ref dyn`, `ref fn`,
and `str` as a managed type with the std.md 3 methods and `fmt.str`
(bootstrap/DESIGN.md 5.9). Part 2 is in bhopc too: the 7.6 marks and
keep-alive, `shared`, `share`, `freeze` and `try_freeze`, `shared dyn`
and `shared fn`, `Send` and `Storable`, `once let`, and the cycle
collector (bootstrap/DESIGN.md 5.10). The milestone 6 suite passes;
`task_local var` waits for tasks. Milestone 7 is in bhopc: the build cache and
build log of test-contract 7, with memos of whole runs, checks cached
per declaration and keyed by check interfaces, summaries of unchanged
modules, C cached per declaration and instance, one object per module,
and deterministic executables (bootstrap/DESIGN.md 9). The `tests/build`
scenarios and the build scaling generators pass. Milestone 8 part 1 is
in bhopc: every compile-time rule of chapters 11 and 12 (`scope`,
`spawn`, `Task[R]` and `join_op`, `select`, `task_local var`, `once let`,
the declarations of `Channel`, `Mutex`, `Atomic`, `Scope`, `Panic` and
their errors, `parallel for` parts and exits, the kernel subset,
recursion and the depth of closure specializations), with the lowering
to the task runtime's calls (bootstrap/DESIGN.md 7). Part 2 is in bhopc
and the runtime: tasks as threads, scopes, cancellation and deadlines,
`select`, `task_local
var`, `once let`, `parallel for` on `BHOP_WORKERS` worker threads with
its `kprint` ring, and kernel closure specializations. The chapter 11 and
12 suites pass, also under ThreadSanitizer. Values
of raw pointer types wait for chapter 13. Milestone 9 is in bhopc: C
structs, unions, enums, bitfields, `static inline` shims, variadic calls,
nullability, raw pointer values, `@export` and calls from foreign threads
(bootstrap/DESIGN.md 2.1, 2.2), and std/io's readers, writers and
standard streams, std/fs, std/fs/path and std/os written in BunnyHopper over
libc (bootstrap/DESIGN.md 7.14). The chapter 13 and std suites pass, and
so does the damaged-cache build scenario. Follow-up: file and pipe reads and
writes, and `poll`, are not cancellation points yet (bootstrap/DESIGN.md
7.14). Milestone 10's part B is in std and bhopc: `Set`, `Deque`, `Box`,
`ParseError`, `parse_int`, `parse_float`, std/sort, a public
`List.capacity`, `io.eprint`, `os.args_bytes`, `os.env_all`,
`time.Timestamp` with `time.wall`, `Metadata.modified` and the sandboxed
`fs.Dir` (bootstrap/DESIGN.md 5.6, 7.7, 7.14); their std tests pass.
Milestone 10 part A is in bhopc: `Error` is managed, with its
members `downcast`, `context`, `cause`, `trace` and `Error.from` (std/prelude,
bootstrap/DESIGN.md 5.6), `Condvar` and `Semaphore` in std/sync (7.8),
and `time.deadline` (7.7); their tests pass. Milestone 10 part C is in
std and bhopc: std/encoding's `Encoder` model with `Encode` for the
built-in types, derived `Encode`, and std/log with its `Text`,
`JsonLines` and `Discard` backends, the default logger, `with`, `named`,
`at` and multi-routes (bootstrap/DESIGN.md 4.9, 7.14); the log tests
pass. Derived `Decode` and std/json wait. Milestone 10 part D is in
the library and bhopc (originally std/collections, now pkg/collections): `SortedMap` and `SortedSet` on a B-tree
and `PriorityQueue` on a binary heap, `Map` and `Set` as insertion-ordered
hash tables over std/hash, and `for ((k, mut v) in m)` over both maps
(bootstrap/DESIGN.md 5.6); their tests pass, and `map_many_keys` checks
the hash table's cost at run time. Milestone 10 is done (2026-10-28): the
whole suite passes in every mode. Left for later: std/hash has no
per-process seed, and `is` and `downcast` cannot identify the runtime's
own errors (bootstrap/DESIGN.md 11). Before milestone 11, as preparation
for self-hosting, bhopc gained the `move e` expression, partial moves out
of owned locals, payload-to-enum conversion, `match (mut e)` and
`if let (p = mut e)`, inferred moving matches and `if let`, and inferred
and explicit consuming `for` loops over arrays and the std collections
(bootstrap/DESIGN.md 4.20); their tests pass.
Also before milestone 11: stacks reserved as one range up to a maximum
(spec 11.1), and passing large borrowed arguments and receivers by pointer,
with results built in place in the caller's destination, so that a
recursive function's frame holds no copies of what it only reads.
Then, still before milestone 11, the M:N scheduler (below, moved ahead of
self-hosting, planned in [scheduler-plan.md](scheduler-plan.md)), while sample apps, and real programs where possible, keep
testing the language: tasks as cheap as the spec promises let the
concurrent ones (a crawler, a server) run at the scale they are written
for. The scheduler was done on 2026-11-02.
Milestone 11 is deferred with no date (2026-11-02). Sample apps,
performance work, developer tools (a language server, a tool interface for
coding agents) and verification work in Lean come first, all on bhopc
([roadmap.md](roadmap.md#self-hosting-long-term)).

Milestones 2–6 are the bulk of the work. A rough size estimate for the
bootstrap compiler is 30–40k lines of C, plus 8–10k lines of runtime.

### After the bootstrap

The self-hosted compiler reuses the C runtime at first (2.4), so runtime
work after milestone 11 still serves it. The M:N scheduler comes before
milestone 11 (above), done in bhopc and the C runtime: tasks on `BHOP_WORKERS` worker threads with their own
stacks, per-object locks and per-scope waiter lists in place of the global
runtime lock (bootstrap/DESIGN.md 11). Its suspend-and-wake primitive must
stay general enough for a device driver's completion callback to wake a
task ([gpu-kernels-study.md](gpu-kernels-study.md) 7.4). Its compiler side
is that generated code reaches per-task state through a task pointer
reloaded after any call that may block, never through a thread-local
whose address the C compiler may keep across a migration, and asks a task
to yield at function entry through the stack check
([scheduler-plan.md](scheduler-plan.md)).

## 4. The test suite

The test suite is a specification of the language in executable form. It is
small and precise rather than large: a few hundred tests, each of which checks
a rule a user depends on, are worth more than thousands that restate what the
code does.

### 4.1 Principles

1. **Test the contract, never the implementation.** A test observes only what a
   user of the compiler can observe: whether a program compiles, which
   diagnostics it produces (by slug and line), what it prints, its exit status,
   and where it panics. Tests never inspect tokens, ASTs, KIR, generated C, or
   internal functions.
2. **Every test cites the spec.** Each test names the section that requires the
   behavior. If no section can be cited, either the spec is missing a rule (fix
   the spec) or the test is about the implementation (delete it). Tooling
   tests cite the tooling documents instead.
3. **Expected results come from the spec, not from the compiler.** Expected
   output is written by reasoning from the spec, or computed by an independent
   reference model (4.4). There is no "accept current output" workflow: a
   snapshot of what the compiler happens to do only proves the compiler is
   consistent with itself.
4. **Test boundaries in pairs.** Every rule that rejects programs is tested
   with the smallest program it rejects *and* the closest program it accepts.
   A rule tested only on the rejecting side passes for a compiler that rejects
   too much; a test of only the accepting side passes for one that checks
   nothing.
5. **Choose inputs that tell bugs apart.** Pick values for which plausible
   wrong implementations give different output. A drop-order test with two
   values cannot tell "reverse order" from "reverse declaration order"; an
   overflow test with small values passes even if arithmetic is silently done
   in 64 bits.
6. **One rule per test file.** A file may contain several cases of the same
   rule. When it fails, the file name and spec citation should say what broke.
7. **Survive the rewrite.** The same suite runs, unchanged, against the
   bootstrap and the self-hosted compiler. A test that would need editing when
   the compiler is rewritten is testing the implementation.
8. **Each new test must catch something the others don't.** Before adding a
   test, name the bug it would catch that no existing test catches. If none
   comes to mind, don't add it.
9. **Observe through the language.** Behavior such as "this object is freed
   now" is observed through the language itself: an owned field whose `drop`
   prints. A small `std/testing` module provides the few observations the
   language cannot make by itself, such as counting allocations to check that a
   borrowed closure never allocates. Its API is documented
   ([std.md](std.md#11-testing)) and stable.
10. **Fail for the right reason.** A test that expects a compile error must
    otherwise be a valid program, so it cannot pass because of an unrelated
    error. The runner rejects any diagnostic that is not annotated.

### 4.2 Test format

A test is a `.bhop` file, or a directory with a `main.bhop` for multi-module
tests. Expectations are written in comments.

A compile-time test annotates the lines where diagnostics are expected. The
runner checks that exactly the annotated diagnostics occur:

```c
// Spec: 4.1 Bindings (Initialization)
// A local must be assigned on every path before it is read.

fn both_paths(c: bool) i64 {
    var t: i64;
    if (c) { t = 1; } else { t = 2; }
    return t;                     // accepted: assigned on both paths
}

fn one_path(c: bool) i64 {
    var t: i64;
    if (c) { t = 1; }
    return t;                     //~ error[use-before-assign]
}
```

Tests written before milestone 4 print with `kprint` (output to standard
error), since `io.print` needs interfaces. The runner checks standard output
and standard error separately.

A run-time test states its expected output and exit status:

```c
// Spec: 7.2 Moves
// An owned value passed to a `move` parameter belongs to the callee, so it
// is dropped when the callee returns, before the caller continues.
// expect-stdout:
//   consume a
//   drop a
//   after
//   drop b
```

A panic test marks the line that must trap, so the test also checks that the
reported location is correct:

```c
// Spec: 5.3 Arithmetic
// expect-panic: integer-overflow
pub fn main() {
    let x: u8 = 200;
    let y = x + 100;              //~ panic
}
```

### 4.3 Kinds of tests

- **Conformance tests** (`tests/conformance`): the bulk of the suite, one
  directory per spec chapter.
- **Build tests** (`tests/build`): scenarios of several steps, each editing
  files and rebuilding with one build cache. The compiler's machine-readable
  log of which declarations were type-checked and which functions and
  instances were compiled is part of its contract
  ([test-contract.md](test-contract.md#7-build-tests) 7), so these tests
  check early cutoff directly: editing a function body recompiles one
  function; changing a private type does not re-check importers; changing a
  `pub` signature does, which the diagnostics it causes show. The runner
  also builds every step from scratch in another directory and requires the
  same diagnostics and a byte-identical executable.
- **Oracle tests** (`tests/oracle`): generators that produce BunnyHopper programs
  together with their expected output, computed by an independent reference
  model of the spec. Generated tests are acceptable here because the expected
  results come from the model, not from the compiler.
- **Self-host test:** stage 2 and stage 3 are identical.

### 4.4 Reference models

Where the spec defines precise semantics over a large input space, a small
model written directly from the spec (in Python) generates cases and expected
results:

- integer arithmetic, wrapping operators, shifts, conversions and their traps,
  for every width;
- floating-point to integer conversions and their traps;
- vector and matrix operations;
- evaluation order of operands and arguments, using functions with printed
  side effects.

### 4.5 Robustness

- The compiler must never crash or hang. A fuzzer feeds it mutated test
  programs; every input must either compile or produce diagnostics. The
  compiler is built with AddressSanitizer and UndefinedBehaviorSanitizer for
  fuzzing.
- Fuzzing finds crashes, not wrong answers. Each crash it finds is reduced to a
  small program and added to the conformance suite only if it exposes a rule
  that no test covered.

### 4.6 Checking the tests themselves

- **Spec coverage:** a script lists every spec section and the tests that
  cite it. Untested sections are visible; line coverage of the compiler is not
  the measure.
- **Mutation audits:** periodically, the compiler is mutated (a check removed,
  a condition inverted, a drop skipped) and the suite run. A mutation that no
  test catches points at a rule that is not really tested.
- **Sanitized runs:** run-time tests are compiled with sanitizers in CI. A test
  that passes but triggers undefined behavior in generated code is a failure.

### 4.7 What not to write

- Tests of internal data structures, ASTs, IR, or generated C.
- Golden files of compiler output, apart from the diagnostic rendering format.
- Tests whose expected value was copied from the compiler's output.
- Tests that pass for both a correct and a plausibly wrong implementation.
- Many near-identical cases of the same rule, unless they come from a
  reference model.

Unit tests in C are allowed only for runtime components with a contract of
their own that BunnyHopper programs cannot exercise well, such as the scheduler
under stress. They test the component's public C API.

## 5. Spec gaps to resolve first

Writing tests from the spec will find gaps. These are known already:

1. **Formatted printing.** Resolved: argument packs
   ([4.2](../spec/04-declarations.md#argument-packs)) for ordinary code, and
   `kprint` ([12.7](../spec/12-kernels.md#127-kernel-output-kprint)) for kernels.
2. **A grammar appendix.** Resolved: [Appendix A](../spec/A-grammar.md),
   checked to be LALR(1) by `tools/grammar/check.py`, which also parses every
   example in the spec.
3. **The minimal standard library.** Resolved: [std.md](std.md) designs the
   standard library; its core tier is what the compiler and tests need.
4. **Interim build configuration.** Until the manifest exists, the compiler
   takes include directories, macros and libraries on the command line
   (test-contract section 1).
5. **Diagnostic slugs.** `docs/diagnostics.md` starts with the slugs the first
   tests need and grows with the checker.
