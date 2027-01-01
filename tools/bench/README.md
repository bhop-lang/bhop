# Developer benchmarks

These tools measure particular costs in BunnyHopper programs and builds. They are
**on-demand investigations, not a test suite**: a successful run does not certify
performance, and there is no pass/fail speed target here.

Most tools compile a small BunnyHopper program, run it repeatedly, and summarize its
timings. For tests that check how compiler or runtime costs grow as a program gets
larger, use [the scaling tests](../../tests/scale/README.md) instead.

## Comparison suite

To reproduce the full summary table in the root `README.md` across all 7 suites
(runtime geometric means, clean build times, and disk footprints), run:

```sh
make bench-report
# or directly:
python3 tools/bench/report.py --compiler ./build/bhopc --json build/bench-report.json
```

From the repository root, build benchmark binaries or run individual comparisons with Make:

```sh
make bench-build BENCH=algorithms
make bench BENCH=algorithms BENCH_ARGS='--case held-karp --repeats 15'
make bench BENCH=json BENCH_BACKEND=c
```

`BENCH` selects a family or glob and defaults to all families.
`bench-build` saves executables under `build/bench/<family>/` (override the
parent directory with `BENCH_DIR`). It skips fixture generation and measurement.
`bench` builds in temporary directories before measuring. Both targets use
Rust plus both BunnyHopper backends on macOS ARM64 and Linux AArch64/x86-64,
Rust plus native on Windows ARM64, and Rust plus the C backend elsewhere. `BENCH_BACKEND` overrides that choice. `BENCH_ARGS` passes options to
each selected family. Use one family for family-specific options such as
`--case` or `--elements`.

Run from the repository root after `make -C bootstrap -j4`. Each family has
its own fixtures, correctness checks and timing boundaries. The suite forwards
family-specific options; the original comparison script paths still work.

```sh
python3 tools/bench/suite.py algorithms
python3 tools/bench/suite.py algorithms --case held-karp --case n-queens --repeats 15 --json
python3 tools/bench/suite.py json --backend both
python3 tools/bench/suite.py regex --backend both
python3 tools/bench/suite.py kv --backend both
```

The direct algorithms runner defaults to Rust plus both BunnyHopper backends on
macOS ARM64 and Linux AArch64/x86-64. On Windows ARM64 all direct
runners default to Rust plus native BunnyHopper. On Unix the direct JSON, regex
and KV runners default to Rust plus BunnyHopper C. Their output label `bhop` denotes the C backend. Rust is built once
per invocation. The KV family requires local loopback sockets. Algorithm runs
need only Python 3.10+, rustc and bhopc. JSON, regex and KV also use Cargo.

### Allocation and timing boundaries

| Family | Outside timing | Inside timing |
|---|---|---|
| Algorithms | Sequence fixtures | Per-solve arrays, heap tables, initialization and cleanup |
| BFS | Maze, adjacency lists and trace solve | Fresh parent table, queue and path per solve, including cleanup |
| Digest | Input chunk | Hasher construction, updates, finalization and hex output; the hex string lives through printing |
| Graph | Build and validation | Whole process, including startup, allocation and teardown |
| JSON | Input loading, encode source and one warmup | Fresh decode result or encoded string and its destruction per iteration |
| Regex | Input, pattern, reusable cache and one complete search | Repeated searches, including per-search capture storage |
| KV | Server startup, database preload and request payloads | Same client timing connections, requests and replies against each server |

These boundaries match the work requested, not the underlying allocator calls.
For example, unescaped JSON strings can share the input in BunnyHopper while
Rust deserializes owned strings. For the nonempty regex capture fixture, both
sides reuse capture slots across matches within a search. The runner checks
Rust's `captures_read_at` result against `captures_iter` before timing. Use
`python3 tools/bench/suite.py regex --rust-captures iterator` to measure the
original per-match Rust iterator instead. Older regex results also included
first-search setup and are not directly comparable.

### External Rust comparisons

