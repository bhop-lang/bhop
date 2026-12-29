# The bootstrap compiler (`bhopc`)

This directory contains the working BunnyHopper compiler. It is called the
**bootstrap compiler** because it is built with a C toolchain, without
needing an existing BunnyHopper compiler. Use it to check `.bhop` source files
and build programs while the language and its other implementations develop.

`bhopc` checks BunnyHopper programs and emits native machine code directly by default
on macOS AArch64, Linux AArch64 and x86-64, and Windows AArch64. Pass
`--backend=c` to translate the program to C and invoke GCC or Clang instead
(which is also selected automatically on targets without a native emitter, or
when using `--emit-c`, `--cache`, `--lto`, or `--sanitize`). Linux x86-64 uses the System V
calling convention for C scalars and aggregates, and SSE2 for packed operations. The two emitters share lowering,
overflow checks and loop optimization. The x86-64 C boundary handles mixed
integer and floating-point fields, stack arguments and hidden return buffers.

Run `make conformance` (or `make conformance TEST_ARGS=--backend=c` for the C
backend) to test against the specification. The optimizer and soundness suites
also execute generated programs and inspect the resulting machine code.

```sh
python3 tests/driver/native-opt.py
python3 tests/driver/native-soundness.py
```

Both backends link with the runtime, which supplies task scheduling
and memory management.
[BunnyHopper runtime](../runtime/README.md)

## Building and testing

All commands in this guide run from the **repository root**, not from
`bootstrap/`.

### Requirements

The build supports Linux and macOS on x86-64 and AArch64 (including Apple
Silicon). Install GNU Make, GCC or Clang, a linker, and an archiver:

- **Debian/Ubuntu:** `sudo apt-get install build-essential`.
- **macOS:** `xcode-select --install` installs the Xcode Command Line Tools.

The compiler is written in C11 with GCC/Clang extensions. It uses the C
library and platform-specific runtime facilities. Unix builds use the math
library, POSIX threads, and dynamic loading. Generated
Linux programs also link `libatomic`, provided by the usual GCC toolchain;
on macOS the compiler runtime supplies atomic operations.

Python 3 is required for test scripts.

### Windows port status

On a fresh Windows ARM64 machine, install the Windows SDK and the ARM64 Visual C++
libraries through Visual Studio Build Tools. If Build Tools is already installed,
use Visual Studio Installer's Modify action to add any missing components.

```powershell
winget install --exact --id Microsoft.VisualStudio.2022.BuildTools --source winget --override "--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --add Microsoft.VisualStudio.Component.VC.Tools.ARM64 --add Microsoft.VisualStudio.Component.Windows11SDK.26100"
```

Install LLVM and GNU Make through WinGet, then build from the repository root:

```powershell
winget install --exact --id LLVM.LLVM --architecture arm64 --source winget
winget install --exact --id ezwinports.make --source winget
.\build.cmd
```

WinGet's `ezwinports.make` is an x86 Windows executable that runs under
emulation on ARM64. Clang produces a native ARM64 compiler and runtime.
For development tools, including the test runners and benchmarks, install Python 3:

```powershell
winget install --exact --id Python.Python.3.13 --architecture arm64 --source winget
```

Open a new terminal after installation so the development tools see the updated PATH.
The batch file invokes `build.ps1` and forwards its arguments. The launcher
checks PATH, common installation directories, and native GNU Make
builds under the checkout and its worktrees. For a custom installation, use
`-MakePath 'D:\tools\make.exe'` or `-LlvmBin 'D:\LLVM\bin'`.
`-Jobs 8` sets the number of parallel build jobs (default 4).
Clang discovers the installed Visual C++ libraries and Windows SDK.
With the tools on PATH you can also run `make -j4 compiler` and
`make conformance TEST_ARGS=--check-only JOBS=4`.

The compiler and runtime archive are under `bootstrap/build/windows-arm64/`. The executable supports `check`, `fmt`, `info`, `fetch`, and `init`.
It embeds the standard library, packages, runtime sources, and license notices.
Embedded resources are extracted under `XDG_CACHE_HOME/bhopc` or `LOCALAPPDATA/bhopc`.
On an ARM64 Windows host, the native backend can optimize a BunnyHopper program and
link an executable, emit an ARM64 COFF object, or build a static library or DLL.
Native functions carry Windows unwind tables for stack walking across BunnyHopper and C frames.
For a manifest library named `geom`, `--emit-lib=static` produces `libgeom.lib`.
`--emit-lib=shared` produces `geom.dll` and the import library `geom.lib`.
Use `--emit-header <file.h>` to generate declarations for a C caller. Put LLVM Clang and LLD on PATH:

