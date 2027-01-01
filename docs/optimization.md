# Optimization and code generation

This document describes the self-hosted compiler's optimization goals and
design. The C11 bootstrap compiler also optimizes KIR and LIR and emits
native code. See [Native optimization interactions](native-optimization-interactions.md)
for a comparison of the two pipelines and measured examples.

## 1. Goals

1. **Build cost scales with the size of the change, in every build mode.**
   Codebases of a billion lines and more will become common as language models
   generate software at scale. A release build of such a codebase must be
   incremental, cacheable and parallel, just like a development build.
2. **Hot loops compile like C, or better.** The language gives the optimizer
   facts that C compilers must guess at or cannot know, such as exclusivity
   of mutable borrows and borrows that can't be stored.
3. **The whole toolchain is our own.** There is no LLVM. Code generators for
   CPUs, PTX text for NVIDIA GPUs and Metal Shading Language source are part of
   the compiler, so compile speed, caching and determinism are under our
   control end to end.
4. **The optimizer never changes a program's meaning.** Every optimization is
   justified by the specification, and is tested as described in section 7.

### Why not LLVM

LLVM is usually the largest cost in Rust and Swift release builds, its
link-time optimization is the slowest step of large C++ builds, and its
compile time cannot be bounded per function. It is also a very large
dependency that changes often. A compiler of our own can be designed around
function-level caching from the start, can bound the time spent on each
function, and can use BunnyHopper's semantics directly instead of encoding them
as LLVM attributes. Go shows that a self-written backend can produce good code
at a fraction of LLVM's compile time; the work is substantial, but it is work
that parallelizes well.

## 2. Build modes

| Mode | Backend | Optimizations | Purpose |
|---|---|---|---|
| development | fast | KIR passes that change cost classes (section 3); fast instruction selection and register allocation | the edit-compile-run loop |
| release | optimizing | everything in sections 3–4 | shipped binaries, benchmarks |

Both modes produce code with the same meaning (see 5.3 in the spec), and both
use the same calling convention, so object code from either can be linked
together. This allows mixed builds: a release build can compile cold code with
the fast backend and spend optimization time only on code that a profile shows
to be hot.

## 3. Optimizations in every build (KIR)

These are local to a function, cheap, and change the cost of code by a large
factor, so they run even in development builds:

- **Reference counting:** borrowed parameters never touch counts; values are
  moved at their last use; a `drop` followed by an allocation of the same size
  reuses the memory in place (Perceus reuse analysis, as in Koka).
- **Exclusivity checks:** omitted when the reachability rule shows the callee
  cannot reach the object; hoisted out of loops that cannot reach it otherwise.
- **Drop elaboration:** `drop` calls are placed statically, so dynamic drop
  flags are rare.
- **Monomorphization:** generic code is specialized, with no boxing.
- **`parallel for` vectorization:** iteration order is unspecified, so the body
  is vectorized across SIMD lanes directly (as in ISPC), without dependence
  analysis.

## 4. The optimizing pipeline

### 4.1 Intermediate representations

```
KIR (places, moves, drops; BunnyHopper semantics)
  └─▶ SSA IR (generic operations)      ─ machine-independent optimizations
        └─▶ SSA IR (lowered operations) ─ target rewrite rules
              └─▶ machine code          ─ register allocation, scheduling, layout
```

As in Go, one SSA representation is used from generic to lowered form.
Peephole optimizations and instruction selection are written as rewrite rules
in a small rule language, compiled into the compiler. Rules are data, so they
can be checked mechanically (section 7).

### 4.2 Optimizations needing BunnyHopper semantics

These run on KIR, before lowering, because a generic SSA optimizer cannot see
the facts they rely on:

- **Bounds check elimination** from ranges in `for` loops, slice lengths, and
  facts proven by comparisons, as in Go's `prove` pass.
- **Escape analysis:** lending a `ref` lends the reference itself, and a
  callee may copy it into a field or a collection, so passing an object to a
  borrow parameter does not keep it from escaping. A `ref` object can live on
  the stack, or be replaced by its fields, only when the reference is never
  passed to a callee, or only to callees whose summaries show that they retain
  neither that parameter nor anything reached from it. These are the same
  per-function summaries used for reference count pairing, cached as in
  section 5.
- **Reference count pairing across calls,** using per-function summaries.
- **Devirtualization** of `dyn` calls when one concrete type reaches the call
  within the function being compiled, including after inlining. Which types
  reach a call elsewhere in the program is never used (see 4.4).
- **Contracts as facts:** a contract proven by the verifier may be used as an
  assumption. An unproven contract is never used, so a wrong contract cannot
  become undefined behavior.
- **Alias facts:** the storage a `mut` parameter or `&mut T` denotes is
  exclusive; a plain value cannot be reached through anything else; the
  storage a borrow parameter denotes is read-only. These facts stop at a
  `ref`: an object reached through a `ref` is a mutable place (spec 6.2),
  even through a borrow parameter, and may be aliased by other parameters and
  captures. Writes to such objects, including those made by callees, are
  treated as possibly aliasing unless type reachability rules them out, as in
  the exclusivity check elision of spec 7.6.