For [1BRC, serde-rs/json-benchmark and TechEmpower Axum](vs_rust/README.md),
run `tools/bench/vs_rust/run.sh`. This separate Docker benchmark fetches the
pinned Rust sources and fixtures on demand. It is not part of `make bench`.

### Optimization across implementation styles

`--style baseline` (the default), `--style functional` and `--style enterprise`
select the BunnyHopper program for **both** clean builds and measurements.
Reference programs, workload sizes, calibration and timing boundaries stay the
same. Use separate output paths for each style, including `BENCH_DIR` for
`bench-build`.

```sh
python3 tools/bench/check_styles.py
python3 tools/bench/suite.py algorithms --style functional --case matrix-chain
make bench BENCH=graph BENCH_BACKEND=native BENCH_ARGS='--style enterprise'
for style in baseline functional enterprise; do
    python3 tools/bench/report.py --style "$style" --json "build/$style.json"
done
```

Compare the BunnyHopper times (throughput for KV) per workload across reports,
not just the ratios to separately measured Rust runs. `check_styles.py` builds
all three programs at `--opt=3` and compares non-timing outputs directly,
including JSON wire bytes, maze traces and a pipelined RESP exchange. It uses
short batches, not performance samples.

Sources under `styles/<family>/` are separate **file** entry points. Functional
versions use folds, projections and callback streams, retaining local mutable
scratch buffers and library caches. Enterprise versions use request objects,
policies, adapters and services. This tests the caller as well as application
code, not alternative implementations of library primitives. Keep the shared
JSON model and in-place codec in sync with `json_codec/`. The KV styles share
a benchmark-only transport based on `pkg/kv/server.bhop` and implement the
client's command subset (FLUSHDB, SET, GET, INCR, MGET), not the full server.

### ARM64 Windows

From the repository root in PowerShell, with GNU Make, ARM64 LLVM and Rust on PATH:

```powershell
make -j4 compiler
cargo fetch --locked --manifest-path tools/bench/serde_json_bench/Cargo.toml
make bench
```

All families compare native BunnyHopper to ARM64 Rust. The JSON runner builds
its locked Rust dependencies offline. Use
`make bench BENCH_BACKEND=both` to include the C backend in every comparison.

### Maze BFS

`make bench BENCH=bfs` compares Rust and BunnyHopper on a breadth-first search
over a fixed 11×9 maze (`tools/bench/bfs/maze.txt`, 99 cells, 30-move shortest
path). Each sample times 250,000 full solves including parent-table allocation,
`Deque`/`VecDeque` traversal, and path reconstruction; startup, input parsing,
compilation and printing are excluded.

The runner verifies that every implementation produces an identical BFS visit
trace (98 cells checked) and total path length (`31 × solves`), alternates run
order across rounds, discards two warm-ups, and reports 12 samples. Use
`--repeats N`, `--warmups N`, `--solves N`, or `--json` to customize runs.

### Directed graph mutation

`make bench BENCH=graph` compares BunnyHopper with optimized C11 and Rust.
Add C++17, Swift, or Go individually. For example:

```sh
python3 tools/bench/suite.py graph --backend both --include cpp --include swift --include go
```

This repository-defined workload builds a directed ring of 49,152 vertices
with outgoing edges at offsets 1, 17, and 257. It deletes every third vertex
with its incident edges, traverses the survivors, inserts replacement vertices
with new payloads, and restores the missing edges. Traversals sum node payloads
and products of adjacent payloads. An independent Python formula checks both
snapshots on every run.

The C and Rust baselines use dense node slots and growable adjacency arrays.
The workload controls their indices. BunnyHopper exercises the public graph API
with generation and owner checks. The C++, Swift, and Go implementations use
standard dictionaries and sets. Results include those representation choices.
The ring measures sparse, bounded-degree vertex churn. The hub case connects
one source to 8,192 leaves, checks the graph, and removes the leaves in a
fixed permutation. This exercises asymmetric degrees at insertion and reverse
edge removal from a long adjacency list. The C and Rust reference versions
scan to find the reverse edge. BunnyHopper stores its position in each entry.
Select either with `--case ring` or `--case hub`. Both run by default.

