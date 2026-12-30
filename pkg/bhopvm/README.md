# pkg/bhopvm

`pkg/bhopvm` is an embeddable, statically typed, capability-scoped bytecode VM and tiered JIT for **BunnyHopper**, designed for sandboxing LLM agents, user scripts, and plugins with sub-millisecond startup and zero container/VM overhead.

## Pipeline

Scripts are compiled through the real `pkg/compiler` frontend (`parse` -> `SandboxPolicy` -> `sema` -> `KIR`, with an in-memory `StdSourceCache` for fast warm compiles), lowered from KIR into a fixed-shape register bytecode (`kir_to_vm.bhop`), **independently verified** by `verify.bhop`, and executed on the handle-heap interpreter (`vm.bhop`) or Tier-0/Tier-1 JIT (`jit.bhop`, `jit_arm64.bhop`, `jit_x86_64.bhop`, `jit_tier1.bhop`).

## Safety guarantees
- **Full BunnyHopper Script Profile**: statically typed BunnyHopper via `pkg/compiler` — primitives, `str`, `StringBuilder`, `fmt.str`, `List[T]`, slices `[]T`, `Map[str, V]`, `?T`, `T ! E`, generics, `struct`, `enum`, closures (`fn(...) R`), `dyn Interface`, and cooperative VM tasks (`spawn`/`join`).
- **AST-level `SandboxPolicy`**: rejects `unsafe`, `extern`, `asm`, `@c_import`, raw pointers, and host I/O imports (`std/fs`, `std/os`, `std/net`, `std/process`, etc.) before typechecking.
- **Independent bytecode verifier (`verify.bhop`)**: verifies register bounds, register type preservation, jump targets, constant/struct/enum/vtable/function/host indices, and function termination (`Ret`/`Trap`) independently of the compiler.
- **Total, deterministic small-step semantics**:
  - Fuel metering (`OutOfFuel`)
  - Memory byte metering (`OutOfMemory`)
  - Call-depth cap (`StackOverflow`)
  - Task-count cap (`TaskLimit`)
  - Checked `i64` arithmetic (`IntOverflow`, `DivByZero`)
  - Bounds-checked collections and safe unwraps (`IndexOutOfBounds`, `NullUnwrap`, `BadResultUnwrap`, `BadEnumTag`)
- **Capability-only I/O**: scripts have zero ambient filesystem/network/process access; they can only call host functions explicitly registered via `Vm.register_fn` (exposed to scripts as pure safe prelude stubs lowered to `Op.CallHost`).

## String offsets

`s.len()` and `s.slice(start, end)` count Unicode scalars, not grapheme clusters.
For byte parsers, use `s.byte_len()`, `s.byte_at(i)` / `s.as_bytes()[i]` and `s.slice_bytes(start, end)`.
Both slices are half-open. Invalid ranges and byte endpoints inside a scalar
trap with `IndexOutOfBounds`. Memory limits still count bytes.

## Architecture
- `types.bhop` — `ValType`, `Value`, `VmConfig`, `VmStats`, `TrapKind`, `VmError`
- `bytecode.bhop` — fixed-shape, type-specialized register ISA (`Op`, `Inst`, `FnProto`, `Program`)
- `kir_to_vm.bhop` — `pkg/compiler` KIR-to-verified-bytecode lowerer
- `verify.bhop` — independent static verifier (small TCB) mirroring progress & preservation invariants
- `vm.bhop` — fuel/memory-metered handle-heap interpreter
- `jit.bhop`, `jit_arm64.bhop`, `jit_x86_64.bhop`, `jit_tier1.bhop` — Tier-0 baseline and Tier-1 optimizing JIT over verified bytecode
- `cmd/bhopvm/main.bhop` — standalone sandboxed script runner CLI (`--interp`, `--fuel`, `--mem`, `--stats`)
