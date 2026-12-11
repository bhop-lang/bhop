# Native Backend Architecture (Stage 2)

This document defines the architecture for `bhopc`'s native code generator
(`--backend=native`), designed to complement the C11 bootstrap backend and
eliminate external C compiler / `/usr/include` dependencies for pure BunnyHopper
programs.

## Goals

1. **Fast cold builds**: compile `pkg/re` and `pkg/http` directly from KIR to
   native object files without invoking `cc` on generated C, targeting Go-class
   compile times.
2. **First-class debuggers & binary tools**: standard frame pointers
   (`x29`/`x30` on ARM64, `rbp` on x86-64), platform C ABI (`AAPCS64` on
   macOS/Linux ARM64, `SysV AMD64` on Linux x86-64), real Mach-O / ELF symbol
   tables, basic DWARF `.eh_frame`, and DWARF `.debug_line`.
3. **Fast task cancellation**: stack-threaded cleanup frames for owned locals
   (~5 ns/frame unwind, zero external `libunwind`/LSDA dependency, zero cost in
   scalar/leaf functions).
4. **Multi-target cleanliness**: a single target-independent **LIR (Low IR)**
   between KIR and machine-code emitters so ARM64 (Mach-O first) and x86-64
   (ELF, testable via Docker) share all semantic lowering.

## Pipeline

```
Source (.bhop)
  └─▶ AST ─▶ Typecheck ─▶ KIR (high-level CFG, places, monomorphized)
                            ├─▶ [C backend] cgen.c ─▶ cc ─▶ native binary
                            └─▶ [Native backend]
                                  └─▶ LIR (concrete types, byte offsets, explicit calls/traps)
                                        ├─▶ ARM64 emitter ─▶ Mach-O .o ─▶ link w/ libbhop_rt.a
                                        └─▶ x86-64 emitter ─▶ ELF .o   ─▶ link w/ libbhop_rt.a
```

## Why LIR sits between KIR and machine code

KIR is a place-based MIR (like Rust's MIR) with high-level constructs
(`KR_VIEW`, `KR_LANES`, `KR_BUF`, `KS_FORMAT`, `KS_ONCE`, abstract `KP_FIELD`
projections, and synthesized glue emitted by `cgen.c`). LIR lowers those once
into concrete machine primitives:

- **Concrete scalar types**: `LT_VOID`, `LT_I8`, `LT_I16`, `LT_I32`, `LT_I64`,
  `LT_F32`, `LT_F64`, `LT_PTR`.
- **Explicit stack slots**: every local or aggregate has a byte-sized,
  aligned `LirSlot`; field/tuple/variant/optional/error-union projections become
  constant byte offsets computed by `types.c`.
- **Flat instruction list per basic block**: constants, slot addresses,
  loads/stores, integer/float arithmetic (with explicit overflow/div-zero
  traps), comparisons, casts, `memcpy`, direct/indirect calls, and `bhop_rt`
  runtime calls.
- **Explicit read-only data pool** (`.rodata` / `__TEXT,__const`) for string
  literals, panic messages, and vtables.

## Calling convention & ABI

BunnyHopper-to-BunnyHopper calls use the internal convention in `lir_lower.c`.
At the Linux x86-64 C boundary the emitter uses System V AMD64 for
`extern fn` calls, indirect C callbacks and exported functions. It classifies
the fields of small aggregates into integer and SSE eightbytes. If either
register class runs out, the entire argument goes on the stack. Large or
unaligned arguments are copied onto the stack by value. For a memory-class
result the caller supplies the destination in `rdi` and the callee returns
that address in `rax`.

The Linux emitter uses SSE2 as its instruction baseline. Some operations
that have no SSE2 instruction, including fused multiply-add, call libm.
The x86-64 allocator can keep private scalar slots in registers across basic
blocks and preserve live values in callee-saved registers across calls. It
also assigns XMM registers to eligible packed values and folds memory
operands into arithmetic instructions.

## Linux execution coverage

The initial bring-up compared the same compiler and tests on x86-64 hardware
and under AArch64 Linux user-mode QEMU. The table records that earlier run.
The conformance runner built executable cases with `--backend=native`.

| Conformance cases | Linux x86-64 passed | Linux AArch64 passed | Total |
|---|---:|---:|---:|
| Compile and execute | 993 | 931 | 1,341 |
| Check only | 1,405 | 1,405 | 1,405 |

Every case passing on AArch64 passed on x86-64. Of the 348 executable
cases failing on both targets, 180 produced an unsupported-lowering
diagnostic on x86-64. Examples include view construction and operations on
aggregate rvalues. The remaining cases include runtime behavior, panic
reporting and timeouts. QEMU timing and the runner's time limits affect
this comparison.

At compiler revision `3d119f07`, the full Linux x86-64 native conformance
run at `--opt=3` passed 2,447 cases and failed 304. The same-host performance
comparison covers ten algorithms, sixteen JSON workloads, six regex workloads
and six KV workloads. [Benchmark results and reproduction commands](../tools/bench/results/native-vs-c-linux-x86-64-review.md)

## Fast task-cancellation cleanup

Rather than generating platform-specific DWARF LSDA tables and relying on
`libunwind`, functions that own droppable locals push a 3-word cleanup node
onto the stack (`prev`, `drop_fn`, `frame_ptr`) linked into `bhop_cur`'s
cleanup chain. Functions with no droppable locals emit zero cleanup
instructions. On `scope` cancellation, `bhop_rt.c` walks the chain in ~5 ns per
frame and invokes each frame's drop routine before returning to the task root.
Debuggers continue to unwind via standard frame pointers and basic `.eh_frame`.

## Milestones

| Milestone | Scope | Verification |
|---|---|---|
| **M1 (Foundation)** | Exact byte-offset layout APIs in `types.c`; core LIR (`lir.h`, `lir_lower.c`); ARM64 instruction encoder (`arm64_emit.c`); Mach-O 64-bit `.o` writer (`macho_emit.c`); `--backend=native` + `--dump-lir`. Integers, booleans, arithmetic (incl. checked overflow/div0), control flow (`if`/`while`/`for`/`match` on ints), direct calls, recursion, `main() i32` / `main() void`, `panic` traps. | Native ARM64 binaries execute & match C backend; `otool -tv` and `nm` verify Mach-O + FP prologue. |
| **M2 (Aggregates & Memory)** | Structs, tuples, fixed arrays, slices, `str`, enums, `?T`, `T ! E`, floats (`f32`/`f64`), `KR_REF`/`KP_DEREF`, globals, `io.print` / `kprint`. | Core milestone 1–3 conformance tests pass under `--backend=native`. |
| **M3 (Ownership & Concurrency)** | Drop glue, stack-threaded cancellation cleanup frames, `List`/`Map`/`Box`/`shared`, `spawn`/`scope`/`select`. | Concurrency & drop conformance tests pass natively. |
| **M4 (Closures, `dyn`, & Packages)** | `fn`/`shared fn`, `dyn` vtables, `KR_BUF`/`KR_VIEW`/`KR_LANES`, `extern fn`, `pkg/re` & `pkg/http`. | `tests/packages/re/basic.bhop` and `tests/packages/http/server.bhop` pass natively. |
| **M5 (Codegen Quality & Debug Info)** | `mem2reg` SSA promotion, linear-scan register allocator, DWARF `.eh_frame` & `.debug_line`. | `lldb` line stepping + benchmark parity vs `cc -O1`. |
| **M6 (x86-64 ELF)** | `x86_64_emit.c` + `elf_emit.c`, verified in Linux x86-64 Docker container. | Cross-platform native backend tests pass on Linux x86-64. |