The runner compiles first, warms each executable once, then times sequential
whole-process runs in shuffled order. Times include startup and teardown.
Use `--repeats N` to change the sample count. Set `CC` and `CXX` to
GCC- or Clang-compatible compiler executables as needed.

### Algorithm workloads

| Workload | Fixed input and checked result |
|---|---|
| LCS, Levenshtein, Smith–Waterman | Two 768-symbol sequences over a four-symbol alphabet. Check subsequence length, edit distance, and local alignment score (+3 match, −2 mismatch/gap). |
| 0/1 knapsack | 192 items, capacity 4,096. Check the maximum value with each item usable once. |
| Subset sum | 96 weights. Count all attainable totals from 0 through 8,192, including zero. |
| Floyd–Warshall | 96-vertex complete directed graph. Sum every shortest-path distance. |
| Matrix chain | 112 compatible matrices. Find the minimum scalar multiplication count. |
| Held–Karp TSP | 14-city asymmetric tour including the return to city zero. |
| Prime counting | Sieve through 250,000 inclusive. |
| N-queens | Count every solution on a 12×12 board, including symmetries. |

Each binary runs one complete solve per process. The internal clock covers
dispatch, algorithm-local initialization, and the computation. Sequence fixture
generation, process startup, output formatting, compilation and the Python
reference are outside the timer. Rust uses opt-level 3; both bhopc builds request
opt 3 and explicitly select the backend. BunnyHopper retains its normal checks.
After one validation run per cell, the runner shuffles cells on each round
(seed 1796) and reports medians over nine rounds. Every sample must return the
expected answer and a positive elapsed time. `--json` includes raw nanoseconds,
answers, compiler and source hashes, build commands, tool versions and seed.

The Python reference uses separate DP rows for alignments, a bitset for subset
sum, repeated Dijkstra for all-pairs distances and memoized recursions for chain
ordering and TSP. Prime and queens results use known counts. These fixtures
measure one size and data distribution per problem.

## Choose a tool