```powershell
bootstrap/build/windows-arm64/bhopc.exe build main.bhop --backend=native --opt=3 -o main.exe
bootstrap/build/windows-arm64/bhopc.exe build main.bhop --backend=native --opt=3 --emit-obj main.obj
python tests/driver/run.py --compiler bootstrap/build/windows-arm64/bhopc.exe --pattern 'native-windows-arm64-*'
```

The Windows runtime supports command-line arguments,
strings, list buffers, shared objects, boxed errors, formatted stdout, panics,
regular file reads and a monotonic clock. C threads can concurrently call
`@export` functions with immutable shared values. Each outer foreign call has
fresh task-local storage, and nested callbacks reuse the calling task.
Both backends isolate task-local variables and synchronize first reads of `once let`.
Parallel chunk loops share work between the caller and the Windows thread pool.
Ordinary scoped tasks reuse idle threads within their scope. The scope keeps up to
its hardware parallelism in reusable workers. If all workers are busy, a spawn
can start another thread, so blocked tasks cannot exhaust a fixed worker pool.
Pinned tasks and explicit stack reservations use dedicated threads. Joins transfer the
result, scope exit waits for children, and explicit cancellation and deadlines
wake tasks blocked in `time.sleep`. Bounded SPSC streams support blocking
and nonblocking transfers. A `select` can wait for a receive, join or timer.
Windows executables reserve 128 MiB for the main stack and 64 MiB by default for each spawned task. The Windows CRT
thread API accepts explicit stack reserves up to `UINT_MAX` bytes.

Pinned spawns count against `runtime.set_pinned_limit`, including the main task.
A refused spawn destroys its arguments and returns `SpawnError.PinnedLimit`
or `SpawnError.NoThread`.

A `fail_fast` scope records the first child error and cancels its siblings,
including tasks waiting on SPSC streams. The controller can read the error
with `first_error()`.

Both the C and native backends link the Windows runtime. Cached C builds
use Clang's assembly labels for COFF symbols and link module objects directly.
Empty structs and unions use the target C ABI. An ordinary empty struct
occupies four bytes on Windows ARM64 and zero bytes on the Unix targets.

Windows wait sets support one-shot pipe readiness. Reads and writes on runtime-owned
byte pipes observe scope cancellation and deadlines. The runtime samples pipe
state at five-millisecond intervals and wakes a waiting task on cancellation.

`os.Command.start` and `output` support Unicode arguments, environment overrides,
working directories and inherited, piped, null or file-backed standard streams.
The runtime retains the process handle so that cancellation, killing and repeated
waits refer to the same child after it exits.

Windows directory handles support relative opens, metadata, enumeration, creation,
removal, renaming and canonical paths. Operations stay relative to the open directory
after a rename. Relative symlinks are resolved component by component. Absolute
links and junctions are rejected during traversal through a directory handle.

Standard input, output and error support file and pipe redirection. A scoped read or
write can be cancelled while blocked on an inherited synchronous handle. The runtime
keeps the handle's pipe mode and reports completed bytes to the caller.

Windows wait sets also observe queued console input and Winsock socket readiness. A readiness scan polls up to 64 sockets per Winsock call.
Line-mode console input waits for a line ending. A socket provider can transfer
a native `SOCKET` with `bhop_win_socket_adopt` and borrow it back while owned with
`bhop_win_socket_borrow`. The returned integer belongs to `os.OwnedFd`. Socket
watches retain independent registrations across closing the original owner.
`pkg/net` uses these operations for nonblocking IPv4 and IPv6 TCP and UDP.
Hostname resolution uses the Windows Unicode resolver with at most four native
lookups in flight, including lookups whose callers have cancelled.

Regular file reads,
writes, resizing, syncing, read-only mapping, path metadata, directory creation,
removal of files and empty directories, and renaming have Windows implementations.
Task joins, timers and bounded
SPSC receives also have Windows paths. Full C ABI coverage
is still pending.
Windows x86-64 bootstrap linking is unverified.