### 4.3 Machine-independent and machine optimizations

The catalogue of SSA optimizations will be chosen from a survey of what Go and
LLVM do and what each optimization is worth in practice. The expected core:

- inlining with a size budget, guided by profiles when available;
- scalar replacement of aggregates and promotion of memory to registers;
- constant propagation, global value numbering and common subexpression
  elimination;
- dead code and dead store elimination;
- loop-invariant code motion, induction variable simplification, strength
  reduction, limited unrolling;
- control-flow simplification, branch fusion and jump threading;
- instruction selection by rewrite rules, a register allocator of good quality
  (linear scan in development builds), instruction scheduling, block layout.

Floating-point operations are never reassociated or contracted (spec 5.3).
Traps are never removed unless proven unreachable, and may be moved earlier
only as the spec allows (spec 9.10).

### 4.4 Bounded compile time

Every pass must be close to linear in the size of the function, or have an
explicit budget beyond which it stops (inline growth, value numbering, loop
unrolling). The compile time of a function must not depend on the rest of the
program, apart from the summaries and inlined bodies it uses.

The bootstrap compiler shows why we cannot rely on the C compiler for this.
gcc 15's identical code folding of variables, on at `-O2`, costs the square
of the equal constants one function names: one function naming 8000, 16000
and 32000 of them compiled in 3.7, 13.9 and 65.8 s, and a scaling test at
n = 16000 went from 5 s at `-O1` to 21 s at `-O2`. bhopc turns that pass off
(bootstrap/DESIGN.md 8); each such pass found has to be found and turned off
by hand.

## 5. Incremental and cross-module optimization

- Each function is compiled independently, in parallel, and cached by its own
  hash plus the hashes of everything it depends on: the interfaces it uses, the
  summaries of its callees, and the bodies of the functions inlined into it.
- Cross-module inlining is decided by the compiler on KIR, from function
  summaries. There is no link-time optimization step, and the linker does only
  plain linking.
- Editing a function body recompiles that function and the callers that
  inlined it, and nothing else.
- Build outputs are deterministic and content-addressed, so a shared cache
  compiles each function once for everyone who builds it.

**In the bootstrap compiler.** bhopc writes one C file per module
(bootstrap/DESIGN.md 9.9) and inlines across modules only the functions
marked `@inline` (spec 4.7), and the instances of `@inline` generic
functions and methods, at every `--opt` level except `debug`. A module's C
file gets its own copy of each `@inline` function its code calls, and of
those that these call in turn, so the C compiler can inline it there. The
copied function's code becomes part of the key of the module's C file, so
editing an `@inline` body rebuilds the C files of the modules that call it
and editing any other body rebuilds none. The declaration chooses that
cost, where a size heuristic would hide it, which matters at the scale of
section 4.4. Small std functions on hot paths, such as `List.len`,
`List.push`, `List.pop` and `List.extend_from`, `StringBuilder.push`, and
the decoders of scalar types, are marked. At the default level gcc inlines
only functions declared `inline`, so a call in a hot loop that is not
marked stays a call even within one module.
Whether the optimizing backend keeps `@inline` as the only way across
modules, or decides from summaries as above, is still open.

## 6. Calling convention

Functions that are not `@export` and not imported from C use the BunnyHopper
calling convention. The language leaves it unspecified (spec 13.3), but the
implementation fixes it for each target and documents it, so that both
backends, every optimization level, and future compiler versions can link
together. It includes returning error unions in separate registers (spec 9.1).

## 7. Testing the optimizer

For loop SIMD, see [checking native loop vectorization](vectorization.md)
for `--optimization-report=json`, the codegen suite and explicit vector alternatives.

An optimizer bug is a miscompilation: a correct program that does the wrong
thing. The test strategy follows the contract in
[test-contract.md](test-contract.md), with oracles suited to
optimization:

- **Every conformance and oracle test runs in every mode.** The same program
  must produce the same output under every backend, optimization level and
  target. Traps must be reported at the same location, and because a trap may
  never move before an observable effect (spec 9.10), the output before the
  trap must be identical too.
- **Random program generation.** A generator, in the style of Csmith, produces
  valid BunnyHopper programs with deterministic output. Each is run under every
  configuration, and any difference is a bug. Failing programs are reduced
  automatically to a small test case.
- **Rewrite rules are proven.** Every peephole and lowering rule is checked
  with an SMT solver for all operand values and bit widths before it is
  accepted, in the manner of Alive2 for LLVM.
- **Cross-target runs.** Generated programs run on x86-64 and AArch64 (under
  emulation where needed) and must agree.
- **Performance is tracked, not asserted.** Benchmarks of run time and compile
  time per pass are recorded for every change, with regressions flagged for
  review. They are not part of the pass/fail suite.

## 8. Next steps

1. Survey Go's SSA backend and LLVM's pass pipeline: which optimizations they
   have, which matter most for typical code, and what they cost in compile
   time. Decide the catalogue in 4.3 from the results.
2. Specify the BunnyHopper calling convention for x86-64 and AArch64.
3. Design the rewrite rule language and its SMT checker.
4. Measure throughput targets for each backend on generated code once the
   self-hosted front end exists.
