# pkg/bhopvm

`pkg/bhopvm` is an embeddable, statically typed, capability-scoped bytecode VM for **BunnyHopper Script** — a safe subset of BunnyHopper designed for sandboxing AI coding agents, user scripts, and plugins with zero Docker/VM overhead.

## String offsets

`s.len()` and `s.slice(start, end)` count Unicode scalars, not grapheme clusters.
For byte parsers, use `s.byte_len()`, `s.byte_at(i)` and `s.slice_bytes(start, end)`.
Both slices are half-open. Invalid ranges and byte endpoints inside a scalar
trap with `IndexOutOfBounds`. Memory limits still count bytes.

## Safety guarantees
- **Strict BunnyHopper subset**: BunnyHopper Script is statically typed and matches BunnyHopper's syntax and idioms — `i64`, `f64`, `bool`, `str`, `StringBuilder`, `fmt.str`, `List[T]`, `Map[str, V]`, `?T` (`null`, `??`, `!`, `if let`), `T ! E` (`fail`, `try`, `catch`), `struct` (with methods), `enum` (`match`, `is`), and `panic(msg)`.
- **Independent bytecode verifier (`verify`)**: verifies register bounds, register type preservation, jump targets, constant/struct/enum/function/host indices, and function termination (`Ret`/`Trap`) independently of the compiler.
- **Total, deterministic small-step semantics**:
  - Fuel metering (`OutOfFuel`)
  - Memory byte metering (`OutOfMemory`)
  - Call-depth cap (`StackOverflow`)
  - Checked `i64` arithmetic (`IntOverflow`, `DivByZero`)
  - Bounds-checked collections and safe unwraps (`IndexOutOfBounds`, `NullUnwrap`, `BadResultUnwrap`, `BadEnumTag`)
- **Capability-only I/O**: scripts have zero ambient filesystem/network/process access; they can only call host functions explicitly registered via `Vm.register_fn`.

## Architecture (JIT- & Lean-ready)
- `types.bhop` — `ValType`, `Value`, `VmConfig`, `VmStats`, `TrapKind`, `VmError`
- `bytecode.bhop` — fixed-shape, type-specialized register ISA (`Op`, `Inst`, `FnProto`, `Program`)
- `verify.bhop` — independent static verifier mirroring progress & preservation invariants
- `lexer.bhop` & `compile.bhop` — BunnyHopper Script lexer, parser, static type checker, and register compiler
- `vm.bhop` — fuel/memory-metered small-step execution engine
