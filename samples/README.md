# BunnyHopper sample programs

These are complete programs for learning BunnyHopper and trying its language and
standard-library features together. Unlike conformance tests, which isolate one
rule at a time, samples show how those rules combine in an application.

BunnyHopper is under development. A sample can also expose missing compiler support
or awkward APIs; the [bootstrap compiler guide](../bootstrap/README.md) describes
current implementation limits. The language specification, not a sample's
workaround, defines the intended behavior.

## Run a sample

First [build `bhopc`](../README.md#build-and-run), the compiler that produces
executables. From the **repository root**:

```sh
bootstrap/build/bhopc build samples/logscan/a -o /tmp/bhop-logscan
/tmp/bhop-logscan samples/logscan/sample.log
```

`logscan` reads a log file and prints counts, components, and time ranges. Compare
the output with [`logscan/expected.txt`](logscan/expected.txt). The input includes
malformed lines on purpose; their reported errors are part of the expected
output. A directory such as `samples/logscan/a` is a BunnyHopper module: its `.bhop`
files are compiled together.

For a single-file program using the new hierarchical concurrency direction:

```sh
bootstrap/build/bhopc build samples/hierarchical-concurrency.bhop -o /tmp/bhop-hierarchy
/tmp/bhop-hierarchy
```

Two shops share immutable inputs and start nested read-only workers. Their owned
results return to one controller, which owns the logger and collects records:

```text
totals: 20 20
north: completed
south: completed
```

The sample has no channels, mutexes or atomics. It demonstrates the implemented
worker-input boundary and controller-owned `pkg/log` backend, not completion of the broader
[concurrency migration](../docs/hierarchical-concurrency-design.md).

The commands leave executables in `/tmp`; remove them when finished. Samples
that import C libraries need extra dependencies, described below.

## Lexical references

Two small programs show how braces determine when a mutable borrow ends.
In [the reborrow example](lexical-reborrow.bhop), closing the inner block
restores access through the parent reference. Closing the outer block then
restores access through the original variable.

```sh
bootstrap/build/bhopc build samples/lexical-reborrow.bhop -o /tmp/bhop-reborrow
/tmp/bhop-reborrow
```

It prints `total: 42`.

In [the receipt writer](lexical-writer/main.bhop), the caller lends a text
builder to [an imported function](lexical-writer/receipt/receipt.bhop).
The public signature ties the returned reference to the input loan. The
caller adds receipt lines through that reference, then uses the original
builder after the block ends to append a total and finish the text.

```sh
bootstrap/build/bhopc build samples/lexical-writer -o /tmp/bhop-lexical-writer
/tmp/bhop-lexical-writer
```

```text
Receipt
tea: 3
cake: 4
total: 7
```

## Applications

Start with **logscan** for everyday I/O, or **mini** for a larger, multi-file
program. Each application has a `BRIEF.md` describing its input, output, and
errors; a Python reference implementation; and expected-output fixtures.

| Application | What to read it for | Implementations |
|---|---|---|
| [logscan](logscan/BRIEF.md) | Line-by-line input, parsing, maps, sorting, and user-facing errors | [`a/`](logscan/a/), [`b/`](logscan/b/) |
| [mini](mini/BRIEF.md) | An interpreter: tokens, a syntax tree, type checking, and recursive evaluation | [`a/`](mini/a/), [`b/`](mini/b/), [`c/`](mini/c/), [`d/`](mini/d/) |
| [kv](kv/BRIEF.md) | A persistent key-value store: binary records, checksums, recovery, and file errors | [`a/`](kv/a/), [`b/`](kv/b/) |
| [nbody](nbody/BRIEF.md) | A gravitational simulation: parallel loops, vector arithmetic, and reductions | [`a/nbody.bhop`](nbody/a/nbody.bhop), [`b/nbody.bhop`](nbody/b/nbody.bhop) |

The lettered directories are independent implementations of the same brief,
not modules to link together. They let readers compare approaches to the same
problem. Later letters are additional revisions where present, not a general
versioning scheme. Local `FRICTION.md` files record difficulties encountered
while writing each version; [FINDINGS.md](FINDINGS.md) collects the design feedback.
Those logs are historical evidence, not current feature-support tables.

For `mini`, build one module directory, for example:

```sh
bootstrap/build/bhopc build samples/mini/d -o /tmp/bhop-mini
```

Its [brief](mini/BRIEF.md#expected-output) explains how to run the `.mini` fixtures
and compare standard output, standard error, and exit status. `kv` and `nbody`
provide test drivers. From the **repository root**:

```sh
bootstrap/build/bhopc build samples/kv/a -o /tmp/bhop-kv
python3 samples/kv/tests.py check /tmp/bhop-kv
bootstrap/build/bhopc build samples/nbody/a/nbody.bhop -o /tmp/bhop-nbody
python3 samples/nbody/tests.py check /tmp/bhop-nbody
```

The drivers compare results with checked-in fixtures; the `kv` driver uses a
temporary working directory for its data files. Their `gen` commands regenerate
fixtures; do not use those just to run a test.

## Focused examples

[NEON Gram matrix](neon-gram/) computes channel inner products in single and
double precision with BunnyHopper and C++. A Python checker verifies every entry.

| Program | What it shows |
|---|---|
| [`dns.bhop`](dns.bhop) | Parsing a network packet without copying its fields: the parsed query keeps offsets into the buffer, and the response goes into a caller-provided buffer |
| [`fun.bhop`](fun.bhop) | Lazy sequence stages built on blocks (`each`), with compile-time type parameters and runtime interface dispatch (`dyn`) |
| [`hierarchical-concurrency.bhop`](hierarchical-concurrency.bhop) | Nested workers with immutable inputs, owned results and a controller-owned logger |
| [`http.bhop`](http.bhop) | Request parsing, decorators and explicit error enums |
| [`lisp.bhop`](lisp.bhop) | A tree-walking interpreter with recursive enums, shared immutable lists, and environments linked by index |
| [`pgm.bhop`](pgm.bhop) | Two-dimensional mutable views and in-place image filters |
| [`pipeline.bhop`](pipeline.bhop) | Bounded batches of read-only workers returning private counts to a controller |
| [`red-black.bhop`](red-black.bhop) | A balanced tree whose nodes live in a list and link by index |
| [`sqlite.bhop`](sqlite.bhop) | A small app calling the real SQLite C library through `extern fn` declarations |
| [`sqlite2/`](sqlite2/) | The SQLite app with unsafe C calls isolated in a binding module |

For SQLite prerequisites, build flags, and a temporary-build helper, read
[sqlite.md](sqlite.md). It needs the SQLite library and `pkg-config`; the C API is
declared in the sample with `extern fn`, so no header is read. It is not a
dependency-free first example.
[`report.txt`](report.txt) and [`report2.txt`](report2.txt) are older reviews of
the focused examples, not setup instructions.

## Adding or improving a sample

1. **Describe observable behavior first.** State what the program does, its
   input, exact output, and error cases in a short brief.
2. **Write natural application code.** If a compiler limitation forces a
   workaround, mark it and record what the intended form should be.
3. **Keep a friction log.** Quote awkward code and say whether the issue belongs
   to the language, standard library, compiler, or documentation. Independent
   implementations of a brief can help distinguish a natural idiom from an
   accidental choice; they are a design experiment, not a prerequisite for
   every sample change.
4. **Keep expected results.** Once the program builds, preserve output and exit
   status fixtures so changes to the language or compiler can be checked.
   Update samples and fixtures when an intentional language change affects them.
