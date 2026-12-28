# Toolchain

This document specifies BunnyHopper's project manifest (`bhop.manifest`), `bhopc`
project commands, dependency selection, and planned formatter, vet and
documentation tools. Building, running and testing follow the compilation model
of spec chapter 10 and the testing library in [std.md](std.md#11-testing).

| Command | Status | Does |
|---|---|---|
| `bhopc init [<dir>]` | implemented | inspect a tree and generate `bhop.manifest` (or scaffold a starter app/lib) |
| `bhopc check`, `bhopc build` | implemented | check/build all targets in `bhop.manifest` (or `--lib`, `--bin <name>`, or an explicit `<path>`) |
| `bhopc run` | implemented | build and execute a binary target (or standalone `.bhop`), forwarding `-- <args>...` |
| `bhopc test` | implemented | discover `*_test.bhop` modules and run `pub fn test_*()` functions in isolated processes (`--filter`) |
| `bhopc fetch` | implemented | populate `dep ... git` dependencies into the user-global cache and update `bhop.sum` |
| `bhopc info` | implemented | query standard library, package, and `info-root` documentation |
| `bhopc --version` | implemented | print the commit the compiler was built from (`git describe`), or `unknown` |
| `bhopc fmt` | implemented | format source files to canonical layout ([spec Appendix C](../spec/C-formatting.md)) |
| `bhopc vet` | planned | report likely mistakes that are not errors |

There are no plugins and no build scripts. A package's build is described
by its `bhop.manifest`, source files and explicit compiler inputs, so a build can be
reproduced, cached and distributed without running package code (spec 10.4).

## 1. Packages and `bhop.manifest`

A package is a directory tree of modules with a `bhop.manifest` file at its root
(spec 10.5). `bhop.manifest` is a line-oriented declarative format with `#`
comments and optional host-OS prefixes (`macos:`, `linux:`, `windows:`):

```text
# Package identity
package myapp 0.1.0
define CHANNEL dev

# Library and executable targets (multiple bin targets allowed)
target lib src
target bin myapp cmd/myapp
target bin worker cmd/worker opt=2 target-cpu=x86-64-v3 kernel-target=ptx:sm_80,sm_89

# Local path & cached git dependencies (resolved transitively; cycles rejected)
dep math path ../bhop-math
dep kdtree git https://github.com/acme/kdtree v0.9.3

# Documentation & native/GPU directives (also used by bundled pkg/* modules)
info-root src
macos: flag -fobjc-arc
macos: src metal-apple.m
macos: framework Metal
linux: lib dl
linux: target-cpu x86-64-v3
linux: kernel-target ptx:sm_80,sm_89
linux: kernel ptx my_kernel
linux: kernel ptx:sm_89 my_fp8_kernel
```

The self-hosted compiler accepts `define KEY value` (one non-whitespace value
before any `#` comment). `check`, `build`, `run`, `test` and `bench` also accept
`-DKEY=value` or `--define=KEY=value`. Bare `-DKEY` means `-DKEY=1`. The CLI takes everything after the first
`=` in `KEY=value` verbatim, including an empty string. Quote the whole flag in
the shell for spaces. For example, `bhopc build -DCHANNEL=release --define=GIT_HASH=abc123`.

```c
const VERSION = @define("PACKAGE_VERSION");
const CHANNEL = @define("CHANNEL");
const COMMIT = @define("GIT_HASH", "unknown");
```

Resolution order: CLI, manifest `define`, implicit `PACKAGE_NAME` and
`PACKAGE_VERSION` from `package <name> [version]`, then the optional literal
fallback. Duplicate keys at the same level are errors. Keys are case-sensitive
ASCII identifiers. Overrides affect values only, not package identity or import
paths. CLI values apply only to the root package; dependencies read their own
manifests. Standalone files can use CLI values without a manifest.

Use the same inputs to select declarations and imports before dependency loading:

```c
@when(@defined("DEBUG"))
import "debug";

@when(@version("PACKAGE_VERSION") >= "1.9.0" && @define("API_LEVEL", "0") >= 3)
const MODERN = true;
```

All six comparisons work. `@version` uses SemVer precedence (`1.10` means
`1.10.0` and sorts above `1.9.0`). `@define` compares strings lexicographically
unless paired with an integer literal, which requests signed `i64` comparison.
`@defined` tests presence, not truthiness. Both sides of a boolean expression
are validated; use a fallback for optional values.

- `target lib <dir>` declares a library root (no `main()` required). Running
  `bhopc check` or `bhopc build` checks every module under `<dir>` (automatically
  skipping any subdirectory declared as a `target bin` root), and
  executables in the same package can import the library by its `package` name
  (e.g. `import "myapp"`, `import "myapp/sub"`).
- `target bin <name> <path> [opt=1|2|3|debug] [target-cpu=<cpu>] [kernel-target=<backend[:ver,...]>]`
  declares an executable entry point. `bhopc build` writes binaries to `build/<name>` by
  default (or `-o <path>` when building a single binary with `--bin <name>`).
  Passing a package directory containing `bhop.manifest` (e.g.
  `bhopc build pkg/llmserve --bin llmserve` or `bhopc run pkg/llmserve -- --help`)
  dispatches through that package's manifest targets and writes default outputs
  under `./build/<name>` in the current working directory.
  `kernel-target=` and `--kernel-target` may be repeated to enable multiple
  backends (mixing backends in one flag is an error). Bare `ptx` defaults to
  `sm_80` (Ampere); `ptx:sm_80,sm_89,sm_120` emits a fat multi-architecture
  kernel table and `pkg/ptx` selects the highest compatible version per GPU at
  runtime (`ptx:native` detects attached host GPUs).
- `target-cpu <cpu>` (or CLI `--target-cpu=<cpu>`) sets the minimum host CPU
  architecture baseline (`x86-64`, `x86-64-v2`, `x86-64-v3`, `x86-64-v4`,
  `armv8.0`, `armv8.2`, `armv8.6`, `armv9.0`, `apple-m1`..`m4`, `generic`, or
  `native`). CLI flags override `target bin`, which overrides top-level
  manifest directives.
- `dep <alias> path <dir>` binds imports `"<alias>"` and `"<alias>/..."` to
  that dependency's `target lib` root, transitively resolves its own
  `bhop.manifest`, and includes its native (`src`, `lib`, `framework`) and
  kernel directives.
- `dep <alias> git <url> <ref>` checks out `<ref>` into a shared user-global
  immutable cache (`$BHOPC_DEPS_CACHE`, else `$XDG_CACHE_HOME/bhop/deps`, else
  `$LOCALAPPDATA/bhop/deps` on Windows or `$HOME/.cache/bhop/deps` on Unix), keyed by `(url_hash, commit_sha)` so multiple
  worktrees and projects share one copy safely. `bhop.sum` beside
  `bhop.manifest` records the resolved commit SHA and tree content hash; once
  cached, builds verify `bhop.sum` offline without contacting git.
- `bhopc init [<dir>] [--lib] [--dry-run] [--force]` inspects an existing tree
  to infer `target lib`, `target bin`, `info-root`, unresolved external imports,
  and C/ObjC sources, or scaffolds a starter layout in an empty directory.
- `bhopc check <dir> --lib` checks a standalone library directory without
  requiring a manifest or `main()`.
- Linker dead-code stripping (`-Wl,-dead_strip` on macOS,
  `-ffunction-sections -fdata-sections -Wl,--gc-sections` on Linux) is enabled
  by default while preserving `@export` symbols. Projects that link archives
  with self-registering or `dlsym`-only symbols (e.g. `libtorch.a`) can control
  it globally (`dead-strip off` / `--no-dead-strip`, or per target
  `dead-strip=off`), keep specific symbols (`keep-symbol <sym>` /
  `--keep-symbol <sym>`), or force-load whole static archives
  (`lib-whole <path.a>`).

## 2. Dependency selection (remote packages)

When remote dependencies are introduced alongside local `path` dependencies,
versions are chosen by *minimal version selection*, as in Go modules. Each
package states the minimum version of each dependency it needs. The build uses,
for each package in the graph, the highest of the minimums stated for it, and
never a newer version than some package asked for.

- Selection needs no solver and no lock file: the result is determined by the
  manifests alone, and is the same on every machine and on every day.
- A new release of a dependency changes nothing until some manifest asks for it.
- `bhop.sum` records the content hash of every selected remote package version.
  A download that does not match fails the build.
- Packages are fetched from their import path over HTTPS (or git), or through a
  configurable proxy that caches immutable versions.

A package may not depend on a package that depends on it. Cycles between
modules are already forbidden (spec 10.2), and the same rule at the package
level keeps the build graph a DAG.

## 3. Formatter

`bhopc fmt` rewrites source files into the canonical layout specified in
[spec Appendix C](../spec/C-formatting.md). It has no formatting options.

- `bhopc fmt [<path>...]` rewrites files in place (defaulting to all `.bhop`
  files in the current project).
- `bhopc fmt --check [<path>...]` exits with status `1` if any file would
  change, for use in CI.
- `bhopc fmt --diff [<path>...]` prints line differences for any unformatted
  file and exits with status `1`.
- In `bhop.manifest` projects, `bhopc check` / `bhopc build` / `bhopc test`
  emit `warning[unformatted]` on non-canonical project files by default
  (disable with `--no-warn-fmt`; enable on standalone files with `--warn-fmt`).

## 4. Vet

`kee vet` runs checks on the type-checked program that find likely mistakes
but are not errors in the language, because the code may be intended. It
uses the compiler's own front end and runs as part of `kee test` unless
disabled. Each check can be silenced at a line with a comment naming it:
`// vet: allow unused`.

| Check | Reports |
|---|---|
| `unused` | unused imports, local bindings, parameters of private functions, and private declarations |
| `ignored-error` | `_ =` applied to an error union, and `catch` handlers that discard the error without a comment |
| `unflushed` | a `Writer` that may leave its scope normally, not by an error or a panic, without `flush` on some path; its buffered data would be discarded (std 4.1) |
| `format` | a literal format string whose placeholders do not match the arguments of `print` and similar functions (std 5) |
| `lock-blocking` | a blocking operation inside a `Mutex.lock` closure |
| `counter-pair` | `for (k, v in xs)` where each element of `xs` is a tuple, as for a `Map`'s entries: this binds `k` to the index and `v` to the whole tuple, while `for ((k, v) in xs)` destructures it (spec 6.5) |
| `float-eq` | `==` between floating-point values other than against a constant |
| `self-assign`, `unreachable` | `x = x;`, and code after a statement that does not complete |
| `missing-doc` | `pub` declarations without a documentation comment, in packages that enable it |

New checks are added only if they have a very low rate of false reports;
anything certain to be wrong belongs in the compiler instead.

## 5. Documentation

`kee doc` builds documentation from module interfaces (spec 10.3) and
documentation comments (spec 2.3). Since interfaces can be computed without
type-checking function bodies, documentation for a large codebase builds in
about the time it takes to parse it.

- `kee doc example.com/geo/json` prints a module's documentation in the
  terminal; `kee doc -html` writes a static site for a package and its
  dependencies.
- Documentation comments are Markdown. A name in brackets, `[Reader.peek]`,
  links to that declaration, resolved like a name in code at the point of the
  comment.
- A code block in a documentation comment is an example. Unless marked
  `c,ignore`, it is compiled by `kee test` in a test of its own, and run
  unless marked `c,no_run`. Examples therefore stay correct as the code
  changes.
- Signatures are shown as written, with parameter modes, constraints and
  contracts, followed by the type's methods grouped by the interfaces they
  satisfy.

## Freestanding builds

For OS kernels, bootloaders, and bare-metal targets, emit a relocatable ELF64
object without linking the hosted runtime:

```sh
bhopc build --target=x86_64-none --code-model=kernel --emit-obj os.o os.bhop
bhopc build --target=aarch64-none --emit-obj os.o os.bhop
```

Freestanding targets (`--target=x86_64-none`, `--target=aarch64-none`, or
`--freestanding` on any supported target) enforce the following guarantees:

- **Object-only output**: `--emit-obj <file.o>` is required; no hosted `libc`,
  `libm`, or runtime startup/teardown is linked.
- **No red zone (`--no-red-zone`)**: Enabled by default; x86-64 code allocates
  its stack frame explicitly and never accesses below `%rsp`.
- **No implicit FP/SIMD (`--no-simd`)**: Enabled by default; struct zeroing and
  copying use integer instructions (`rep movsq`/`rep stosq` on x86-64,
  `ldp`/`stp` on AArch64), and explicit FP/SIMD operations fail closed with
  `freestanding-no-simd` unless `--allow-simd` is passed. So do exported
  functions and C calls that pass or return a floating-point value in an FP
  register. Loading, storing and copying such values in memory is allowed.
- **No hosted `@export` hooks or stack probes**: `@export("sym")` emits a plain
  C-ABI symbol without `bhop_export_enter`/`bhop_export_leave`, and dead
  functions unreachable from `@export`/`@used` roots are pruned at all
  optimization levels.
- **Code model (`--code-model=small|kernel`)**: RIP-relative `R_X86_64_PC32`
  addressing and `use_got_for_ext = false` support both small and higher-half
  (`-2 GiB`) kernel link layouts without GOT indirection.
- **Conditional compilation**: `std/target.OS` is `.None` on `*-none` targets,
  selecting `@when(target.OS == .None)` blocks and `*_none.bhop` platform files.

### Freestanding runtime hook contract

A freestanding program links no BunnyHopper runtime archive. If code links
against external C/assembly support or panic/memory primitives, the expected
C-ABI symbols are:

- `void bhop_panic(const char *kind, const char *msg, const char *file, uint32_t line, uint32_t col)` (`_Noreturn`)
- `void bhop_panic_str(const char *kind, bhop_str msg, const char *file, uint32_t line, uint32_t col)` (`_Noreturn`, for `panic(msg)`)
- `void bhop_panic_index(uint64_t index, uint64_t len, const char *file, uint32_t line, uint32_t col)` (`_Noreturn`, for out-of-bounds indexing)
- `void bhop_panic_slice(uint64_t start, uint64_t end, uint64_t len, const char *file, uint32_t line, uint32_t col)` (`_Noreturn`, for out-of-bounds slicing)
- Standard freestanding memory routines when referenced: `memcpy`, `memmove`, `memset`, `memcmp`
- Optional allocator hooks if custom heap integration is provided: `bhop_alloc`, `bhop_realloc`, `bhop_free`

## WebAssembly

`--target=wasm64-web` builds a complete 64-bit WebAssembly module. The compiler
links it itself and needs no other tools:

```sh
bhopc build --target=wasm64-web --opt=3 app.bhop -o app.wasm
```

[`web/bhop.mjs`](../web/bhop.mjs) runs the module on a page; see
[`web/README.md`](../web/README.md). `node web/run-node.mjs app.wasm` runs it
from a terminal with the real files and streams.

- **Entry points**: `main`, and every `@export("name")` function of the root
  package, which JavaScript calls as `program.exports.name`. A package with an
  `@export` needs no `main`. An `extern fn` that the runtime does not provide is
  imported from JavaScript.
- **Conditional compilation**: `target.ARCH` is `.Wasm64` and files ending in
  `_wasm64.bhop` are selected. `target.OS` is `.Linux`, whose C interface the
  JavaScript host implements.
- **Tasks** take turns on one thread. A task gives way when it waits or sleeps.
  This needs JavaScript Promise Integration. Without it a spawned task runs to
  its end at once, and waiting for another task is an error.
- **Call depth**: the main stack holds 64 MiB of data and a task's 1 MiB, unless
  `spawn (stack = ...)` asks for more. The engine also limits calls, to about
  1 MB of its own stack in Chrome.
- **Reserved names**: an `@export` cannot be called `memory`, `table`,
  `__stack_pointer`, `__stack_limit`, or like a function of the runtime, such as
  `malloc`.
- **Not available**: processes, sockets, inline assembly, C sources, native
  libraries and link options, device kernels, `--emit-obj`, `--freestanding`
  and `--no-simd`. The compiler reports an error for each. Kernels for `gles`
  that draw are the exception: they become WebGL shaders, which
  [`pkg/webgl`](../pkg/webgl/README.md) draws with.
