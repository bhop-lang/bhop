# Scaling tests

These tests ask: **when a program gets twice as large, do its compilation time
and memory use grow by roughly twice as much, rather than four times as much?**
A few tests ask the same question about the compiled program's runtime behavior.
They enforce the project's [compile-cost rule
C5](../../docs/rationale.md#compile-speed-at-the-scale-of-1b-lines), not a particular
number of milliseconds on one machine.

The inputs are generated BunnyHopper programs. A **generator** is a Python module
that produces a program for a size `n`: for example, `n` match arms, functions,
modules, or nested types. Each generator's docstring defines its size and the
cost it targets. The runner normally measures sizes `n`, `2n`, and `4n`.

For optional timings of fixed JSON or scheduler workloads, rather than growth
checks with pass/fail bounds, see [the developer benchmarks](../../tools/bench/README.md).
The authoritative scaling rules are in [the test contract, section
6](../../docs/test-contract.md#6-scaling-tests); the [compile-cost
study](../../docs/compile-cost-study.md) explains the program shapes.

## Before running

Run the commands below from the **repository root**. You need Python 3 and a
built [bootstrap compiler](../../bootstrap/README.md). Tests that build programs
also need its native C toolchain; runtime tests execute those native programs.

The runner uses Unix process/resource APIs (`wait4`, process groups,
`RLIMIT_AS`, and `fork` for parallel runs). **Use Linux for authoritative memory
measurements.** The current runner assumes Linux's kilobyte units for peak RSS;
macOS reports bytes, so its displayed MB and effective memory noise floor are
incorrect. The address-space cap is also not a portable resident-memory limit.
This runner is not supported on Windows.

```sh
make -C bootstrap -j2
# A bounded first check: one generator, small default sizes, no native builds.
python3 tests/scale/run.py --only match_int_arms --no-build
```

This verifies that the runner and compiler work together; one generator does not
establish overall scaling. The full suite can consume substantial CPU, memory
and temporary disk space. Select the feature you are working on first, and run
the full suite only when needed:

```sh
python3 tests/scale/run.py --only cleanup_question,match_state_table
python3 tests/scale/run.py                    # all generators, default sizes
```

Do not treat a failure as an invitation to remove the limits or increase them
until the test passes.

## Read the results

Each line names a generator and step (`check`, `build`, `rebuild`, or `run`), then
shows the verdict, user CPU seconds and peak resident memory at each size, and
the adjacent-size ratios for time (`t`) and memory (`m`). The text after `--`
explains failures or lists rebuild-log event counts.

- **`ok`:** the measured steps met their bounds at these sizes.
- **`FAIL`:** growth exceeded a bound, the compiler rejected a program, a process
  failed/crashed, or it hit the timeout/resource limit. Read the reason; these are
  different failures, not all evidence of a nonlinear algorithm.
- **`SKIP`:** the compiler lacks a feature, or `--no-build` excluded the step.
  Skipping is not a pass.

The final line counts generators, not individual steps. Exit status is 1 if any
generator failed, 0 otherwise; a missing compiler is a setup error (status 2).
The suite is a regression detector, **not a promise that every generator passes
the current compiler**. Preserve failing inputs when investigating rather than
changing their shapes to make the implementation look faster.

### Ordinary compile checks

Ordinary generators always run `bhopc check`. Those with `BUILD = True` also run
`bhopc build` to expose generated-code costs, including C compilation. Each
measurement is the **median of three runs**. Adjacent doubling ratios for both
time and memory must be at most **2.3**: linear work doubles, `n log n` grows a
little more, and quadratic work quadruples.

Times below **0.05 user seconds** and peak memory below **32 MB** count as those
floors when computing ratios. This keeps tiny measurements from failing through
noise. The values displayed are the measurements themselves, not floored values.
User CPU time is not elapsed wall time. Peak memory is the largest single
process's resident set in the waited-for process tree, not their sum.

A compiler exiting 2 with “not implemented” skips a feature only if it does so at
the initial size **and at `n = 2`**. If the small case works but a larger case
gives up, that is a failure. Build-cache generators similarly probe missing
`--cache`/`--build-log` support. These are the runner's only missing-feature
exceptions; there is no general expected-failure annotation.

## Control cost and keep an input

```sh
# Select one generator; retain its generated source and build artifacts.
# Use a new/disposable directory: matching generator subdirectories are replaced.
python3 tests/scale/run.py --only cleanup_question --keep /tmp/bhop-scale-investigation
# Larger, nightly-sized inputs: run deliberately, not as a first check.
python3 tests/scale/run.py --only match_int_arms --large
```

| Option | Meaning |
|---|---|
| `--compiler PATH` | Select a built compiler; default `bootstrap/build/bhopc`. |
| `--only NAME[,NAME]` | Select generator names without `.py`; repeatable. |
| `--large` | Use each generator's larger starting size. |
| `--n N`, `--steps K` | Override the starting size and number of doublings (default 3 sizes). One size cannot test growth. |
| `--no-build` | Keep ordinary `check` steps; skip native builds/runs and all build-cache generators. |
| `--timeout S` | Wall-clock deadline for each compile or program execution; default 60 seconds. Not a whole-suite deadline. |
| `--mem-limit MB` | Per-process **address-space** limit, inherited by children; default 4096 MiB. `0` removes this cap. |
| `--time-floor S`, `--mem-floor MB` | Noise floors for growth checks; defaults 0.05 seconds and 32 MB. Record changes when reporting results. |
| `--jobs N` | Run N generators concurrently (default 1); failures are retried alone, and that retry decides the result. |
| `--keep DIR` | Retain generated sources/artifacts beneath a disposable directory instead of removing the temporary work directory. |

The runner defaults `BHOPC_JOBS` to 1 so each native build has one C compilation at
a time; an existing environment setting takes precedence. Even user-time
measurements can change under load. Parallel jobs multiply resource use and can
add noise; keep comparisons on the same host and investigate failures alone.

**Size overrides need care.** `n` has different units in different generators;
`--n` applies the same number to every selected generator. `--steps` can push
inputs beyond language or generator limits. In particular, `json_late_tag`
rejects sizes above 4,095 nodes to stay within JSON's 4,096-object depth cap.
Use a generator's own sizes unless you have checked its constraints.

## Build-cache scaling

A generator defining `edit(n)` creates a multi-module program and an edit to one
function body. Instead of the ordinary steps, the runner measures:

1. **`build`:** build with an empty cache. Time and peak memory may grow by at
   most **2.3** per doubling.
2. **`rebuild`:** copy the populated cache, apply the edit, and build again.
   Time and memory normally grow by at most **1.2**, and the counts of each
   build-log event must stay the same across sizes (`x-` extension events are
   ignored). No `check` event means the edit was missed and fails the test.

Both use the **minimum of three runs**, not the median, with a rebuild time floor
of **0.25 seconds** (or a higher `--time-floor`). They run in their own directories
using `bhopc build prog -o prog.exe --cache=cache --build-log=build.log`.
Caches/programs are removed before the next size unless retained with `--keep`.
The growth ratio printed in a rebuild line uses the ordinary time floor; the
rebuild verdict applies the larger rebuild floor.

| Generator | `n` counts | Body edited |
|---|---|---|
| `rebuild_wide` | Three-file leaf modules imported by main | Private function in `leaf0` |
| `rebuild_deep` | Two-file modules in an import chain | Private function in bottom module `m0` |
| `rebuild_private_body` | Two-file modules importing `core` | `core`'s private helper |
| `rebuild_generic_body` | Modules using `core.twice` with `i64` and `f64` | Public generic `twice`; two instances redone |
| `rebuild_generic_chain` | Chained generic modules, instantiated three times | Bottom generic; its three instances redone, none above |
| `rebuild_generic_dag` | Layers of four generics sharing dependencies, instantiated twice | Bottom `leaf`; its two instances redone, not every call path |
| `rebuild_generic_fanout` | Modules each using `core.pick` with a distinct struct | `pick`; n instances necessarily redone |

Some edits inherently affect work proportional to `n`. Such generators declare
`REBUILD_PER_N`, for example `{"codegen": 1}`. The runner subtracts that many events
per unit of `n` before comparing event counts, and allows **2.3** growth rather
than 1.2. These tests check how rebuild cost grows; [build
tests](../build/) decide exactly which compilation units an edit is allowed to
redo.

## Runtime scaling

A generator with `RUN = True` gets ordinary check/build measurements, then its
compiled program is run with no arguments three times. It must exit 0. Median
user time and peak memory may grow by at most **2.3** per doubling, using the
ordinary floors and per-execution timeout.

If the generator also defines `baseline(n)`, the runner builds/runs a program
that does the same work without the feature being tested. At each size the
feature's time must be at most **2.0** times the baseline's (both floored). It
then does **not** check time or memory growth; the baseline accounts for the
machine's cache effects. Build and runtime costs are separate measurements.

Task workloads can reserve far more virtual address space for stacks than they
touch in physical memory. Generators with `RESERVES_ADDRESS_SPACE = True` run
their **programs** without the address-space cap automatically; compilation still
uses the cap. You do not need to pass `--mem-limit 0` for them.
Removing an address-space cap is not protection against exhausting host RAM.

`codec_fixed_array` is a **compile-only**
test: its empty JSON array would fail decoding for its nonempty target type if
executed. `BUILD = True` alone does not mean “run the program.”

## Find a generator

The index below lists individual inputs and the compiler feature or runtime
cost they exercise. Names are Python filenames in this directory. Read the
module docstring for the exact shape, spec section and size units before using
an override. “Built” means native code generation is measured, not necessarily
execution; runtime generators are marked in the table.

<details>
<summary>Generator reference: features and size units</summary>

| Generator | Study row (section 2) | `n` counts |
|---|---|---|
| `borrow_long`, `borrow_loops`, `borrow_wide`, `borrow_branchy` | Borrow checking | borrows in one function |
| `borrow_many` | Borrow checking | functions of ten borrows |
| `cleanup_question` | Drops, `defer`, `errdefer` at exits | `let v = try f();` with plain locals |
| `cleanup_defer` | same | rounds of `try`, `defer`, `errdefer` |
| `cleanup_owned` | same | owned `List` locals, each followed by a `try` |
| `nested_scope_moves` | same | nesting depth of scopes, each owning a `List` moved on one branch |
| `generic_expected` | Expected types, generic inference | generic calls with an expected type |
| `generic_instances` | Monomorphization | struct types, each instantiating generics |
| `conformance_nested` | Conformance, kinds, sendability | nesting depth of a generic type |
| `iface_diamond` | Conformance, kinds, sendability; method lookup, `dyn` | depth of a diamond of interface includes, upcast through every level |
| `recursive_types` | same | recursive generic types like `Tree[T]` |
| `alias_tuple_eq` | Structural `==`, derived methods | depth of aliased tuples |
| `array_eq` | same | array length |
| `match_state_table` | Match exhaustiveness | states in a `(State, State)` table |
| `match_int_arms` | same | integer arms |
| `const_expr` | Exact constants | constant declarations |
| `refined_const` | `where` on constants | constants of a type with a constant predicate |
| `refined_const_pure` | same | constants of a type whose predicate calls `pure` |
| `refined_as` | `where` checks at `as` | conversions |
| `explicit_error_boundaries` | explicit error wrapping | ordinary variants of one enum, each constructed by name with `catch` and `fail` |
| `ensures_returns` | `requires`, `ensures` in debug | returns under eight `ensures` |
| `lanewise` | Lane-wise operations | statements on `vec[f32, 64]` |
| `format_nested` | Format-string checking | nesting depth of a formatted struct |
| `infer_later_use` | Literal typing, later-use inference | bindings typed by a later use |
| `containers` | Std containers | element types in `List` and `Map` |
| `map_many_keys` | Std containers (run time) | keys inserted, found, removed and inserted again in a `Map` and a `Set` |
| `module_files` | Module = directory | files in one module |
| `imports` | Interface extraction | imported modules |
| `c_header` | C header import | functions in one header |
| `kernel_closures` | Kernel closure specialization | kernel functions in 8-deep chains |
| `kernel_call_dag` | Kernel subset | kernel functions in a layered call DAG, 16 per layer |
| `scope_spawn` | `scope`, `spawn` | spawns |
| `scope_wide_borrows` | `scope`, `spawn` | spawns in one scope, each borrow live to its end |
| `select_exits` | `select`, timers; Drops at exits | selects, each an exit that drops the live `List`s |
| `scope_exits` | `scope`, `spawn`; Drops at exits | `try` exits from one `scope` block with borrowing tasks, each cancelling and waiting for them and dropping the live `List`s |
| `ref_types` | Mark omission, cycle tracking | types linked by `ref` and `Weak` |
| `ref_last_use` | Drops, `defer`, `errdefer` at exits | `ref` locals moved at their last use, each followed by a `try` |
| `borrow_managed` | Borrow checking; mark omission | borrows into a `ref` object, live across calls |
| `send_shared_dag` | Conformance, kinds, sendability | types each reaching the previous one three times, through `List` and `shared` |
| `shared_deep` | same | types in a `ref` chain, frozen and read through `shared` down the whole chain |
| `reach_exp` | Mark omission, cycle tracking | types in a chain, each with three `ref`s to the next, beside a borrow into an unrelated object |
| `reach_calls` | same | functions, each passing a borrow into a chain's type beside a `ref` to the rest of the chain |
| `held_build` | Borrow checking; mark omission | borrows into a `ref` object held to the end, each followed by a branch (built) |
| `keep_build` | same | borrows through a `ref` loaded from a field, held to the end (built) |
| `match_bind` | Match exhaustiveness; mark omission | `match` statements binding into a `ref` object's payload across a call (built) |
| `closures_many` | Drops, `defer`, `errdefer` at exits | `ref fn` literals, each capturing a `ref` and a `str` |
| `view_parts_chain` | Borrow checking | depth of nested view structs, each level returning a `&u64` into its argument |
| `view_dag` | Borrow checking | view struct types in a DAG, each holding the one below inline, in a zero-length array and in a slice, used as a `mut` parameter, a result and a function value's argument |
| `operator_chain` | Lexing, parsing | terms of one `+` chain and one `&&` chain |
| `closure_capture_stores` | Borrow checking | captures of one `fn` literal that reads captured slices and stores plain and `str` values into captures |
| `once_many` | `pure` checking | `once let`s, each computed from the previous one, read by a `pure fn` |
| `derived_slice_chain` | Borrow checking | slices in a chain, each sliced from the one before |
| `closure_capture_chain` | Borrow checking | `fn` literals in a chain, each calling the one before |
| `closure_call_slice_chain` | Borrow checking | slices in a chain, each the result of a call through a literal slicing the one before |
| `dyn_conversion_wide` | Conformance, kinds, sendability; method lookup, `dyn` | methods of one interface, and functions each converting a struct to `dyn I` and calling one of them |
| `dyn_conversion_generic` | same | as `dyn_conversion_wide`, for one instance of a generic struct |
| `field_access` | Name resolution; borrow checking | fields of a plain struct updated by one method and by one method each, of a view struct of view structs held by value, each advanced, and of a view struct of slices each advanced |
| `read_only_deep_path` | Borrow checking | depth of one field path through view structs of `&` fields, read through a read-only `self`, and a chain of `let`s each reading the next field |
| `deep_path_overlap` | Borrow checking | depth of a chain of `let`s through view structs of `&` fields, each read checked against a live `&mut` of a sibling place |
| `deep_path_prefix_loans` | Borrow checking | depth of a chain of `let`s through view structs of `&` fields where every prefix is borrowed |
| `deep_ref_path` | Borrow checking | depth of a path through structs holding a `ref` to the next, read in one expression and sliced at every step of a chain of `let`s |
| `chain_optional` | Borrow checking | links of one `?.` chain through `?ref` fields, read by value, called with an argument and used as a `mut` receiver (built) |
| `chain_unwrap` | Borrow checking | `!` unwraps in one path through `?ref` fields, read by value, called with an argument and used as a `mut` receiver (built) |
| `chain_mixed` | Borrow checking | steps of one postfix expression through `?ref` fields mixing `?.` links, `!` unwraps and indexes of optional `List`s, read by value, called and used as a `mut` receiver (built) |
| `chain_borrow_live` | Borrow checking | links of one read-only `?.` chain through `?ref` fields, with a borrow of a slice parameter live across the whole chain (check only) |
| `chain_read_runtime` | Borrow checking; mark omission (run time) | links of a read-only `?.` chain and a `!` path through `?ref` fields, read in a loop; compared with a baseline of plain `ref` fields |
| `chain_same_object` | same | links of a `?.` chain and a `!` path whose links all reach one object, used as a call's receiver with an argument that can reach it, in a loop |
| `error_union_big_error` | Error unions, success path (spec 9.1, run time) | successful calls of a function returning `u32 ! BigError`, a large error that is not plain, each unwrapped by `try`; compared with a baseline whose error is one `str` |
| `mutable_value_forms` | Borrow checking | `mut self` calls through one `dyn mut I` parameter; view struct fields held by value, each advanced and each read and stored back; slices of one parameter pushed into a `mut List[[]u8]` |
| `borrow_holder_repeated` | Borrow checking | stores of repeated/new borrows into one holder, across five functions |
| `closure_literals_many` | Borrowed closures | steps forming two literals in one function (built) |
| `closure_literals_nested` | Borrowed closures | depth of nested function literals (built) |
| `closure_loop_formed` | Borrowed closures | loops forming literals with local and mutable captures (built) |
| `consuming_loops` | Consuming loops | nested loop pairs moving an element from a partially moved value (built) |
| `infer_tuple_doubling` | Type inference | depth of inferred tuples sharing their predecessor twice |
| `codec_many_types` | Structural codecs | independent record types used in lists and tuples (check only) |
| `codec_wide_record` | Structural codecs | fields of a derived record (check only) |
| `codec_fixed_array` | Structural codecs | fixed-array length (built, not run) |
| `json_late_tag` | JSON decoding (runtime) | recursive tagged nodes whose discriminator is the last member |

</details>

Not covered here: exact rebuild invalidation sets (covered by build tests),
`verify` (spec 14.6), and target capabilities (12.3), for which there is no
compiler support to measure yet.

## Write a generator

A generator module needs:

- A docstring naming the feature/spec section, relevant study row, and what `n`
  counts.
- `SIZES = (small, large)`: starting sizes for default and nightly runs. The
  runner doubles the chosen starting size; it does not consume a list of sizes.
- `generate(n)`: a string containing one `.bhop` file, or a dictionary of relative
  paths to texts for a directory program containing `main.bhop` (and any modules
  or C headers).
- `BUILD = True` if generated-code cost matters; `RUN = True` if runtime cost
  matters, optionally with `baseline(n)` for a constant-factor test.
- `edit(n)` for a build-cache generator, returning replacement files as a path/text
  dictionary; `REBUILD_PER_N` only when the edit inherently scales with `n`.
- A `__main__` block so `python3 tests/scale/<name>.py N` prints a single-file
  program, or writes the directory program according to that generator's CLI.

Keep the program valid by the specification, not tuned to one compiler's fast
path. Check a small generated input with `bhopc check` before adding it. Language
limit and one-past-limit tests belong in conformance, not in scaling.

Choose sizes that expose the cost **above the noise floors** while keeping the
suite affordable. The study's guidelines are about 16k statements at default
`4n`, and 256k at nightly `4n`, or the largest legal input. These are sizing
guidelines, not measurements of how long the current suite takes.

Some generators scale nesting depth because an unshared traversal can be
exponential even when the source is linear: nested generic conformance, tuple
aliases, formatting, reachability, and shared call/type graphs. Keep type depths,
constant sizes, object sizes and parser limits within the specification.
Postfix field/index paths and other postfix steps have different nesting limits;
`nested_scope_moves` also bounds block depth. A `List` can keep a nested value's
size linear instead of duplicating it into an exponentially large object. Check
all doubled sizes, including overrides, rather than assuming every depth is a
safe length.