Native emitter selection uses the requested architecture, ABI, and object format.
The registered combinations are Linux ARM64 and x86-64 with ELF, macOS ARM64
with Mach-O, and Windows ARM64 with COFF. The macOS x86-64 target descriptor
currently has no native emitter.

Additional host component tests can be run with Clang on PATH:

```powershell
New-Item -ItemType Directory -Force bootstrap/build | Out-Null
clang -std=c11 -Wall -Wextra -Werror bootstrap/src/target.c tests/driver/host-target.c -o bootstrap/build/host-target.exe
./bootstrap/build/host-target.exe
clang -std=c11 -Wall -Wextra -Werror bootstrap/src/platform.c tests/driver/host-path.c -o bootstrap/build/host-path.exe
python tests/driver/host-path.py bootstrap/build/host-path.exe
clang -std=c11 -D_CRT_SECURE_NO_WARNINGS -Wall -Wextra -Werror bootstrap/src/cache.c bootstrap/src/platform.c bootstrap/src/base.c bootstrap/src/hash.c tests/driver/host-cache.c -o bootstrap/build/host-cache.exe
python tests/driver/host-cache.py bootstrap/build/host-cache.exe
clang -std=c11 -D_CRT_SECURE_NO_WARNINGS -Wall -Wextra -Werror bootstrap/src/bundle.c bootstrap/src/platform.c bootstrap/src/base.c tests/driver/host-bundle.c -o bootstrap/build/host-bundle.exe
python tests/driver/host-bundle.py bootstrap/build/host-bundle.exe
python tests/driver/dbgmap.py --cc clang
```

### Build the compiler

```sh
make -C bootstrap -j4
```

The outputs are:

- **`bootstrap/build/bhopc`** — the compiler executable;
- `bootstrap/build/runtime/libbhop_rt.a` — a runtime archive, also built to
  check the runtime with the compiler's warning settings.

There is no `build/bhopc` at the repository root. The build treats C warnings
as errors (`-Wall -Wextra -Werror`). Set Make's `CC` or `CFLAGS` variables
if you need a different C compiler or compiler build flags. These affect
building `bhopc`; use `bhopc build --opt=…` to choose a BunnyHopper program's
optimization level.

### Check and run a program

Create `hello.bhop`:

```c
import "std/io";

pub fn main() {
    io.print("hello, world\n");
}
```

Then run:

```sh
./bootstrap/build/bhopc check hello.bhop
./bootstrap/build/bhopc build hello.bhop -o hello
./hello
```

`check` performs syntax, type, ownership, and borrowing checks without
producing an executable. `build` performs those checks, generates code, and
links an executable. A build input can be a single file or a directory of
`.bhop` files that share a module namespace.

Keep the C toolchain installed; building BunnyHopper programs still needs it.
On macOS, debug information lives in the `hello.dSYM` bundle. On Windows,
both backends write `hello.pdb` alongside `hello.exe`. The executable
records the PDB filename, so keep the matching files together when moving
a build. A cache hit restores the debug files alongside the executable.

### Finding the library and runtime

There is no install target yet. In the checkout, `bhopc` discovers `lib/std/`
and `runtime/` relative to its own executable, not your working directory.
If you move the executable, set these variables to the corresponding
absolute directory paths:

| Variable | Directory |
|---|---|
| `BHOPC_STD` | `lib/std/`, the BunnyHopper standard library |
| `BHOPC_RUNTIME` | `runtime/`, the C runtime sources and headers |

### Calling C

A program calls C functions it declares with `extern fn` (spec 13.4);
`bhopc` needs no C parser for that.

Stage 0 also accepts `extern kernel fn` (spec 12.5). It only compiles CPU
kernels: a CPU call links to the matching C ABI symbol. No device file or
SPIRV-Tools installation is needed for that build. Use the self-hosted
compiler for device targets.

See [C interoperability](../spec/13-c-interop.md) for the language rules.
The compiler accepts `-L` and `-l` options for library paths and libraries,
passed to the final link, and a path ending in `.c` for a C source file
that `build` compiles and links with the program
(`bhopc build app -o app app/shim.c -lsqlite3`). Any other option, `-I`
and `-D` included, is a usage error.

## Useful compiler options

Once the example above works, these are the main options for everyday use:

| Option | Use |
|---|---|
| `--opt=1`, `--opt=2`, `--opt=3` | Select the C optimization level for a built program; `1` is the default. |
| `--opt=debug` | Build without optimization, keeping variables available for debugging. |
| `--kernel-target=ptx` | Embed eligible NVIDIA kernels (`build/bhopc` only) for explicit dispatch. See [the PTX kernel guide](../pkg/ptx/README.md). |
| `--kernel-target=gles` | Embed eligible kernels as OpenGL ES 3.1 compute shaders (`build/bhopc` only). See [the OpenGL ES kernel guide](../pkg/gles/README.md). |
| `--lto` | Optimize across modules at link time with Clang or GCC. |
| `--lto-incremental` | Enable LTO and cache its link-time work. Uses `--cache=DIR`, or `.bhop-cache` by default. |
| `--diagnostics=json` | Write machine-readable diagnostics instead of human-readable messages. |
| `--cache=DIR` | Reuse previous checking and compilation results in `DIR`, on `check` or `build`. |
| `--build-log=FILE` | Record build events as JSON lines, for inspecting what was reused. |

For example, build the same program twice with a cache:

```sh
./bootstrap/build/bhopc build hello.bhop -o hello \
    --cache=bootstrap/build/hello-cache --build-log=bootstrap/build/hello-build.jsonl
```

The cache stores results by their inputs, including source and dependencies.
An unchanged second build can reuse the executable without linking it again.
Cached builds compile missing C files in parallel; `BHOPC_JOBS` controls
that compilation parallelism, defaulting to the online processor count.
This is separate from the worker count of the resulting program.

