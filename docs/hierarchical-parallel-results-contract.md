# Private-result parallel algorithms

This checkpoint removes writable parallel output paths from the safe application
language. It follows the controller-authority checkpoint, not a compatibility API.

## Removed source constructs

`parallel for` and the loop `on (device)` clause are removed from the grammar.
They have no sequential fallback or special legacy diagnostic: former uses report
ordinary `syntax-error`. `parallel` and `on` cease to be reserved words and may be
ordinary identifiers. Ordinary sequential `for` and kernel functions remain.
Workers can call kernel functions on their private storage or immutable inputs.
There is no implicit worker capable of writing controller output slots.

The former iteration-part analysis, AST/KIR flags and compiler lowering/emission
for parallel loops are deleted, as are the runtime chunk executor, scheduler-stack
callbacks, job trap forwarding and deferred kprint ring. Ordinary task scheduling
and its private synchronization remain implementation details, not application
escape hatches.
GPU dispatch syntax is not retained without a result-returning ownership contract.

`kprint` writes external standard error immediately, including inside kernels and
workers. Calls in one task keep program order; independent tasks have no output
ordering guarantee. There is no deferred ring, lost-message counter or hidden
output collector. Diagnostic I/O is not an application logger or a transaction;
workers return owned application records instead.

## Package contract

Import `pkg/par`. Its ordinary (not kernel) functions are:

```c
pub fn map[C: Send, R: Send](r: Range[usize], context: C,
                           f: shared fn(C, usize) R) List[R];
pub fn reduce[C: Send, T: Plain](r: Range[usize], context: C, init: T,
    f: shared fn(C, T, usize) T, combine: shared fn(T, T) T) T;
```

The context is a read parameter: an owned context need not be cloned, moved or
made shared. It remains immutable during the call. Use an ordinary storable
struct of owned collections for multiple related read inputs. Parameter-only
views are not type arguments; direct scoped read-view work remains expressible
with `scope` and `spawn`. Stored callbacks must prove Send captures and cannot
borrow controller locals. Their explicit context supplies read access instead.
No callback has writable controller slots, task handles or ancestor scopes.

Ranges are visited in their iteration order, including nonzero starts, inclusive
ends, stepped and reversed ranges. Empty map returns an empty list, invokes no
callback, and empty reduce returns init, invoking neither callback.

Work is partitioned into consecutive blocks of at most 1024 range values, and no
more than 64 block jobs are admitted at once. Each map job owns its List[R]; each
reduce job owns its accumulator. Only the controller holds task handles and
appends returned map blocks to the final list or combines reduction partials.
Map results follow range order, not completion order. This bounds jobs and
in-flight block result counts, not the byte size of variable-sized results or the
final output list. It makes no promise of fairness, deterministic completion
order, global termination or I/O transaction safety.

Reduce folds each block left-to-right from init: `acc = f(context, acc, i)`.
It combines adjacent block results in a balanced tree, left result first, with an
odd last node promoted unchanged. Init must be an identity of combine. The block
partition and tree depend only on the range, never on worker count. Calls are
ordinary structured tasks with normal cancellation and panic behavior; the API
does not introduce a second failure/cancellation mechanism or error conversion.

## Independent migration and validation

Tests must be authored from these contracts independently of the compiler/package
implementation. Retain meaningful sequential-kernel and ownership coverage;
delete tests of removed syntax/iteration-part rules rather than archive them or
invent adapters. Migrate useful parallel executions to private results, stating
any lost scheduling/GPU/parallel-kprint coverage. Existing deterministic reduction
expectations retain their arithmetic grouping; only the API/callback contract
changes. Lean rules and execution/publication proofs remain pending.

## Checkpoint validation — 2026-11-16

The compiler/runtime/package implementation and tests had separate authors.
The independent author migrated 29 test paths, added 15 and deleted 47 before
Git rename detection. Forty unique changed/new
conformance fixtures passed focused checks. The package tests cover owned contexts
and variable-sized owned results, empty callbacks, ordered stepped/reversed and
near-limit ranges, work beyond 64×1024 values, one-worker nested controllers,
readonly/Send/callback rejection and unchanged reduction arithmetic expectations.
The admission-boundary fixture checks returned values, not a measured peak job
count; the per-call bound follows the implementation's fixed admission loop.

Obsolete coverage was deleted, not archived: all 36 chapter-11 parallel-loop
fixtures, seven chapter-12 loop/deferred-kprint fixtures, the old purity filenames,
contained-loop leak fixture and parallel-loop scaling generator. Useful sequential
kernel, synchronous capture, field-path, math, view, direct-kprint and purity
coverage was retained or replaced. Removed checks do not establish GPU dispatch,
iteration-part separation, loop/helper scheduling fairness, deferred output,
1024-message retention, lost-message reporting or the old loop trap protocol.
The unusable parallel-loop developer benchmark was also removed; no replacement
performance or fairness claim is made.

Validation on the frozen implementation:

- One complete regular suite: **2,611 passed, 1 failed**. The sole failure is the
  previously reproduced unrelated `08-generics/encode-erased-not-conforming.bhop`
  extra `not-dyn-compatible` diagnostic on line 14; it is not fixed or hidden here.
- Seven focused package/range/reduction programs passed ASan/UBSan. The new
  contained-map leak fixture passed regular and sanitizer/leak checks.
- Five additional one-worker ASan/UBSan controls passed: nested containment,
  containment subtree isolation, cancellation cleanup, cancellation scope waiting
  and the fixed reduction tree. Native quarantine controls retained an abandoned
  root while still detecting an unrelated genuine 73-byte leak.
- Three focused cache scenarios passed: kernel specialization, decorated kernel
  body edits and managed kprint invalidation. The independently migrated driver
  reachability/cache-edit case and kernel-call DAG sizes 1,000/2,000/4,000 passed.
- Both n-body variants built with optimization 3 and ASan/UBSan. Each passed all
  17 existing exact-output cases, including multi-block reduction: variant a with
  one worker and variant b with four, with leak detection enabled. The nested
  controller/logging sample also passed a debug sanitizer/leak smoke check.
- Compiler and runtime warning-as-error build passed. Grammar generation and
  checking passed: 93 rules, 1,484 productions, 115 terminals, 3,043 LALR states;
  all 208 current source examples parse. Historical GPU-study examples are marked
  non-source notation, not claimed as grammar evidence. Formal citation checks
  passed; the cheatsheet is 2,996 words; `git diff --check` passed.

Only documentation and source comments changed after the full run began. No Lean
build, frontend agreement check, abstract execution model or lifetime/publication
proof was completed. Generated Lean grammar is synchronized; the Lean lexer,
checker and proofs still require migration. External I/O, scheduling fairness,
termination, result byte bounds and GPU ownership remain outside these results.
