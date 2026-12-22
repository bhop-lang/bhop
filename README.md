# BunnyHopper

BunnyHopper is a systems programming language with C-like syntax. It aims to give you
the low-level control and speed of C together with memory safety, clear error
handling, and structured concurrency—without a garbage collector.

> **The mission:** Make the programming environment so good that an AI running
> on your own computer is powerful enough to build and maintain serious
> software.

BunnyHopper is under active development. The compiler works today and builds real
programs, while parts of the language and tooling are still evolving.

**Nightly builds:** Prebuilt `bhopc` binaries and source snapshots are published
daily in [bhop-lang/nightlies](https://github.com/bhop-lang/nightlies/releases/latest)
([macOS ARM64](https://github.com/bhop-lang/nightlies/releases/latest/download/bhopc-macos-arm64.tar.gz)
· [Linux x86-64](https://github.com/bhop-lang/nightlies/releases/latest/download/bhopc-linux-x86_64.tar.gz)
· [Linux ARM64](https://github.com/bhop-lang/nightlies/releases/latest/download/bhopc-linux-arm64.tar.gz)
· [Source](https://github.com/bhop-lang/nightlies/releases/latest/download/bhop-src.tar.gz)
— signed and attested; see [verification instructions](https://github.com/bhop-lang/nightlies#verify-downloads)).

## At a glance

Measured on Apple Silicon (macOS ARM64), comparing BunnyHopper's self-hosted
native compiler (`build/bhopc`, `--opt=3 --backend=native`) against Rust 1.100
(`-C opt-level=3` / `cargo build --release`) across all 7 benchmark suites
(50 workloads; reproduce with `make bench-report` or see
[the benchmark guide](tools/bench/README.md)):

| Suite | Workloads | Runtime speed (BunnyHopper vs. Rust)* | Clean build (BunnyHopper / Rust) | Artifacts on disk (BunnyHopper** / Rust) |
|---|---:|---:|---:|---:|
| Algorithms | 11 | 1.30x | 0.13 s / 0.31 s | 0.2 MiB / 0.5 MiB |
| BFS maze | 1 | 0.94x | 0.07 s / 0.21 s | 0.2 MiB / 0.5 MiB |
| Digest (`pkg/digest` vs. RustCrypto/blake3) | 8 | 1.58x | 0.16 s / 2.01 s | 0.3 MiB / 28.7 MiB |
| Graph mutation | 2 | 1.18x | 0.09 s / 0.20 s | 0.2 MiB / 0.5 MiB |
| JSON (`pkg/json` vs. `serde_json`) | 16 | 1.08x | 0.20 s / 3.23 s | 0.5 MiB / 35.9 MiB |
| Regex (`pkg/re` vs. `regex`) | 6 | 0.87x | 0.20 s / 3.14 s | 0.4 MiB / 24.6 MiB |
| KV server (RESP2) | 6 | 0.98x | 0.31 s / 0.43 s | 0.5 MiB / 2.0 MiB |
| **Overall** | **50** | **1.15x faster** | **1.15 s / 9.55 s (8.3x faster)** | **2.4 MiB / 92.6 MiB (38.3x smaller)** |

*\*Geometric mean of relative runtime speed (`>1.0x` means BunnyHopper is faster).
\*\*Standalone native executable produced by `build/bhopc` (vs. Rust's
executable and Cargo `target/` directory).*

Results vary substantially across individual workloads (from **0.61x** on
`graph/ring` to **6.82x** on `digest/sha256`): this is not a uniform advantage,
and depends heavily on data structures, library algorithms, bounds/safety
checks, hardware instructions (e.g., ARMv8 SHA2 in `pkg/digest`), and loop
vectorization (Rust leads on `graph/ring`, literal regex search, `blake3`, and
record-heavy JSON decode, while BunnyHopper leads on DP/graph kernels like
`knapsack`, `floyd-warshall`, `graph/hub`, long-string JSON, and SHA-256/512).
For self-contained single-file programs (`algorithms`, `bfs`, `graph`),
artifact sizes are comparable; Cargo's footprint grows sharply on `digest`,
`json`, and `regex` because of per-crate `.rlib`/`.rmeta` archives and
transitive dependency trees—such as the `serde_derive`/`syn`/`quote` proc-macro
stack and `regex-automata`—whereas BunnyHopper compiles its first-party
packages directly from source into a single native binary.

## Build and run

BunnyHopper's self-hosted compiler (**`build/bhopc`**) is bootstrapped from source
using a small C11 seed compiler (`make bootstrap`), then compiled through Stage 1,
Stage 2, and Stage 3—verifying that Stage 2 and Stage 3 produce bit-identical
object files before linking the final standalone `build/bhopc` binary. All commands
below run from the root of this repository.

### macOS

Install the Xcode Command Line Tools if you don't already have them:

```sh
xcode-select --install
```

Then build the compiler:

```sh
make -j4
```

This builds and verifies the Stage-3 self-hosted compiler at `build/bhopc`.

### Linux

Install GNU Make and a C toolchain (GCC or Clang). On Debian or Ubuntu:

```sh
sudo apt-get install build-essential
```

Then build the compiler:

```sh
make -j4
```

This builds and verifies the Stage-3 self-hosted compiler at `build/bhopc`.

### Windows (ARM64)

Install the Visual Studio Build Tools with ARM64 Visual C++ libraries and the
Windows SDK, then install LLVM and GNU Make using WinGet:

```powershell
winget install --exact --id Microsoft.VisualStudio.2022.BuildTools --source winget --override "--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --add Microsoft.VisualStudio.Component.VC.Tools.ARM64 --add Microsoft.VisualStudio.Component.Windows11SDK.26100"
winget install --exact --id LLVM.LLVM --architecture arm64 --source winget
winget install --exact --id ezwinports.make --source winget
```

Open a new terminal so `PATH` picks up the new tools, then build the compiler:

```powershell
.\build.cmd
```

This creates `bootstrap/build/windows-arm64/bhopc.exe`. See the
[Windows port status](bootstrap/README.md#windows-port-status) for custom tool
paths and details.

### Your first program

Create a file named `hello.bhop`:

```c
import "std/io";

pub fn main() {
    io.print("hello, world\n");
}
```

- `import "std/io";` brings in the standard library's input/output module as `io`.
- `pub fn main()` defines the program's public entry point.
- `io.print(...)` writes formatted output to standard output.

Check the program for errors, build an executable, and run it:

```sh
./build/bhopc check hello.bhop
./build/bhopc build hello.bhop -o hello
./hello
```

On Windows ARM64, use `bootstrap\build\windows-arm64\bhopc.exe` and `-o hello.exe`.

`check` validates the program without producing a binary; `build` compiles and
links it. Keep `bhopc` inside this checkout—it locates the standard library and
runtime relative to its own executable, even when invoked from another
directory.

## A quick tour of BunnyHopper

BunnyHopper looks familiar if you have seen C, Go, or Rust, but it keeps its rule set
small. Here are the core ideas, one step at a time.

### 1. Variables, functions, and control flow

Use `let` for values that don't change and `var` for values that do. Types can
be inferred or written explicitly after `:`. Function return types follow the
parameter list directly (no `->`), and parentheses and braces are always
required around conditions and loop bodies.

```c
fn clamp(value: i64, low: i64, high: i64) i64 {
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

fn demo() {
    let limit: i64 = 10;     // immutable
    var total: i64 = 0;      // mutable
    for (i in 0..limit) {    // 0 through 9 (use 0..=limit to include 10)
        total += clamp(i, 0, 5);
    }
}
```

BunnyHopper never widens or mixes numeric types implicitly—convert explicitly with
`as` (for example, `n as f64`). Arithmetic checks for overflow and traps rather
than silently wrapping.

### 2. Structs, methods, and enums

Data is grouped into `struct`s (fields separated by `;`, initialized with `=`)
and tagged `enum`s. Methods are attached to a type with `Type.name`, and
`match` is exhaustive so the compiler makes sure you handle every variant.

```c
struct Point {
    x: f64;
    y: f64;
}

fn Point.is_origin(self) bool {
    return self.x == 0.0 && self.y == 0.0;
}

enum Shape {
    Circle { center: Point; radius: f64; }
    Rect { width: f64; height: f64; }
}

fn Shape.area(self) f64 {
    match (self) {
        Circle(c) => return 3.14159 * c.radius * c.radius,
        Rect(r) => return r.width * r.height,
    }
}
```

### 3. Ownership and parameter modes

BunnyHopper manages memory automatically without a garbage collector. Every type has
one of five kinds, determined automatically from its fields (so a `struct` of
plain fields like `Point` is plain, one with a `str` field is counted, and one
with a `List` field or a `drop` method is owned):

- **Plain values** (numbers, `bool`, structs/arrays of plain fields like
  `Point`): **copied** on assignment or return—the original stays usable.
- **Counted values** (`str`, `shared T`, structs holding them): immutable,
  reference-counted handles; **copied** on assignment by retaining a handle (no
  deep copy)—the original stays usable.
- **Owned values** (`List[T]`, `Map[K, V]`, files, structs holding them or
  defining `drop`): single owner and never copied implicitly; you must write
  `move x` to transfer ownership on assignment, in a `move` parameter, in a
  literal, or on `return`. After `move x`, `x` cannot be used until reassigned,
  and the value is freed automatically when its owner leaves scope. Fresh
  expressions like `List[str].new()` move automatically without `move`.
- **Scoped references** (`&T`, `&mut T`, structs holding them): temporary,
  non-owning access tied to the current lexical block; initialized at
  declaration and never reassigned or stored on the heap or across tasks.
- **Parameter-only types** (`[]T` slices, `dyn I`, borrowing callbacks `fn`/`do`):
  only allowed as function parameters, so they never outlive a call.

When passing a variable to a function, parameters default to read-only access
(passed by reference under the hood—never copied or moved). Use `mut` to modify
the caller's variable in place, or `move` to transfer ownership of an owned
value; both are written explicitly at the call site (except on method
receivers), so mutations and moves are always visible when reading code:

```c
fn add_item(items: mut List[str], name: str) {
    items.push(name);
}

fn ownership_demo() {
    var names = List[str].new();
    add_item(mut names, "ada");   // 'mut' is explicit at the call site
    let moved = move names;       // 'move' is explicit; 'names' is no longer usable
    io.print("{}\n", moved.len());
}
```

### 4. Optionals and errors

BunnyHopper has no throwing or unwinding exceptions, and safe code has no unguarded
nulls.

- A value that might be absent has type `?T` (a `T` or `null`). Non-optional
  values cannot be `null`; unwrap an optional explicitly with a default (`??`)
  or `if let`.
- A function that can fail returns an error union `T ! E`. `fail`, `try`, and
  `catch` are local, expression-level control flow within the function (like
  `return`), never hidden stack unwinding: `fail` returns an error, `try`
  propagates one to the caller, and `catch` handles it in place.

```c
enum ParseError {
    Empty;
    BadDigit;
}

fn first_digit(s: str) u8 ! ParseError {
    if (s.len() == 0) { fail .Empty; }
    let ch = s[0];
    if (ch < b'0' || ch > b'9') { fail .BadDigit; }
    return ch - b'0';
}

fn double_first_digit(s: str) u8 ! ParseError {
    return try first_digit(s) * 2;        // propagate the error if it fails
}

fn parse_with_fallback(input: ?str) u8 {
    let text = input ?? "0";              // unwrap optional with a default
    return first_digit(text) catch 0;     // handle error with a fallback
}
```

### 5. Structured concurrency

Tasks are spawned inside a `scope { ... }` block, and every task is guaranteed
to finish before the scope exits. Workers can read outer data concurrently and
return owned results, without shared mutable state or manual locks:

```c
fn byte_sum(data: []u8) u64 {
    var sum: u64 = 0;
    for (b in data) { sum += b as u64; }
    return sum;
}

fn sum_two(a: []u8, b: []u8) {
    scope {
        let first = spawn byte_sum(a);
        let second = spawn byte_sum(b);
        io.print("{} {}\n", first.join(), second.join());
    } // both tasks finish before the scope exits
}
```

### 6. Low-level control and backends

On macOS ARM64, Linux ARM64/x86-64, and Windows ARM64, `bhopc` emits native
machine code directly by default; you can pass `--backend=c` to generate C and
compile via your system C compiler instead (which is also selected automatically
on other targets or when using `--emit-c`, `--cache`, `--lto`, or `--sanitize`
without `--backend=native`). BunnyHopper supports direct C interoperability (`extern fn`), and
`kernel fn` functions can target GPU and accelerator hardware (such as Metal
and the Apple Neural Engine on Apple Silicon via
[accelerator packages](pkg/README.md)).

## Where to go next

| If you want to… | Start here |
|---|---|
| Learn everyday BunnyHopper syntax fast | [Language cheatsheet](CHEATSHEET.md) |
| Read and run larger programs | [Samples guide](samples/README.md) |
| Look up standard library APIs | [Standard library reference](docs/std.md) |
| Check the exact language rules | [Specification](spec/README.md) and [Grammar](spec/A-grammar.md) |
| Learn compiler options and backends | [Bootstrap compiler guide](bootstrap/README.md) |
| Understand the runtime | [Runtime guide](runtime/README.md) |
| Read about design goals and plans | [Rationale](docs/rationale.md) and [Roadmap](docs/roadmap.md) |

## Developing BunnyHopper

Run `make help` from the repository root to see all build and test targets
(Python 3 is required for the test and benchmark runners):

| Command | What it does |
|---|---|
| `make -j4` | Build `bhopc` and the runtime archive. |
| `make test` | Run compiler driver and incremental-build tests. |
| `make conformance` | Run the language and library conformance suite. |
| `make lean` | Build the Lean 4 formal proofs and differential oracle. |
| `make bench` | Build and run the comparison benchmarks. |

Contributors and AI agents should also read [AGENTS.md](AGENTS.md) for workflow
conventions and verification checks. To enable the local pre-commit secret
check:

```sh
git config --local core.hooksPath .githooks
```

## License

BunnyHopper's first-party materials are available under either the MIT License or the
Apache License, Version 2.0. The runtime exception lets you distribute compiled
programs without including first-party runtime notices for the runtime code
incorporated by `bhopc`. Third-party materials, including Unicode data included
in a program, carry their own terms.
[Project license](LICENSE) · [Runtime exception](runtime/LICENSE-EXCEPTION) ·
[Third-party notices](THIRD_PARTY_NOTICES.md)

When distributing a compiled program, use `bhopc runtime-notices` to generate
the BunnyHopper notices for its accompanying documentation.
[Distribution instructions](runtime/README.md#distribution)