For the full command-line contract, exit statuses, and diagnostic format,
see [the test contract](../docs/test-contract.md#1-compiler-command-line).
An exit status of `1` means the program has errors. Status `2` means a tool
failure or compiler limitation, including a construct not yet implemented;
it is not a successful check of the program.

## Running tests

**Conformance tests** check language and library behavior. Some must build
and run successfully; others deliberately contain errors and pass only if
the compiler rejects them as specified. The Python runner handles both.

Start with the syntax tests, then run the complete suite when needed:

```sh
python3 tests/run.py tests/conformance/02-lexical tests/conformance/A-grammar --jobs 4
python3 tests/run.py --jobs 4
```

You can also pass a single test file or another test directory. The optional
`--milestone N` selects tests up to a numbered development stage; it is not a
language version or a test-suite size.

Other suites answer different questions:

| Command | What it checks |
|---|---|
| `python3 tests/driver/run.py` | Command-line diagnostics, debug information, optimization options, and driver behavior |
| `python3 tests/driver/checkout.py` | Library/runtime discovery and building from different directories |
| `python3 tests/driver/str-view-removed.py` | The removed `builtin.str_view` is rejected even within standard-library code and unsafe blocks |
| `python3 tests/driver/fs-stat-overflow.py --sanitize` | Filesystem timestamp limits and overflow errors through stat and fstat, with undefined-behavior checks |
| `python3 tests/build/run.py --jobs 4` | Incremental-build and cache scenarios, compared with fresh builds |
| `python3 tests/oracle/syntax_diff.py` | Compiler syntax decisions against an independently generated grammar parser |
| `python3 tools/grammar/check.py` | Grammar conflicts and syntax of documentation examples |

An **oracle** here is an independent way to determine a test's expected
answer, rather than assuming the compiler under test is right. The closure
oracle builds accepted cases with sanitizers; see its `--help` before a
large run. For resource-growth tests, read the separate
[scale-test guide](../tests/scale/README.md) before running them.

### Sanitizers: compiler versus compiled program

Sanitizers add runtime checks for memory errors or data races. There are
two distinct things you can instrument:

1. **The compiler itself:** `make -C bootstrap asan` builds
   `bootstrap/build/asan/bhopc` with AddressSanitizer (ASan),
   UndefinedBehaviorSanitizer (UBSan), and internal compiler checks.
2. **The program it builds:** `bhopc build --sanitize` instruments generated
   code and the runtime with ASan and UBSan. `--sanitize=thread` selects
   ThreadSanitizer instead, on toolchains that support it.

To use both the sanitized compiler and sanitized generated programs:

```sh
make -C bootstrap asan
python3 tests/run.py --compiler bootstrap/build/asan/bhopc --sanitize \
    tests/conformance/09-errors --jobs 2
```

Instrumentation can consume much more memory than a normal run, so start
with a small selection and low parallelism. Use the runner's
`--sanitize=thread` for race checks, for example on
`tests/conformance/11-concurrency`. Do not interpret sanitizer timings as
ordinary program performance.

## How the compiler works

The main representations are introduced in the order a program reaches them:

1. **Load source files and imports.** The driver finds a program's modules.
2. **Lex and parse.** The lexer groups source bytes into tokens; the parser
   organizes those tokens into an **abstract syntax tree (AST)** describing
   declarations, expressions, and statements.
3. **Resolve names and check types.** Names are connected to declarations,
   generic uses are checked, and expressions are assigned types.
4. **Lower to KIR.** The **BunnyHopper intermediate representation** is a
   control-flow graph: operations grouped into blocks with explicit paths
   between them. It makes assignment, moves, borrowing, and cleanup
   analyzable across branches and loops.
5. **Emit C and link.** Checked operations become C, which the system
   toolchain combines with the runtime into an executable.

`check` includes the KIR analyses; stopping after parsing would miss rules
that depend on how values flow through a function. The optional build cache
can skip unchanged work at several stages.

### Finding your way around the source

Start with [`src/main.c`](src/main.c) to follow a command through the
pipeline. Then use this map; detailed algorithms and constraints are in
[DESIGN.md](DESIGN.md).

| Area | Files |
|---|---|
| Compiler state, allocation, diagnostics | `src/compiler.[ch]`, `src/base.[ch]` |
| Tokens, parsing, syntax checks | `src/token.h`, `src/lexer.c`, `src/parser.c`, `src/syntax_check.c` |
| Syntax-tree representation | `src/ast.[ch]` |
| Modules, declarations, types | `src/program.c`, `src/types.[ch]` |
| Expression and statement checking | `src/check*.c`, `src/check_internal.h` |
| Generics, generated methods, decorators | `src/generics.c`, `src/derive.c`, `src/decorate.c` |
| Control flow, moves, and borrowing | `src/lower.c`, `src/kir.[ch]`, `src/borrow.c`, `src/loans.c` |
| C code and source-level debug information | `src/cgen.c`, `src/dbgmap.[ch]` |
| Incremental builds | `src/incr*.c`, `src/cache.[ch]`, `src/hash.[ch]` |
| Library and runtime | [`../lib/std/`](../lib/std/), [`../runtime/`](../runtime/README.md) |

### Reading the syntax tree

The AST stores nodes in flat arrays, not as individually allocated C
objects. A `NodeId` is a 32-bit index; zero means “absent.” Each node has a
kind, operator or sub-kind, flags, three operands (`a`, `b`, `c`), and a
source **span**: the file, byte range, and starting line and column.

An operand may refer to another node, a list of nodes, an interned spelling,
or an auxiliary record. **Interning** stores repeated spellings once and
uses a small identifier (`Sym`) to refer to them. Lists and records live
in the AST's `extra` storage. [`src/ast.h`](src/ast.h) documents each node's
operands in `NODE_KINDS` and provides accessors; use those accessors instead
of assuming an `extra` layout.

The parser records syntax without deciding whether an ambiguous name is a
type or a value; the checker makes that decision. Long operator and
`else if` chains can produce large trees, so traversal code must not assume
that recursive C calls are safe. Use `ast_children` to enumerate
children and an explicit work stack for traversals whose depth is unbounded.

For parser debugging, the internal command
`bhopc check --stop-after=parse --dump-ast FILE` prints the AST. It is a
development aid, not a stable compiler interface.

## Implementation scope and further reading

The compiler implements substantial parts of the language: value and
managed types, generics and interfaces, ownership and borrowing, errors,
modules and cached builds, tasks, and bounded private-result parallel algorithms. It is still an
implementation in progress, not a complete implementation of the draft.

On Apple Silicon macOS, the self-hosted compiler can emit Metal GPU code and Core ML
tensor graphs for supported `kernel fn` functions. The `pkg/metal` and
`pkg/ane` packages provide the execution APIs. The combined test shows how
to select individual kernels in `bhop.manifest`.
[Accelerator packages](../pkg/README.md) ·
[Metal and ANE test](../tests/packages/ane/basic/)

Instead of relying on a milestone-by-milestone feature list, use:

- [The language cheatsheet](../CHEATSHEET.md) for ordinary syntax and idioms.
- [The specification](../spec/README.md) and [library reference](../docs/std.md)
  for intended behavior.
- [DESIGN.md](DESIGN.md) for the implementation, its constraints, and known
  limitations alongside the affected subsystem.