| Question | Tool | Start here |
|---|---|---|
| How long does JSON decoding or encoding take? | `json_bench.py` | [First run](#first-run-json) |
| How does the same JSON workload compare with Rust? | `json_compare.py` | [Rust comparison](#compare-with-rust-serde_json) |
| Did a JSON implementation change help? | `json_variants.py` | [A/B comparisons](#compare-implementation-variants) |
| Where does the JSON record workload spend time? | `profile_records.py` | [macOS profiling](#profile-json-records-on-macos) |
| How do tasks use additional worker threads? | Four scheduler benchmarks | [Tasks and parallel loops](#tasks-and-parallel-loops) |
| How much build time is spent producing macOS debug symbols? | `dsym_bench.py` | [dSYM measurement](#measure-macos-debug-symbol-generation) |

All commands below run from the **repository root**. Each Python tool accepts
`--help` for its complete option list.

## Before running

You need Python 3, a native C toolchain, and a built
[`bhopc` bootstrap compiler](../../bootstrap/README.md). Use a host supported by
that compiler and runtime; Linux and macOS have different affinity/profiling
facilities, described below. These are native tools, not browser/Wasm benchmarks.

```sh
make -C bootstrap -j2
```

Most tools accept `--compiler /absolute/path/to/bhopc`; the default is
`bootstrap/build/bhopc`. When comparing compiler checkouts, choose the standard
library and runtime deliberately too. The JSON and dSYM tools default those
sources to **this checkout**, not the selected compiler's checkout. To make that
choice explicit for any benchmark:

```sh
export BHOPC_STD="$PWD/lib/std"
export BHOPC_RUNTIME="$PWD/runtime"
```

Run comparisons **serially on an otherwise idle host**. Keep the compiler,
library, runtime, build options, input sizes, CPU selection and power conditions
fixed. Record their commits and local changes; a compiler hash alone does not
identify the library it compiled. Do not rebuild a selected executable during a
measurement. Keep output files outside `bootstrap/build`, which is disposable.

## First run: JSON

Start with a small correctness/protocol check:

```sh
python3 tools/bench/json_bench.py --elements 8 --repeats 1 --batch-ms 5
```

This is a **smoke run, not useful performance evidence**. For measurements, use
the normal input size and enough repetitions:

```sh
python3 tools/bench/json_bench.py
python3 tools/bench/json_bench.py --repeats 5 --batch-ms 500 --json > /tmp/json-results.json
```

The default inputs are deterministic JSON documents: lists of short integers,
escaped UTF-8 strings, long strings and nested records containing booleans.
`--elements` is the record
count (default 4,000); the number and string counts are 30 and 4 times that count.

Each document is decoded and encoded in two representations:

- **Typed:** a `List[T]`, where the element type is known to the program.
- **Dynamic:** `json.Value`, a tree that can represent any JSON value.

Four generated lists × two representations × two operations produce **16 cells**
per implementation. Before timing, every decoded representation must encode a
complete round trip matching Python's parsed values **and types**; `true` cannot
pass as `1`.

### Canada, CITM Catalog and Twitter (no Docker)

Use `--real-world` to replace the generated lists with three fixed documents.
The standalone runner needs no Rust toolchain. For the comparison, fetch the
locked Cargo dependencies once as described [below](#compare-with-rust-serde_json).

```sh
python3 tools/bench/json_bench.py --real-world
make bench BENCH=json BENCH_ARGS='--real-world'
# Offline alternative: point at an existing directory of the three original files.
make bench BENCH=json BENCH_ARGS='--fixture-dir /path/to/data'
# C backend: build with the bootstrap compiler, derive with build/bhopc.
make bench BENCH=json BENCH_BACKEND=c BENCH_ARGS='--real-world --compiler bootstrap/build/bhopc'
```

On first use, `--real-world` downloads `canada.json`, `citm_catalog.json` and
`twitter.json` from `serde-rs/json-benchmark` at
`17b13dd2d7a5e5fdd5594e847077932f955b5e2b` into `build/bench/json-data/`.
`--fixture-dir` implies `--real-world` and never downloads. Both paths verify
SHA-256 before using the original bytes. `--elements` does not resize them;
only the baseline style is supported. `bench-build` needs no fixtures.

Each implementation measures 12 cells: typed structs and dynamic trees, decode
and encode, for all three inputs. Decode checksums count `features`, `performances`
or `statuses`; encode checksums count output bytes. Typed validation allows absent
optional fields to serialize as null and checks coordinates and `completed_in`
at `f32` precision. The models are shared with `vs_rust/`, but timing follows the
local suite: median batches including allocation and destruction, not best-of-N
with a pre-reserved output buffer.

### Read the results

The table reports **median milliseconds per document**, not per batch or per
element; lower is better. `n` is the calibrated number of iterations in that
sample, not the input size. A length checksum checks that the timed loop did the
expected work. `--json` retains raw samples, ranges, input counts and hashes, and
the compiler-binary hash.

Compilation, fixture generation, file I/O, process startup and initial decoding
of the source used by an encode loop are outside the timer. Each subprocess
performs one untimed warmup. The timed loop includes allocation and destruction
of each result. A one-iteration probe chooses a batch targeting `--batch-ms`,
capped at 100,000 iterations; cells run in deterministically shuffled order on
each repeat. Inputs, executables and build caches use a system temporary directory
that is removed when the harness exits.

`--cpu N` optionally pins this tool and its children to an available Linux CPU.
It requires Linux's affinity API; omit it on macOS. This tool does not profile
allocations, force collection, or establish a universal speed claim. Re-run after
library/error-representation changes rather than projecting old prototype timings
onto a combined implementation.

## Compare with Rust `serde_json`

`json_compare.py` uses the same inputs and BunnyHopper program, adding an owned Rust
`serde_json` baseline. You also need Rust/Cargo and the locked dependencies.
The harness builds offline and locked; only the fetch below and uncached
`--real-world` inputs need network access.

```sh
cargo fetch --locked --manifest-path tools/bench/serde_json_bench/Cargo.toml
python3 tools/bench/json_compare.py --elements 8 --repeats 1 --batch-ms 5
# Once the smoke run works, collect measurement samples:
python3 tools/bench/json_compare.py --repeats 7 --batch-ms 500 --json > /tmp/json-comparison.json
```

The default BunnyHopper program is the `json_codec/` module. Its checked-in
record codecs are generated with:

```sh
build/bhopc derive tools/bench/json_codec/main.bhop
```

The typed array wrapper delegates to `encoding.encode_seq` and `decode_list`, preserving
a JSON array on the wire; collections no longer implicitly conform to codecs.
Decode/encode failures abort the benchmark rather than entering measurements
as successful operations.

The default BunnyHopper build is `--opt=3` (`--bhop-opt` selects 1/2/3 and `--cc`
selects its C backend). Cargo uses its standard release profile: optimization
level 3, 16 code-generation units, no LTO, and the system allocator. Dependencies
are locked to `serde_json 1.0.150` and `serde 1.0.228`. Inherited Rust flags and
Cargo profile overrides are cleared and recorded. Neither build requests native
CPU tuning. Do not supply custom Cargo target/profile configuration: the harness
does not normalize it.

Both implementations return values with owned handles, allocate fresh compact
string output for every encode, and include allocation and per-iteration
destruction. Inputs are validated strings: Rust uses `from_str` and `to_string`,
not borrowed Rust string fields or a reusable output buffer; its timed
inputs/results pass through `black_box`. Input reading and initial UTF-8
validation are outside the timers. Both timed parsers trust that UTF-8 invariant
and check JSON syntax, control characters and Unicode escapes.

BunnyHopper's plain `str` values may share the immutable source allocation, while
Rust's `String` fields copy their text. Escaped strings need separate decoded
storage on both sides. This is an idiomatic-language representation difference,
not identical allocation behavior: a small BunnyHopper result string can retain
the whole source document. BunnyHopper's JSON uses safe slicing, string-building,
sequence and checked consuming conversion APIs. String encoding replaces ASCII
escapes and copies unchanged UTF-8 runs at character boundaries. StringBuilder
finish adopts its buffer without revalidating the text.
These measurements cover `str`-to-value decoding; byte-to-text ingestion cost
is not included and must be measured separately for both implementations.
Earlier `from_slice` results are not directly comparable to this interface.

Typed numbers use `json.decode_ints` and `json.encode_ints`.

The `long-strings` fixture contains 256 unescaped mixed ASCII and Unicode
strings of about 5 KiB each at the default size. It exercises both typed and
dynamic codecs and measures how quickly each encoder scans unescaped text.

All **32 cells** pass complete type/value round-trip checks and timed-loop
checksums. Each cell is independently calibrated; repeats run serially in seeded
shuffled order. Output reports median time per document and decimal MB/s. JSON
output also records raw batches, bounds, order, input/source/binary hashes,
toolchains, checkout state, and host/power/thermal metadata.

These are matched **valid-data workloads**, not identical JSON contracts:

- BunnyHopper retains runtime checks and error traces at this optimization level;
  Rust release builds have their usual check settings.
- The fixtures' canonical short integers use BunnyHopper's `Int` fast path. They do
  not exercise its preservation of exact noncanonical numeric spellings.
- BunnyHopper rejects duplicate object names; default `serde_json::Value` accepts
  them, keeping the last value.
- `serde_json::Value` uses a sorted `BTreeMap`. BunnyHopper uses a compact list
  for finished small objects. During decoding, the keyed hash index starts
  inline and moves to the heap at 12 members. Larger objects can fall back
  to a B+ tree. Checks compare semantic values independently of member order.
- Fixtures are shallow and use normal depth limits. They contain no floats,
  malformed inputs, streaming I/O, memory profiling, or real-world corpus.

For a current core-redesign Linux baseline, see the
[2026-11-13 comparison and raw results](results/json-linux-core-redesign-20261113.md).
The [typed-path perf profile](results/json-linux-typed-profile-20261113.md)
provides CPU hotspots, source/assembly analysis and capture commands.
The [optimization iteration](results/json-linux-optimization-20261113.md) records
retained changes, matched-build gains, ordering/build-mode controls and validation.
The [post-optimization profile](results/json-linux-optimized-profile-20261113.md)
identifies the remaining typed and dynamic costs in the retained cached build.
The [second optimization wave](results/json-linux-optimization-wave2-20261113.md)
records decimal specialization, byte-run copies, tree cleanup and rejected variants.
The [dynamic-path investigation](results/json-linux-dynamic-profile-20261113.md)
profiles record encoding and number decoding, distinguishing private tuning from
the unique-map encoding contract that would require a design decision.
The [third optimization wave](results/json-linux-optimization-wave3-20261113.md)
implements the approved whole-tree Encoder operation and tree cleanup, with
matched-build gains, custom-format migration, validation and typed-path tradeoffs.
The [PR review update](results/json-linux-review-20261113.md) records the rebase,
boolean tree hook, fresh whole-PR timings, independent test review and a
baseline-reproduced conformance failure. Raw evidence lives on the separate
`json-codec-optimization-evidence` branch; reports pin its commits.

macOS runs do not force CPU affinity or control background activity. Normal
allocator caching remains enabled. See [the local M2 Pro report and raw
results](results/json-macos-m2-pro.md) for an example of a qualified measurement,
not a prediction for another machine or revision.

## Compare implementation variants

Save separate executables **before** and **after** a change; never rebuild the
saved baseline in place. `json_variants.py` runs already-built
`json_codec/` executables serially in shuffled order, checking complete values,
types and timed-loop checksums:

```sh
python3 tools/bench/json_variants.py \
  --variant before=/tmp/json-before/bhop-json-bench \
  --variant after=/tmp/json-after/bhop-json-bench \
  --cases numbers strings long-strings records --repeats 7 --batch-ms 500 --output /tmp/json-ab.json
```

For normal opt3 builds with retained executables on macOS, the preparation command
in the next section also saves a dSYM. `--record-order schema` is the default;
`reverse`, `escaped`, and `escaped-last` preserve decoded values while reversing
object member order or escaping the first/last character of field names. These
exercise lookup fallback paths. See [the record optimization
report](results/json-record-optimizations.md) for the controls and caveats.

## Profile JSON records on macOS

Profiling explains where a workload spends time; profiler timings are not
uninstrumented benchmark timings. This tool requires macOS's `/usr/bin/sample`
and a working debug-symbol toolchain. Prepare a normal cached opt3 build and its
adjacent dSYM, then sample one representation/operation at a time:

```sh
python3 tools/bench/profile_records.py --work /tmp/json-profile --prepare
python3 tools/bench/profile_records.py --work /tmp/json-profile --cell typed decode
```

Use `typed` or `dynamic` and `encode` or `decode` for `--cell`. `--repeat N` names
another artifact set. The working directory retains the executable, fixture,
manifest, samples and timing/checksum records. Preparation uses this checkout's
compiler/library/runtime. Do not substitute `--emit-c`: it selects a different
compilation route. The [record-path investigation](results/json-record-profile.md)
explains the sampled window, raw archive and per-symbol counts.

## Tasks and parallel loops

BunnyHopper's runtime schedules lightweight **tasks** on a pool of operating-system
**worker threads**. These tools compare workloads across worker counts by setting
`BHOP_WORKERS` for each run. They build once with `--opt=2` in a temporary
directory, then print best-of-repeat timings, not the JSON tools' medians.

```sh
python3 tools/bench/spawn_bench.py --workers 1,4
python3 tools/bench/balance_bench.py --workers 1,4
```

| Tool | Workload and output |
|---|---|
| `spawn_bench.py` | Empty tasks: spawn/join one at a time (`join`), batches of 100 (`batch`), or a scope per task (`scoped`). Prints ns/task from `main` / from a spawned task. `--count` sets task count. |
| `balance_bench.py` | Uneven independent tasks (`flat`), a four-way task tree (`tree`), very small tree leaves (`fine`), and one task per worker (`even`). Prints ms, speedup and share of ideal scaling; use a first worker count of 1 for a one-worker baseline. `--flat`, `--depth`, `--unit`, and `--rounds` set the workload. |

The scheduler tools default to workers `1,4,16` and accept `--repeats` and
`--compiler`. Choose counts appropriate for the host. Some workloads create many
tasks and reserve large amounts of virtual address space; start with defaults,
not arbitrarily increased fan-out/depth. These harnesses do not impose per-run
timeouts or memory caps.

`taskset`; a `taskset -c ...` prefix can pin the other tools too. Choose CPUs
actually available to you, preferably the same core type on a hybrid processor.
There is no equivalent pinning here on macOS. A speedup above the worker count is
not automatically an improvement in scheduling: stack-cache/mapping costs and
cache effects can change the one-worker baseline, especially for `fine`.

For runtime design context, see [the runtime README](../../runtime/README.md) and
[the scheduler plan](../../docs/scheduler-plan.md). A benchmark exercises a
particular workload, not every task synchronization or cancellation path.

## Measure macOS debug-symbol generation

A **dSYM** holds debug symbols for a macOS executable. `dsym_bench.py` measures the
`xcrun dsymutil` phase separately from the full build. It requires macOS, `xcrun`
and `dsymutil`; keep the compiler binary fixed for the whole run.

```sh
python3 tools/bench/dsym_bench.py --repeats 3
python3 tools/bench/dsym_bench.py --repeats 5 --opt 1 2 3 debug --json > /tmp/dsym-results.json
```

Two driver fixtures run in three modes: `levels.bhop` has no C imports;
`symbols.bhop` imports C through `std/os`. `scratch` uses no cache, `cold-cache`
starts with an empty cache for every sample, and `warm-cache` primes it outside
timing. A warm cache avoids `dsymutil` only when the compiler can reuse the final
executable; C imports can still force rebuilding. All outputs/caches are temporary.

Each cell alternates ordinary builds with builds using a forwarding `xcrun`
wrapper. The wrapper measures actual `dsymutil` subprocess wall time, including
xcrun dispatch/process startup but excluding the wrapper's own startup. The
instrumented full-build time includes that startup; the ordinary build is an
uninstrumented control. JSON includes compiler hash, checkout state, tool version,
paths, medians and raw samples; record external library/runtime revisions too.

The reported percentage is **median phase time / median instrumented build
time**. It is a phase share, not a paired speedup or evidence that symbol
generation should be removed. File/OS caches are not flushed, fixture order is
fixed, and the fixtures are small. Do not estimate wrapper overhead by subtracting
ordinary and instrumented medians, or generalize a local result to larger builds.

## Native codegen steering

After `make compiler`, run these from the repository root:

```sh
python3 tools/bench/codegen_compare.py --repeats 31
python3 tools/bench/steering_compare.py --repeats 21
```

The first command compares individual `@optimize` preferences against the
unannotated algorithms suite and checks that answers agree. The second runs
three threshold kernels with roughly 0.1% and 50% excursions. It compares
the default, `prefer_branches`, `prefer_selects` and `hint.unlikely` using
the same samples within each trial, checking every answer against Python.
Both randomize execution order and exclude warmups. The second reports the
median of paired speedups, not the ratio of the two median times. Use the
branch/select counts to tell whether a preference changed the generated code.

### Native codegen controls

Run `python3 tools/bench/controls_compare.py --compiler build/bhopc` to
compare static code size, SIMD operations and calls at `--opt=3`. Each build
checks 48 combinations of first sample and stride against a closed-form
count, plus constant and runtime calibration modes. The mask uses an inline
literal limit. Compare against `no_unroll` before attributing changes to a
factor. These are code-shape checks, not throughput measurements.
