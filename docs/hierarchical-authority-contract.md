# Controller authority and task-free data

This checkpoint makes controller authority local to the task that owns it. It
changes safe source-language contracts.

The subsequent [private-result checkpoint](hierarchical-parallel-results-contract.md)
removes the writable parallel-output path that was still pending here.

## Structural `Send`

`Send` is an automatically checked, predeclared structural constraint. A storable
value satisfies it when its reachable stored data contains no `Task` or `Scope`
authority. `Plain` includes `Send`; `Send` implies storable. An unconstrained type
parameter does not prove `Send`. A parameter constrained by `Send`, `Plain`, or an
interface including either does. Merely listing `Send` cannot override a failing
structural check.

The property follows actual fields (including private fields), enum payloads,
tuples, arrays, optional and error-union alternatives, buffers, collections and
boxes. Recursive storage is checked coinductively, without an arbitrary depth
cutoff. Phantom type arguments with no stored data do not introduce authority.
Raw pointers and C function pointers remain an explicit unsafe/FFI trust boundary.
`Error` is task-free because forming its erased payload requires `Format + Send`.

A borrowed `dyn I` has task-free data only when `I` includes `Send`. An owned
`Box[dyn I]` or `shared dyn I` likewise needs that interface guarantee to satisfy
`Send`. Ordinary local dynamic erasure remains legal without it. It is not a
blanket prohibition on formatting or locally storing controller-owned values.
A `shared fn` is task-free because its stored captures must be `Send`; its
parameter and result signature is not captured data and need not be `Send`.
Borrowing function literals remain usable synchronously, never as worker inputs.

## Boundary checks and diagnostics

* `spawn` requires every argument and receiver to have task-free data. Scoped read
  slices and views are allowed when their elements have task-free data. A failed
  check reports `task-input-not-sendable` at that argument or receiver.
* A spawned call's result must be task-free, including all error alternatives;
  failure reports `task-result-not-sendable` at `spawn`.
* `share(value)` requires a storable `Send` value, otherwise
  `shared-value-not-sendable` at the value. Existing parameter-only errors retain
  precedence over this additional check.
* Each stored `shared fn` capture must be `Send`, otherwise
  `capture-not-sendable` at its first captured use. Existing parameter-only
  capture diagnostics retain precedence.
* `Error.from[E: Format + Send]` and implicit conversion to `Error` cannot erase
  controller authority. Explicit generic-constraint failures retain the existing
  `constraint-not-satisfied` diagnostic.

Existing `task-input-not-read-only` checks have priority for mutable inputs and
borrowing callbacks. Block/callee call-form errors remain their own errors. A
rejected spawn creates no loan and suppresses obsolete loan/overlap cascades.
Generic declaration bodies must prove these contracts from their declared bounds;
checking only concrete instantiations would not establish the generic contract.

`Task[R]` can be stored in controller-local containers and passed or returned by
synchronous helpers. These operations do not cross a worker boundary. A `Scope`
can likewise be passed to a synchronous helper that spawns into that same task's
scope. It cannot be passed to a worker, not even when it is the target scope.
Workers inspect inherited cancellation with `runtime.is_cancelled()` and open
new scopes when they control children. Workers cannot return live child handles.

## Scope of the checkpoint

Writable `parallel for` outputs are still a separate implementation step. The
current checkpoint must not be described as completing that migration. The Lean
checker and execution/publication proofs remain explicitly pending.

## Independent coverage and retired contracts

The conformance fixtures were written and migrated independently of the compiler
implementation. They check direct and transitive authority, private fields across
modules, recursive and phantom storage, generic bounds, dynamic interfaces,
shared values/captures, error erasure, worker results, named scopes, and diagnostic
precedence. Additional regressions distinguish a phantom generic cycle from
stored authority and keep recursive shared handles counted when their target is
owned. Kind and authority therefore use separate coinductive memo graphs.

Controller-local helpers replace former positive handle/scope-transfer cases.
Cancellation controls use inherited observations, not sibling cancellation rights.
Three incompatible fixtures are deleted rather than archived:
`contained-external-task-result-no-drop`, `scheduling-calls-let-others-run`, and
`scheduling-yield-lets-others-run`. They depended on transferring task authority or
sharing cancellation authority with workers. These deletions do not establish
replacement evidence for isolated function-entry/yield scheduling or external
publication of a contained subtree's result. Git history retains the old tests.

Deferred inference checks cover shared values, stored captures and worker
boundaries. Independent attempts to express a clean late-inference fixture found
only unrelated missing-type-argument/null-typing errors, so no such source-level
regression is claimed.

## Checkpoint validation — 2026-11-16

The bootstrap builds with its warning-as-error configuration. Across focused and
integration validation, all 33 added or migrated active fixtures pass. Three
incompatible fixtures are deleted. The private-field helper module is included
in the cross-module checks, not counted as a standalone fixture.

The single complete regular run reported **2,641 passed, 2 failed**. One failure
was the known unrelated `encode-erased-not-conforming` diagnostic discrepancy,
already reproduced before this checkpoint. The other was an unchanged kernel
output fixture still chaining worker handles. Its independent migration preserves
every expected output line and sum and passes its targeted rerun. No compiler or
package change followed the full run, and no redundant full rerun was performed.
The remaining known failure is therefore the same baseline discrepancy. The run
log is bootstrap/build/hierarchical/conformance-authority.log.

That kernel fixture now sequences printing stages through controller-owned joins
and scalar results. It retains background work and per-loop output order checks,
but no longer establishes concurrent warm-ups between printing stages or live
worker-to-worker handle chaining. No particular background overlap is asserted.

Additional checks:

* Three cold/warm-cache authority fixtures pass, including cross-module private
  storage and task-free callback controls.
* Existing recursive counted-destruction controls pass. The new constrained-method
  and recursive-shared-kind fixture is compile-only; it is not execution evidence.
* Both nested-controller logging and bounded pipeline samples pass optimized
  address/undefined-behavior sanitizers with leak detection.
* Grammar examples: 215/215. Formal citation tracing and `git diff --check` pass.
  The cheatsheet remains below 3,000 words (2,999).

These are bootstrap/runtime regression checks. No complete leak gate, Lean build,
frontend agreement gate or execution/publication proof is claimed. Writable
parallel controller-output paths are still pending replacement.
