# Agent guide

This repository holds the specification of BunnyHopper, a C-like systems language,
and its C11 bootstrap compiler, runtime, standard library and tests.

## Isolated worktrees

Keep new Git worktrees in `.worktrees/` under the primary checkout, not in
`/tmp` or alongside the repository. This directory is ignored by Git. Each
worktree has its own branch and writable build directory; do not modify another
agent's checkout or move its existing worktree.

The following creates a task branch from the current committed `HEAD`. Choose
an explicit base commit instead when the task requires one; uncommitted changes
are not included. The common Git directory locates the primary checkout even
when these commands are run from a linked worktree.

```sh
repo=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
base=$(git rev-parse HEAD)
branch=task-name
worktree="$repo/.worktrees/$branch"
mkdir -p "$repo/.worktrees"
git -C "$repo" worktree add -b "$branch" "$worktree" "$base"
cd "$worktree"
```

For an existing branch, use
`git -C "$repo" worktree add "$worktree" "$branch"` instead. When finished,
leave the worktree and use `git -C "$repo" worktree remove "$worktree"` only for
your own clean worktree; do not force removal of someone else's work.

## Writing BunnyHopper code

Language models have not been trained on BunnyHopper. Do not guess its syntax from
C, Rust, Go or Zig. Before you write or review any `.bhop` code, read
[`CHEATSHEET.md`](CHEATSHEET.md), the main constructs by example and the
common mistakes. It is not loaded automatically.

When the cheatsheet does not answer a question, use these sources, in order:

1. [`spec/A-grammar.md`](spec/A-grammar.md) is the complete, normative EBNF
   grammar. Its sections A.7 and A.8 list the forms that parse but are
   rejected, and the rules for ambiguous cases.
2. [`spec/`](spec/README.md) is the specification. The chapters are
   normative, and the spec wins over the cheatsheet.
3. [`docs/std.md`](docs/std.md) describes the standard library API.

## Working from the repository root

Run these commands from the root of your task worktree. `make help` lists
the targets. Targets that need the compiler build it first.

| Command | When to use it |
|---|---|
| `make -j4` or `make compiler` | Build verified Stage-3 self-hosted `build/bhopc` (bit-exact Stage 2 == Stage 3). |
| `make -j4 bootstrap` | Build the Stage-0 C11 seed compiler (`bootstrap/build/bhopc`) and runtime archive. |
| `make test` | Check compiler driver behavior and incremental builds. |
| `make conformance` | Check language and library behavior against the specification. |
| `make lean` | Build the Lean proofs and differential oracle with the pinned toolchain. |
| `make bench-build BENCH=algorithms` | Build the algorithm comparison binaries into `build/bench/algorithms/`. |
| `make bench BENCH=algorithms` | Build and run the algorithm comparisons. |

### Iterating on `pkg/compiler` with a utility compiler

Running the full Stage-1/2/3 pipeline on every edit is unnecessary during
active `pkg/compiler` development. Build the Stage-3 compiler once (or use a
recent pre-built nightly binary once releases are available) and keep it as a
utility compiler to rebuild `pkg/compiler` in a single pass per iteration:

```sh
make -j4 compiler
cp build/bhopc build/bhopc-util

# Per-iteration rebuild of pkg/compiler (~25s instead of full 3-stage):
./build/bhopc-util build --opt=3 --emit-obj build/dev.o pkg/compiler/cmd/bhopc-ng
cc -o build/bhopc-dev build/dev.o bootstrap/build/obj/embedded_bundle.o \
   bootstrap/build/obj/version.o bootstrap/build/runtime/libbhop_rt.a -lm -pthread
```

Run the full 3-stage bit-exact verification (`make -j4 compiler`) once before
opening a PR.

Start with a relevant case or group. Quote globs so the test runner receives
the pattern. The runner matches case names, test basenames, or paths relative
to the repository root. Use the suite-specific target to select individual
driver or incremental-build cases.

```sh
make test-driver PATTERN='opt-*'
make test-build PATTERN='cache-noop-rebuild'
make conformance PATTERN='parallel-*.bhop' JOBS=4 TEST_ARGS='--verbose'
```

`JOBS` controls concurrency in the conformance and incremental-build suites.
`make -jN` controls compiler build concurrency.

For benchmark work, select `algorithms`, `graph`, `json`, `regex`, or `kv` with `BENCH`.
`BENCH` also accepts a glob and defaults to all families. Pass
family-specific options through `BENCH_ARGS` with one family selected.

```sh
make bench BENCH=algorithms BENCH_ARGS='--case levenshtein --repeats 5'
make bench BENCH=json BENCH_BACKEND=c
```

`BENCH_BACKEND` accepts `c`, `native`, or `both`. The Make targets default
to both on macOS ARM64 and Linux AArch64/x86-64, native on Windows ARM64, and C elsewhere. `BENCH_DIR` overrides the output
directory for `bench-build`. See the [benchmark guide](tools/bench/README.md)
for dependencies and measurement guidance, and the [bootstrap
guide](bootstrap/README.md) for compiler options.

## Compiler changes

The bootstrap compiler follows the milestones in
[`docs/bootstrap-plan.md`](docs/bootstrap-plan.md). Tests come before the code:
conformance tests are written from the spec, following
[`docs/test-contract.md`](docs/test-contract.md), which fixes the compiler's
command line, its diagnostic and panic output, and the test file format.
Diagnostic slugs are registered in [`docs/diagnostics.md`](docs/diagnostics.md).
Never change a test to match what a compiler does. A test changes only when it
contradicts the spec.

## Checking changes

```
python3 tools/grammar/check.py
```

This checks that the grammar is LALR(1) with no conflicts. It also parses every
```` ```c ```` example in `spec/`, `docs/` and `CHEATSHEET.md`, and rejects
reserved words used as names. It must pass after any change to the grammar,
the examples or the cheatsheet. A change to the syntax must keep the grammar
conflict-free.

Run `python3 tools/formal/trace.py` after editing `formal/core-t.md` or a
spec section it cites. It checks the file's spec citations and quotes.

When the language changes in a way that affects everyday code, update the
cheatsheet in the same commit. The cheatsheet is a lookup card for writing
ordinary code: the main constructs by example, short rules and common
mistakes. Corner cases, rarely used features and the standard library's
details belong in the spec and docs/std.md only. Keep it under 3,000
words; to add, cut something.
