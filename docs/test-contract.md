# Compiler and test contract

This document fixes the interface between the conformance tests and any
BunnyHopper compiler: how the compiler is invoked, how it reports diagnostics and
panics, and how test files state their expectations. Tests and compilers are
written by different people (and agents), each from this document and the
specification, never from each other's code.

It extends section 4 of the [bootstrap plan](bootstrap-plan.md#4-the-test-suite).
Both the bootstrap compiler (`bhopc`, in C) and the self-hosted compiler
implement it unchanged.

## 1. Compiler command line

```
bhopc check <path> [--diagnostics=json] [--stop-after=parse]
                   [--cache=<dir>] [--build-log=<file>] [<c-options>]
bhopc build <path> -o <executable> [--diagnostics=json]
                   [--sanitize | --sanitize=thread] [--opt=<level>]
                   [--lto | --lto-incremental]
                   [--cache=<dir>] [--build-log=<file>] [<c-options>]
bhopc runtime-notices [--diagnostics=json]
bhopc --version [--diagnostics=json]
```

- `<path>` is a `.bhop` file, or a directory holding a module (all its `.bhop`
  files). A directory with a `main.bhop` is a program; other subdirectories of
  it are modules it can import by their path relative to `<path>`, and
  `std/...` resolves to `lib/std` of the repository. A single `.bhop` file is
  a module of its own. `build` treats it as a program, and `check` of a
  single file checks it as a module, which need not declare `main`.
  For `pkg/...`, a complete application-local module takes precedence; if
  there is none, use the distribution's bundled `pkg/...` module. An empty or
  target-excluded local directory is not a module. Never combine files across
  the two locations, and grant packages no std privileges (spec 10.2).
  The distribution layout is `<root>/lib/std` and `<root>/pkg`. `BHOPC_STD`
  overrides the std directory and also locates bundled packages at
  `<BHOPC_STD>/../../pkg`; no working-directory search is added for packages.
  Imports inside packages use the same application root, while embedded
  resources remain relative to the declaring source file. Both failed local
  lookups and selected bundled sources/resources participate in cache validation.
- `check` parses and checks the program without generating code.
  `--stop-after=parse` stops after parsing and the syntactic checks of
  Appendix A.7 (constructs that parse but are rejected). It exists so that the
  syntax can be tested before the type checker exists.
- `runtime-notices` writes project credits and the full license and notice
  texts for the bundled runtime and packages to standard output. The texts
  are embedded in the compiler and available outside a source checkout.
  The command takes no program or path. `--diagnostics=json` formats errors
  without changing the notice output.
- `--version` writes one line to standard output, `bhopc <version>`, and
  exits with status `0`. The version is the commit the compiler was built
  from, as `git describe --always --dirty` names it, or `unknown` when it
  was not built in a Git checkout. Any other argument is a usage error.
- `--cache` and `--build-log` are for separate compilation (section 7).
  Without them the compiler keeps no state between runs, and the
  conformance runner never passes them.
- `build` produces an executable, in a debug build: `assert`s are checked
  at run time (spec 14.2), and error return traces are recorded (spec
  9.8). `--sanitize` builds generated code with
  `-fsanitize=undefined,address`. `--sanitize=thread` builds generated code
  and the runtime with `-fsanitize=undefined,thread`; it is a mode of its own
  because ThreadSanitizer cannot be combined with AddressSanitizer. A data
  race it reports ends the program with a status the test does not expect
  (ThreadSanitizer's default is 66), so the test fails.
- `--opt=<level>` chooses how much the build optimizes: `1`, the default,
  balances build time against speed; `2` and `3` spend more build time and
  memory for faster code; `debug` builds for stepping (below). A level
  changes how fast the program runs, never what it does: unlike a release
  build (spec 14) it removes no check. The level is part of what a cached
  build is keyed by.
- `--lto` enables link-time optimization with the detected C toolchain.
  Clang uses ThinLTO; GCC uses its parallel LTO. `--lto-incremental`
  enables LTO and a linker cache under `--cache=<dir>`, defaulting to
  `.bhop-cache`. It requires a compatible Clang linker or GCC 15 or later.
  LTO mode is part of the build cache key. LTO builds retain source
  lines and symbols, with column information unspecified.
- `<c-options>` stand in for the package manifest (spec 13.4) until it
  exists. `-L <dir>` adds a library directory and `-l <name>` a library,
  both passed to the final link in the order given, after every object and
  the runtime, so a linker that drops unused libraries (`--as-needed`)
  keeps them. Each also takes its value joined, `-lsqlite3`, so
  `$(pkg-config --libs sqlite3)` can be passed as it is. A path ending in
  `.c` names a C source file that the manifest would name to be compiled
  with the program (spec 13.4): `build` compiles it with the C compiler and
  links its object with the program. Any other option is a usage error.
  `check` accepts these options and ignores them.
- Exit status: `0` when there are no errors (warnings allowed), `1` when the
  program has errors, `2` for usage errors and for internal compiler errors.
  A crash, a hang, or an exit status other than these is a compiler bug.

### Debugging and profiling

Every build carries debug information that maps the machine code to
`.bhop` lines, so a debugger, a profiler and a crash report speak in
BunnyHopper terms. The build tests check what follows with gdb and the
binary's symbol table, and skip a case when gdb is not installed.

- **Lines.** Code is attributed to the `.bhop` line it was compiled from,
  and a debugger can stop at `<file>.bhop:<line>`. Code the compiler
  generates for a declaration, such as the destruction of a type's values,
  is attributed to the line of that declaration.
- **Columns.** The line table also gives `.bhop` columns, counted as a
  diagnostic's `col` is (1-based, in bytes). A column is 0, meaning
  unknown, or lies on the attributed line: it is never a column of the
  generated C. A call of a function of the program is attributed to the
  column where its call expression starts, so two calls on one line can be
  told apart in a profile. When the call is inlined, the inlined frame's
  call site gives the same line and column.
- **Symbols.** Each function and method of the program has a symbol in
  the executable's symbol table spelled as in BunnyHopper, after its module:
  `main.work`, `main.Point.format`, `std/json.Tokens.next`. The module is
  its import path; the root module is named after the target, the `.bhop`
  file's stem or the directory's name. An instance of a generic function
  or of a method of a generic type writes its type arguments as in
  BunnyHopper: `std/prelude.List[i32].push`, `main.largest[f64]`, with a user type
  in a type argument named after its module too (`main.wrap[main.Point]`).
A symbol name holds no space, so tools that split their input on spaces
read it whole: types in it are written as in BunnyHopper with the spaces left
out (`main.pair[i64,str]`, `?(i64,void)`, `std/fs.Walk!std/io.IoError`). A function
  literal is named after the function it is written in, with `.fn#<n>`,
  `n` counting the literals of that function from 1 in source order. A
  name longer than 256 bytes is written as its first 240 bytes, `#` and a
  hash of the whole name.
  A helper the compiler splits out of a function, such as its cold
  cleanup path, is named after that function with a `.` and a role
  (`main.work.cleanup#1`); a shared helper, such as a vector operator,
  after what it does and its types. The runtime's own functions keep their
  C names. A debugger's backtrace
  shows each frame of the program under a name that contains its
  BunnyHopper name (`work` for `fn work`).
- **Frame pointers** are kept in every build, so a sampling profiler can
  walk the stack cheaply, across the stack switch into the main task too.
- **`--opt=debug`** builds for stepping, without optimization. Each
  parameter and each binding of the program (`let`, `var`, pattern and
  loop bindings) is then a variable of the debugger under its BunnyHopper
  name, from the line after it is initialized to the end of its scope,
  and an integer, `bool`, `char` or float in it prints as its value. The
  option changes nothing else the program does, and is part of what a
  cached build is keyed by. Without it a build is optimized and a
  variable may be shown as optimized out.

### Diagnostics

Without `--diagnostics=json`, diagnostics are human-readable on standard error,
in the form `file:line:col: error[slug]: message`. Diagnostics go to
standard error for every command, `check` included, so a consumer reads
them the same way whichever command it runs; the exit status gives the
verdict.

With `--diagnostics=json`, each diagnostic is one JSON object on its own line
of standard error, and nothing else is written there:

```json
{"severity": "error", "slug": "use-before-assign", "file": "t/x.bhop", "line": 12, "col": 5, "end_line": 12, "end_col": 9, "message": "..."}
```

- `severity` is `error` or `warning`, or `fatal` for a tool failure
  (below).
- `slug` is stable and listed in [diagnostics.md](diagnostics.md) with the
  spec section it enforces. Messages are free text, and conformance tests
  never test them. A message depends only on the inputs that 7.3 rule 3
  lists for the declaration it is reported in, so a cached run reports the
  same one (7.4).
- `line` and `col` are 1-based; `col` counts bytes. The line is the one the
  rule is about: for a use of a moved value, the line of the use.
- `file` is the path as given on the command line, joined with the file's
  path inside a directory.
- `end_line` and `end_col` are optional, and come together: the end of the
  source range the diagnostic is about, such as the whole name of an
  undefined name or the whole expression of a type mismatch. The end is
  exclusive and counted like `line` and `col` (1-based, `col` in bytes), so
  a range on one line covers the bytes from `col` to `end_col - 1`. The
  range starts at `line` and `col`, is never empty, and lies in `file`.
  It may span lines. Its end may be one byte past a line's last byte
  before the line feed, and a range may end at column 1 of the next line.
  A diagnostic without them is about the point `line`, `col`. Consumers
  that don't know the fields ignore them, so adding them never breaks one.

A **tool failure** is a run that ends with status `2`: a usage error, an
unreadable input, a construct the compiler does not implement yet, a
failure of the C compiler or the linker, or an internal error. With `--diagnostics=json` it too is reported as one JSON object per
failure, with `severity` `fatal`, so standard error holds nothing but JSON
lines, wherever the option stands on the command line: a usage error in
an argument before it is reported as JSON too.

```json
{"severity": "fatal", "slug": "not-implemented", "message": "..."}
```

`file`, `line` and `col` (and the range) are present when the failure has
a source location, such as an unimplemented construct, and left out
otherwise. Two exceptions: `cannot-read` gives `file`, the path that
cannot be read, without `line` and `col`; and a failure in code the
compiler generated has no `file`, since that code is not a source file,
and names its place in `message`. Multi-line text, such as the C compiler's output, goes into
`message` with its line feeds escaped. The slugs of tool failures are
listed in [diagnostics.md](diagnostics.md#tool-failures). A run with a
`fatal` record says nothing about whether the program is valid: a
consumer must not clear earlier diagnostics because of it.

A compiler may stop after the first errors of a phase (for example after a
syntax error), but must report every error that a test annotates when the
rest of the program is valid, since tests contain one kind of error each.

## 2. Program behavior

A built program writes its output to standard output and standard error as the
program says. `kprint` writes to standard error.

Exit status: the value returned by `main` (`0` for `void`), `1` when `main`
returns an error, and `101` after a panic. Tests return only values from 0 to
125 from `main`.

Executable tests run on LP64 targets (Linux and macOS on x86-64 and AArch64), where
`isize` and `usize` are 64 bits, C's `char` is 8 bits, `int` 32 bits and
`long` 64 bits (spec 13.2), and the target maximum of a vector's alignment
(spec 3.3) is 64 bytes. Parsing, checking and incremental build tests also run on ARM64 Windows,
where the LLP64 data model makes C's `long` 32 bits (spec 13.2). Build
scenarios select platform-specific source files for the host (spec 10.7).

libc and libm are linked into every program (spec 13.4). A test has no
package manifest, so other libraries and C source files come only from its
`c-options` (section 3): without them, it calls only functions of libc and
libm, each declared with `extern fn` (spec 13.4).

A panic writes to standard error, after anything the program wrote before it:

```text
panic[<kind>]: <message>
  at <file>:<line>:<col>
```

followed optionally by further `  at` lines of the stack trace, innermost
first. `<kind>` is a slug from the panic table of
[diagnostics.md](diagnostics.md), such as `integer-overflow`,
`index-out-of-bounds` or `explicit` (a call to `panic`). The first `at` line
is the location of the failing operation (spec 9.10). The runner compares
its file and line; the column is not compared.

A panic in any task is reported in this form, at the failing operation in
that task's code, and ends the process with status 101 (spec 11.2). The
output that 2.1 orders before the panic comes before the report. The first
panic to reach the runtime is the last output of the process (spec 9.10).

When `main` returns an error (spec 9.11), the program writes to standard
error, after anything it wrote before:

```text
error: <the error's {} form>
  at <file>:<line>:<col>
```

with one `  at` line for each unwrap of `try` and each `fail` in the error's
return trace,
starting where the error was first raised, and nothing after them, and exits
with status 1. Tests keep traces short enough that bounded trace storage
(spec 9.8) loses none of them. The runner compares the text of the `error:`
line, and the file and line of each `at` line; the column is not compared.

### 2.1 Programs with tasks

Expected output never depends on scheduling: on the number of threads, on
which task runs first, on when a task yields its thread, or on the machine's
speed. A test relies only on these orders (spec 11):

- Within one task, effects happen in program order. Everything a task does
  before `spawn`, the evaluation of its arguments included, comes before the
  new task starts (11.2).
- Everything a task does comes before `join` of its handle returns, before a
  chosen `join_op` arm runs, and before its scope's block exits (11.2,
  11.5).
- A value is sent before it is received (11.4). Only one task at a time holds
  a `Mutex`, so no update made under it is lost; `Atomic` operations are
  sequentially consistent (11.9, 11.11).
- A blocking operation other than `join` in cancelled code fails with its
  cancellation error, also when it starts after the cancellation and when it
  could complete at once, except in cleanup code (`defer`, `errdefer`,
  `drop`); a `select` in cancelled code runs its `cancelled`
  arm (11.3, 11.5). `io.print` and `kprint` are not cancelled.
- A channel delivers values in the order their sends completed (11.4).
- The output of each `io.print` call is contiguous in the stream, and
  `io.print` output is written before any later output to standard error
  (std 4.4).

A test never depends on:

- the order in which writes from tasks that these rules do not order reach
  a stream. A test that prints from several tasks orders them: it prints from
  one task after `join`, sends the values to one printing task, or passes a
  turn (a task prints, then sends; the next receives, then prints);
- which of several ready arms a `select` chooses (11.5): exactly one is
  ready, or the arms have the same effect on the output. The choice is
  uniformly random, so a test may expect that over many `select`s each
  ready arm is chosen at least once, when the probability that a correct
  implementation fails the test is below 2^-100 (two arms always ready over
  200 `select`s fail with probability 2^-199);
- timing, except as 2.3 allows.

A test does not wait by spinning on an `Atomic` or on
`runtime.is_cancelled()`; it blocks in `join`, a channel, a lock or a timer.
The exception is a test whose subject is the safe point at function entry
or `runtime.yield()` (spec 11.1): its loop reaches that safe point in every
round, and watches an `Atomic` because every channel operation is a safe
point of its own.
At most 100 tasks, `main` included, are alive at once, and no task's stack
grows past 64 MiB, so that the suite runs in modest memory. A test that
overflows a stack does so in a task spawned with `stack =` at most 64 MiB;
only a test whose subject is the main task's default maximum (spec 11.1)
lets the main task reach it.

### 2.2 Native threads

Each spawned task runs on its own operating-system thread. The runner still accepts historical `workers: N` headers and sets `BHOP_WORKERS` for those tests, but the runtime does not read it. New tests should assert observable behavior (such as a blocked child not preventing its sibling from finishing), not a pool size or a scheduling order.

### 2.3 Time

Only lower bounds on time can be observed reliably: `time.sleep(d)` and
`time.after(d)` end no earlier than `d` after they start, and a scope's
deadline does not pass before it is due (spec 11.3, 11.5, std 7). How much
later they end, and how fast code runs, depends on the machine. A test may
expect:

- a lower bound measured on the monotonic clock: after `time.sleep(d)`,
  `start.elapsed() >= d`;
- the order of two events whose bounds differ by at least 2 seconds: a scope
  with `timeout = 50 * time.MILLISECOND` is cancelled before a task in it
  that sleeps 3 seconds wakes, so the sleep fails with cancellation;
- that code that does not block, such as `s.cancel()` or a `spawn`, happens
  before a sleep of at least 2 seconds, started at about the same time, ends.

It never expects an upper bound on elapsed time and never prints a
duration it measured. No duration in a test exceeds 5 seconds, and those a
correct run waits out add up to at most 1 second, so a correct run ends long
before the 10-second limit of run mode, and a wrong one prints wrong output
instead of timing out.

### 2.4 kprint diagnostic output

`kprint` formats and writes external standard error immediately, including from
kernel helpers and workers (spec 12.7). Calls in one task keep program order;
independent tasks have no output ordering guarantee. Tests must not require a
particular interleaving. There is no deferred parallel-loop ring or lost-message
report. Application logging instead uses owned records collected by a controller.

### 2.5 Leak report

A built program reads the environment variable `BHOP_REPORT_LEAKS`. When
it is `1`, and the program ends because `main` returned, after `main`'s task
has finished and its values have been destroyed (spec 7.8), the runtime
counts the counted objects still alive (the objects behind `shared T`,
`shared dyn I` and `shared fn` handles, spec 7.8), other than those that the
value of an initialized `once let` reaches, directly or through other
objects. When the count `<n>` is not zero, it writes one line to standard
error, after everything else the program writes, the report of an error
from `main` included:

```text
leak: <n> counted objects alive at exit
```

Such objects are kept alive by cycles of handles through the contents of a
`Mutex` (spec 7.7) or by handles given to C (spec 13.6). Nothing is reported after a panic
or after `os.exit`. The variable never changes what a program
does otherwise. It is a debugging aid and not a rule of the language:
conformance tests never depend on it, and the runner passes it through like
any other variable, so reviews can run the suite with it set.

The report is part of the compiler contract, and is checked outside the
conformance suite by `python3 tests/leaks/run.py [--compiler PATH]
[--sanitize]`. Each `tests/leaks/<name>.bhop` is a program with the
directive `// expect-leaks: N`, and optionally `// expect-exit: N` (default
0) and `// detect-leaks: 1`. The script builds it, runs it with
`BHOP_REPORT_LEAKS=1`, and passes when the exit status is as expected
and the last line of standard error is
`leak: N counted objects alive at exit`, or, for `expect-leaks: 0`, when no
line of standard error starts with `leak:`. With `--sanitize` it builds with
that flag and runs with `ASAN_OPTIONS=detect_leaks=0`, since most of these
programs leak on purpose; a program with `// detect-leaks: 1` must free
everything it allocates, and runs with `detect_leaks=1`, so that a leak
LeakSanitizer finds fails it. It exits `0` only when every program passes. Reviews run it beside the conformance suite.

## 3. Test files

A test is a `.bhop` file under `tests/conformance/<chapter>/`, or a directory
there with a `main.bhop`. The runner reads these comment directives:

| Directive | Meaning |
|---|---|
| `// Spec: 7.2 Moves` | required: the section the test enforces |
| `// Milestone: 3` | required: the bootstrap milestone that makes it pass (bootstrap plan 3) |
| `// expect-stdout:` | the following lines are the exact standard output, each ending in a newline: `//   text` (comment, then three spaces) is the line `text`, and a bare `//` is an empty line; the block ends at the first line of any other form |
| `// expect-stderr:` | the same, for standard error |
| `// expect-exit: N` | the exit status, when it is not 0 |
| `// expect-panic: kind` | the program panics with this kind at the line marked `//~ panic`. With `stack-overflow` and no explicit exit status, a native `SIGSEGV` or `SIGBUS`, or `SIGABRT` with the fatal stack overflow report, also satisfies the test |
| `// expect-error: text` | `main` returns an error whose `{}` form is `text`; the lines marked `//~ trace[N]` are its trace |
| `// max-memory: N` | the program's peak resident memory is at most `N` MiB |
| `// requires: file-symlink` | the fixture creates a file symlink. On Windows the runner probes the test volume with the current account and reports a skip if Windows denies the symlink creation privilege. Other setup failures remain failures |
| `// not-under: thread-sanitizer reason` | the test is not run under `--sanitize=thread`, for the reason given; for a program whose behaviour ThreadSanitizer cannot run, such as recursion about 100,000 levels deep on the runtime's growing stacks, which it ends with `ThreadSanitizer:DEADLYSIGNAL` or by running out of memory. The test still runs in every other mode |
| `// workers: N` | the program is run with `BHOP_WORKERS=N` (section 2.2), N from 1 to 256 |
| `// args: a b c` | the program is run with these arguments, split at spaces, after its name, which is the absolute path of the executable |
| `// c-options: {dir}/shim.c -L{lib} -lpoint` | `<c-options>` (section 1), split at spaces, passed to `bhopc check` and `bhopc build`; `{dir}` is the test's directory, which may hold C source files for the program (spec 13.4), and `{lib}` a directory where the runner has built, for each subdirectory `clib/<name>/` of the test's directory, a static library of its `.c` files (`<name>.lib` on Windows, `lib<name>.a` elsewhere). `CC` selects the compiler, defaulting to `clang` on Windows and `cc` elsewhere |
| `//~ error[slug]` | at the end of a line: exactly one error with this slug is reported on this line |
| `//~ warning[slug]` | the same for a warning |
| `//~ panic` | the line where the panic, is reported |
| `//~ trace[N]` | the line of the `N`th `at` line of the error trace, counting from 1 |

Several `//~` annotations may share a line: `//~ error[a] error[b]`.

Rules for directives:

- `//~` is read as plain text wherever it appears, even inside a string
  literal or an unterminated comment, so a test never contains `//~` except
  as an annotation.
- A comment line `// Name: ...` whose name equals a directive's name when case
  and spaces before the `:` are ignored, but is not spelled exactly as in the
  table (`// mode: parse`, `// Mode : parse`), makes the test malformed.
- A test cannot have both `//~ error` or `//~ warning` annotations and an
  `expect-` directive.
- `expect-panic` expects exit status 101. A native stack fault also
  satisfies `expect-panic: stack-overflow` when no explicit exit status is
  given. An `expect-exit` beside `expect-panic` must be 101.
- A test with `expect-panic` has exactly one `//~ panic` annotation.
- `expect-stderr` may be combined with `expect-panic`. It then gives the
  exact standard error before the `panic[...]` line.
- `expect-error` implies exit status 1; an `expect-exit` beside it must be
  1. A test cannot have both `expect-error` and `expect-panic`.
- `//~ trace[N]` annotations need `expect-error`. Their numbers run from 1
  without gaps, and one line may carry several, as when a trace passes a line
  twice: `//~ trace[2] trace[3]`. With annotations, the trace must have
  exactly that many `at` lines, each on the annotated file and line; without
  any, the trace is not compared.
- `expect-stderr` may be combined with `expect-error`. It then gives the
  exact standard error before the `error:` line.
- `workers` needs an `expect-` directive. A test sets it only when its
  subject is scheduling on that many workers, as a task that must not keep
  the one worker from another task (spec 11.1).
- `args` needs an `expect-` directive and at least one argument. An
  argument cannot hold a space or be empty.
- `max-memory` needs an `expect-` directive, and `N` is a positive whole
  number. The runner measures the peak resident set size of the program's
  process, as the operating system reports it when the process is waited
  for. It includes a sanitizer's own memory, so a bound leaves room for
  one: AddressSanitizer keeps up to 256 MiB of freed memory in quarantine,
  and no bound is below 512 MiB. A test bounds memory only to check a rule
  of the spec that memory is freed, such as 9.10 step 4, and is written so
  that a correct run stays far below its bound and a leaking one goes far
  above it.

The mode follows from the directives:

- **check mode**, when the test has `//~ error` or `//~ warning` annotations,
  or no `expect-` directive: the runner runs `bhopc check`, and passes when
  the reported (severity, slug, file, line) diagnostics equal the annotated
  ones, each reported exactly once. Diagnostics in other files of a directory
  test are annotated in those files.
- **parse mode**, the same as check mode with `--stop-after=parse`, when the
  test has `// Mode: parse`. Used only for tests of the syntax (chapter 2 and
  Appendix A).
- **run mode**, when the test has an `expect-` directive: the runner builds
  the program, expecting no errors, runs it with the arguments of `args`
  (none without it) and empty standard input, in a new, empty working
  directory that holds nothing else, not even the executable, and compares standard output (as empty when there is no
  `expect-stdout`), standard error (when expected), exit status, and panic
  kind and location (file and line), or the error from `main` and its
  trace, and the program's peak memory against `max-memory`. The panic
  checked is the first report on standard error, as specified in 2.1. When the test expects a panic and no `expect-stderr`, only the panic
  lines are checked on standard error; with `expect-stderr`, standard error
  before the `panic[...]` line must equal it. An expected error is found at
  the last line of standard error that begins with `error: `, and is checked
  in the same way. A run is killed after 10 seconds, or 60 seconds in a
  build with `--sanitize=thread`, which slows a program by 5 to 15 times.

A test whose expectations are wrong is worse than no test: expected output is
derived from the specification, never from what a compiler prints.

A test that writes files writes them in its working directory, with
relative paths, and need not remove them: the runner removes the
directory after the run. The runner passes its environment to the program
with `BHOP_TEST_ENV=1` so a test can read a known value.
`BHOP_TEST_PYTHON` gives the path to the runner's interpreter with forward slashes. Its directory is first on the test process's `PATH`, so fixtures can also exercise lookup by bare executable name.
The suite is not run as the superuser: tests of `PermissionDenied` rely on
the permissions of files being enforced.

## 4. The runner

```
python3 tests/run.py [paths...] [--compiler PATH] [--milestone N] [--jobs N]
                     [--sanitize | --sanitize=thread] [--opt LEVEL]
                     [--cache] [--verbose]
```

- Runs every test under the given paths (default `tests/conformance`), in
  parallel. `--compiler` defaults to `bootstrap/build/bhopc`.
- `--sanitize` and `--sanitize=thread` are passed to `bhopc build` as they
  are (section 1), and `--opt LEVEL` as `--opt=LEVEL`, so the whole suite
  can run at another optimization level; without it the runner passes no
  `--opt`, and the compiler builds at its default.
- `--cache` runs every test that builds with the build cache (section 7):
  each such test gets a new, empty cache directory, passed as
  `--cache=<dir>` to two `bhopc build` commands, cold and then warm. The
  warm build must report the same diagnostics and write the same
  executable (section 7.4), which then runs. A cache per test, rather
  than one per worker, keeps each failure reproducible on its own. The
  runner makes the directories under a temporary directory of its own and
  removes them.
- `--milestone N` runs only tests whose `Milestone` is at most `N`.
- `--check-only` selects cases that parse or check source without executing a compiled program.
- `--frontend-only` runs the diagnostic check on every selected fixture, including programs with runtime expectations. Its pass count measures front-end behavior only.
- Prints one line per failing test, with the reason (a missing or unexpected
  diagnostic with its line, the first differing output line, a wrong exit
  status or panic location), and a summary. Exits `0` only if every selected
  test passed.
- A test file that lacks `Spec` or `Milestone`, or has malformed directives,
  is reported as a failure of the test itself.

## 5. Oracles

`tests/oracle/syntax_diff.py` checks the compiler's parser against
`tools/grammar/check.py`, an independent implementation of Appendix A: for
every code example in the specification and for generated variations of
them, `bhopc check --stop-after=parse` must accept exactly the inputs the
grammar accepts. Inputs that the grammar accepts but A.7 rejects are
excluded from the comparison, since the grammar alone cannot judge them.

`tests/oracle/arith.py` checks scalar arithmetic, conversions and
evaluation order against a reference model written from the
specification (its docstring lists what it covers and leaves out).


## 6. Scaling tests

Scaling tests check cost rule C5 of
[rationale.md](rationale.md#compile-speed-at-the-scale-of-1b-lines): the
compiler's time and memory grow linearly with the size of a unit.

- A scaling test is a generator `tests/scale/<name>.py` that prints one BunnyHopper
  program for a size `n`. It produces the worst plausible shape of one
  feature: long chains of `try` unwraps, state-table matches, many generic calls with
  expected types, deep type aliases, large constant expressions, and so on. There is one
  for every feature whose cost risk is above low in
  [compile-cost-study.md](compile-cost-study.md#2-features-locality-and-bound).
- The runner compiles the program at `n`, `2n` and `4n`, measuring user time
  and peak resident memory, each the median of three runs. It fails when
  either grows by more than a factor of 2.3 between two sizes.
- Small sizes (`n` up to 16k statements) run on every commit, large ones (up
  to 256k) nightly.
- `python3 tests/scale/run.py` runs them (`--large` for the nightly sizes,
  `--only NAME`, `--compiler PATH`). Times below 50 ms and memory below
  32 MB count as those floors, so noise in tiny runs is not a failure.
  [tests/scale/README.md](../tests/scale/README.md) lists the generators and
  how to write one.
- A build scaling generator prints a program of `n` modules and an edit of
  one function body in a leaf module. The runner builds the program with an
  empty cache, applies the edit, and builds again with that cache. The
  build from an empty cache stays within the factor of 2.3. The rebuild is
  flat in program size: beyond reading the files and linking, its work does
  not grow, so the counts of each event in its build log (7.2) are equal at
  every size, and its time and peak memory grow by at most a factor of 1.2
  when the module count doubles. Both builds are measured as the least of
  three runs, not the median.
- An edit whose work is proportional to `n` by its nature, such as the body
  of a generic that each of the `n` modules instantiates with a type of its
  own, so that each instance is generated again (7.3 rules 4 and 8), is
  declared with the events whose count grows by one per module: those
  counts, less `n`, and the counts of the other events are equal at every
  size, and the rebuild's time and peak memory may grow by the factor of
  2.3.

- A run-time generator measures the program instead of the compiler,
  where the specification fixes a run-time cost, such as passing a place
  by reference (spec 7.3). The runner builds the program at `n`, `2n` and `4n` and runs it, and
  the program's user time and peak memory, each the median of three runs,
  grow by at most the factor of 2.3. When the generator also gives a
  baseline, a program doing the same work without the feature, the
  program's time is instead at most 2.0 times the baseline's at each size.
  A program that reserves much more address space than it touches, as task
  stacks do (spec 11.1), runs without the runner's address-space cap and
  checks its own resident memory.

Language limits ([diagnostics.md](diagnostics.md#language-limits)) are
tested by conformance tests, not scaling tests: each limit has a test at the
limit, which passes, and one past it, which reports the slug.

A compiler change that adds a pass, a table or a traversal states its bound
in a comment at the pass, and comes with a scaling test when the bound
involves more than `n`. Reviews check that no pass keeps dense per-block or
per-local sets over a whole function, copies per-scope data to every exit or
use site, or walks a type's structure without memoizing per type.

## 7. Build tests

Build tests check separate compilation (spec 10.3 and 10.4): a compiler with
a build cache gives exactly the results of a build from scratch, and does not
repeat work whose result the cache holds. Which programs are valid and what
they do never depends on the cache, so the work a cache saves is not a rule
of the language. It is fixed here, as part of the compiler contract, and both
compilers implement it.

### 7.1 The cache

- `--cache=<dir>` makes the compiler use `<dir>` as its build cache, and
  create it when it does not exist. Without `--cache`, the compiler reads and
  writes no cache. `check` and `build` share a cache: a `build` reuses the
  checks that an earlier `check` stored.
- A cache only saves work. Whatever a cache holds, a run gives the same
  diagnostics, exit status and executable as a run with an empty one (7.4).
- The compiler never removes entries from a cache by itself; deleting the
  directory empties it. Several compilers may use one cache at the same time,
  and a compiler killed during a run leaves a cache that later runs can use.
  The build tests check neither.
- A cache directory that cannot be created, read or written, and a log file
  that cannot be written, are errors of the installation, not of the program:
  the compiler exits with `2` and reports no diagnostic of the program;
  with `--diagnostics=json` it writes a `fatal` `cannot-write` record.
- A cache whose files something other
  than the compiler has damaged (cut short, overwritten with other bytes,
  replaced by the contents of other files of the cache, or deleted) is
  not such an error. The compiler gives the same diagnostics, exit status
  and executable as with an empty cache, and does not crash: it treats an
  entry it cannot trust as missing, and stores the results it computes
  again in its place, so 7.3 holds for the runs after it. The build tests
  check this with `damage-cache` steps (7.5).

### 7.2 The build log

`--build-log=<file>` writes the build log to `<file>`, replacing it, with or
without `--cache`. It is a file and not a stream because standard error holds
the diagnostics. Each line is one JSON object, an *event*, for one unit of
work the compiler did in this run. A result taken from the cache is not
logged. The order of events is not specified, since work may run in
parallel. The log is written also when the program has errors.

| `event` | Other fields | Logged when |
|---|---|---|
| `parse` | `module`, `file` | a source file was parsed |
| `interface` | `module` | a module's interface (spec 10.3) was computed and hashed |
| `check` | `module`, `decl` | a module-level declaration was checked: a function or method with its signature and body, moves and overlapping arguments included; any other declaration as a whole |
| `codegen` | `module`, `decl`, and `args` for an instance | code was generated for a function or method, an instance of a generic one, the code of a type, or a module-level variable |
| `link` | none | the executable was linked |

```json
{"event": "check", "module": "geometry/shapes", "decl": "Circle.area"}
{"event": "codegen", "module": ".", "decl": "swap", "args": ["i32"]}
```

- `module` is the module's name for importing: its path relative to the
  program's root, such as `util` or `geometry/shapes`, or `std/io` for the
  standard library. The root module, the directory given on the command
  line or a single file, is `.`. An instance belongs to the module of the
  generic declaration.
- `file` is the path as in diagnostics (section 1).
- `decl` is the declared name: `main`, `Point`, `MAX`, and `Type.name` for a
  method or associated function, without type parameters (`Counter.inc`,
  `Pair.show`). Function literals and decorator wrappers belong to the
  declaration they are written in. Code the compiler generates for a type,
  such as drop glue and structural operations
  ([compile-cost-study.md](compile-cost-study.md#35-uncached-queries-over-type-structure-medium-high)
  3.5), is logged under the type's name, never as `Vec2.eq`.
- `args`, only on the `codegen` event of an instance, lists its type and
  constant arguments: those of the type first, for a method of a generic
  type, then the function's own. A type is written as in source, with these
  rules, so that each type has one spelling: aliases are replaced by what
  they name; `vec` and `mat` types take the long form (`vec[f32, 4]`, never
  `f32x4`); a declared type is prefixed with its module and `:` unless it is
  declared in the root module or predeclared (`Point`, `util:Point`,
  `List[util:Point]`); elements are separated by `, `; one space follows a
  keyword or a mode (`shared T`, `[]mut T`, `dyn I`) and surrounds `!`; there
  are no other spaces. A constant is written in decimal.
- Other events may be logged, and events may carry other fields. The names
  of other events begin with `x-`. Tests ignore both.
- A kernel function with closure parameters is generated once for each
  combination of closures passed to it (spec 12.2, 8.7). Each such
  specialization is an instance: `args` lists its type and constant
  arguments, then one name per closure parameter, in order. A closure is
  named by where it is written. A kernel function named as a value is
  written by its name, as a declared type is (`saxpy`, `util:saxpy`). A
  function literal is written as the `decl` it belongs to, prefixed like a
  type, then `#` and its number among the function literals of that
  declaration in the order they start in the source, counting from 1,
  nested ones included (`row_sum#1`, `util:Grid.sum#2`). The body of a
  decorated kernel function, passed to its decorator (spec 4.8), is the
  declaration's name followed by `#0`. A closure parameter passed on is
  named by the closure it was given. A literal written in a specialized
  kernel function or in an instance of a generic function is named by that
  instance, its `decl` followed by its arguments in brackets:
  `apply_twice[shifted[triple]#1]`, `kern[g[i32]#1]`. So `row_sum` of spec
  12.2 logs
  `{"event": "codegen", "module": ".", "decl": "reduce_range", "args":
  ["row_sum#1", "row_sum#2"]}`, written `reduce_range[row_sum#1, row_sum#2]`
  in a scenario. In rule 8 of 7.3, a closure argument is the same only when
  it has the same name and the same tokens.

Each unit is done at most once per run: a file is parsed, a module's
interface computed, a declaration checked, a declaration or instance
generated, and the program linked at most once. A `check` logs no `codegen`
and no `link` event.

### 7.3 Work a cached run does not repeat

These are upper bounds. Each unit of work has inputs, and *done with this
cache* means done from the same inputs by any earlier run that used the same
cache directory, not only the last one. The *tokens* of a declaration
include its doc comment; its *source* is its tokens, its file, and the line
and column where it starts, on which every position reported inside it
depends. So a declaration below an edit that adds a line has the same tokens
but another source.

1. A file is parsed only if no parse of the same bytes at the same path was
   done with this cache, or if the run computes its module's interface, or
   checks or generates code for a declaration of its module.
2. A module's interface is computed only if it was not done with this cache
   from the same files and, in the modules it imports, the same check
   interfaces of the declarations its own interface names: the types in its
   `pub` signatures, and those whose summaries its types' summaries are
   computed from (spec 10.3). Instantiation interfaces are never among
   these inputs: the check interfaces that an instantiation
   hash covers (spec 8.7) are read when an instance is keyed (rule 4), not
   when the interface is computed.
3. A declaration is checked only if it was not done with this cache from
   the same source and, for every name it uses, written or implied (spec
   10.3), the same declaration that the name resolves to (or none) with the
   same check interface. A declaration is identified by its module and
   name, so one moved to another file of its module is the same
   declaration for its users. Every declaration, `pub` or not, has a check
   interface (spec 10.3). Within its own module, a type's check interface
   includes its private fields; in other modules, its summary stands in for
   them. So a change to other declarations of its file or module that leaves
   these inputs alone does not check it again.
4. A function or method is generated only if it was checked in this run, or
   its code was not decided with this cache from the same source and check
   inputs, the same layouts of the types its code uses, and the same types
   of the fields it reads. An instance is generated only if no instance
   with the same key was decided with this cache: the instantiation hash of
   its body's source, which covers the check interfaces of the names the
   body uses, and the definitions of its arguments (spec 8.7). The bodies
   of the generics it instantiates are not in the key, so editing a generic
   body generates only that generic's own instances again. A type's code is generated only
   if it was not decided with this cache from the same definition. A type's
   *definition* is its declaration: type parameters, fields with their
   types, defaults and attributes, listings, and which methods it has, with
   their signatures, never a method body. A run *decides* a unit's code when
   it generates it, or finds from the same inputs that it is not generated,
   because nothing the program runs reaches it or because the program has
   errors. A decision is cached like any other result, but a decision not
   to generate holds only while its reason does: while nothing the program
   runs reaches the unit, and, for a program with errors, only for a run on
   the same files.
5. A `build` that logs no `codegen` event links only if the executable it
   produces differs from the last one linked with this cache.

So a run of the same command on the same files as the run before it, with
the same cache, logs no event at all, and a run on files that an earlier
run checked logs no `check` event.

These are lower bounds:

6. With an empty cache, every declaration of every module of the program is
   checked, used or not, and a `build` links.
7. A declaration is checked if no earlier run with this cache checked it
   with the same tokens.
8. In a `build`, `main`, and every non-generic function or method that
   `main` calls, directly or through other functions, is generated if no
   earlier build with this cache generated it with the same tokens, and so
   is an instance
   the program uses if no earlier build generated one from a generic body
   with the same tokens and the same arguments. A call here is any call the
   program makes, written or implied (spec 10.3): `drop`, the `each`,
   `each_mut` or `each_move` behind a `for` over a declared type, and the
   methods a conversion to `dyn` puts in its table.

A test may expect an exact set only where the bounds meet: for example a
step that changes one function body without adding or removing lines, or
that edits the last declaration of a file, and changes no check interface,
or a step that returns to files an earlier step built, where both bounds
are empty. Elsewhere it states bounds. Generated type code has no lower bound, so an
exact set of generated code fits only steps that change no type.

### 7.4 Determinism

- The diagnostics of a run with a cache are those of a run with an empty
  cache: the same JSON objects, every field included, though in any order.
  The exit status is the same.
- The executable of a `build` is byte for byte the one built with an empty
  cache, also when the working directory, the cache directory, or both are
  elsewhere, as long as the program path and `-o` are given as the same
  relative paths. So it contains no absolute path, time, user or host name,
  or random value, and does not depend on the order of directory listings or
  on how work is scheduled.
- Of the program's files, the executable depends only on the sources of
  its declarations (tokens, file paths and positions), never on other bytes.
  An edit that changes no declaration's source, such as a comment inside a
  body that moves no token, leaves it byte for byte the same, so a `build`
  after it does not link (7.3 rule 5).
- Not covered: another C compiler or linker, or another version of one,
  another target, `--sanitize`, and changes to the environment.
- The build log is not deterministic.

### 7.5 Scenarios

A scenario is a directory under `tests/build/`:

```text
tests/build/<name>/
  scenario.txt   the headers and the steps
  0/             the initial program tree
  1/             the files that step 1 adds or replaces
  2/ ...
```

`scenario.txt` is read by lines, with the comment syntax of section 3:

```text
// Spec: 10.4 Separate compilation
// Milestone: 7
// Editing a function body checks and compiles that function only.

// Step: 0
// Command: build
// expect-stdout:
//   5
// checked at least: main, util:add

// Step: 1
// Command: build
// expect-stdout:
//   6
// checked: util:add
// compiled: util:add
```

| Directive | Meaning |
|---|---|
| `// Spec: ...`, `// Milestone: N` | required, once each, before the first step; `N` is at least 7 |
| `// Step: N` | starts step `N`; steps are numbered from 0 without gaps, in order |
| `// Command: check` or `// Command: build` | required in every step |
| `// delete: <path>` | the step deletes this file of the tree, before adding its own files; one path per line, not in step 0 |
| `// expect-...` | as in section 3, for a `build` step that runs the program |
| `// checked: <names>` | the `check` events of the scenario's modules name exactly these declarations |
| `// checked at most: <names>` | every such event names one of these |
| `// checked at least: <names>` | each of these is named by such an event |
| `// compiled: <names>`, `... at most:`, `... at least:` | the same for `codegen` events |
| `// parsed: <modules>`, `... at most:`, `... at least:` | the same for the modules of `parse` events |
| `// interfaces: <modules>`, `... at most:`, `... at least:` | the same for `interface` events |
| `// linked: yes` or `// linked: no` | whether there is a `link` event |
| `// damage-cache: <how> <which>` | the step damages files of the cache before its command runs (below); not in step 0 |

- `<names>` is a comma-separated list, or `none`. A declaration of the root
  module is written by its `decl`, any other as `module:decl`, and an
  instance adds its `args` in brackets: `main`, `Counter.inc`,
  `util:add`, `swap[i32]`, `util:Pair.show[i32, Point]`. `<modules>` lists
  module names, `.` for the root.
- The scenario's modules are those not named `std` or `std/...`; events of
  other modules are ignored. A step without log directives checks only
  what every step checks (below). A kind may have one exact list, or an
  `at most` and an `at least` list, not both.
- Other `//` lines and blank lines are comments. A misspelt directive, as
  in section 3, makes the scenario malformed.

`damage-cache` damages the cache the
way a crash, a full disk or a careless tool might, to check 7.1. The
runner applies it after the step's file edits and before its command. It
takes the regular files under the cache directory, at any depth, sorted
by their paths relative to it (as bytes), and counts them from 1; `<which>`
selects `all` of them, the `odd` ones (1st, 3rd, ...) or the `even` ones.
`<how>` is one of:

| `<how>` | Each selected file |
|---|---|
| `truncate` | is cut to half its length, rounded down |
| `garbage` | keeps its length; its byte at offset `i` becomes `(i * 167 + 13) mod 256` |
| `flip` | has the lowest bit of its byte at offset `length / 2` (rounded down) inverted; an empty file is left as it is |
| `swap` | takes the contents the next selected file had, and the last one those of the first, so that each holds a valid entry of another key |
| `delete` | is deleted |

A step may have several `damage-cache` lines; they apply in order, each
selecting from the files as the line before left them. A step with one
has no log directives, since the upper bounds of 7.3 assume that the cache
holds what earlier runs stored. It passes the checks every step passes,
so its diagnostics, exit status and executable equal those of a build
from scratch, and the compiler exits with neither `2` nor a crash.

The program after step `N` is the program after step `N - 1`, without the
files step `N` deletes, and with the files of the directory `N/` added or
replacing those at the same paths. `0/` is required and is the whole initial
tree. A step without a directory and without deletions runs again on the same
files. Files other than `.bhop` files, such as C source files, are copied too.

The expected diagnostics of a step are the `//~ error[...]` and
`//~ warning[...]` annotations of all the `.bhop` files of its tree, also those
of files it did not change, as in section 3. Tree files hold no other
directives.

- A `check` step passes when the reported diagnostics equal the
  annotations. It has no `expect-` directive, and `//~ panic` and
  `//~ trace` annotations do not apply to it.
- A `build` step whose tree has diagnostic annotations passes when the
  build reports exactly those. The program is not run, and the step has no
  `expect-` directive.
- Any other `build` step must build without diagnostics. The program is run
  and checked as in run mode (section 3), with the `expect-` directives of
  the step and the `//~ panic` and `//~ trace` annotations of the tree.

Every step also passes these checks:

- the compiler exits with `0` or `1`, consistently with its diagnostics,
  within the time limit;
- the log is well-formed (7.2), names no unit twice, and a `check` logs no
  `codegen` or `link` event;
- the log directives of the step hold;
- the step equals a build from scratch: the runner runs the same command on
  the same tree in another directory with an empty cache, and compares the
  diagnostics, the exit status and the executable's bytes (7.4).

### 7.6 Running scenarios

```
python3 tests/build/run.py [scenarios...] [--compiler PATH] [--milestone N]
                           [--jobs N] [--timeout SECONDS] [--verbose]
```

For each scenario, the runner makes a new directory `<work>`, copies `0/` to
`<work>/prog`, and for each step applies its edits and runs, with `<work>`
as the working directory:

```
bhopc check prog --diagnostics=json --cache=cache --build-log=build.log
bhopc build prog -o prog.exe --diagnostics=json --cache=cache --build-log=build.log
```

So diagnostics and panics name files as `prog/main.bhop` and
`prog/util/util.bhop`, and annotations are matched by the path after `prog/`.
The cache is the same for every step of a scenario and new for each
scenario. The program is run as `./prog.exe` from `<work>`, with the
arguments of the step's `args` directive, if any, the environment of
section 3 and empty standard input, and killed after 10 seconds; a compiler
run is killed after `--timeout` seconds (default 120). For the comparison
with a build from scratch, each step's tree is copied to a second new
directory and built there in the same way, with an empty cache.

The runner prints one line per failing scenario, naming the step and the
reason, and a summary, and exits `0` only if every selected scenario passed.
A malformed scenario is reported as a failure of the scenario.
