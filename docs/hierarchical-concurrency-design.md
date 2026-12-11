# Design proposal: hierarchical control and immutable worker inputs

Status: bootstrap migration in progress, 2026-11-16. Worker input restrictions
and removal of public shared-mutation primitives are implemented on this branch.
Logging uses controller-owned backends, immutable context snapshots and returned
owned records. Structural `Send` now keeps task/scope authority controller-local,
including stored captures and erased payloads. Writable parallel loops are removed;
`pkg/par` uses bounded ordinary tasks and private results. The bootstrap application
migration is implemented, but Lean rules and execution/publication proofs remain
pending. This is not a proof of the full model. See
[the private-result checkpoint](hierarchical-parallel-results-contract.md).

## 1. The model

Each mutable state domain has one controlling task. That task is its **control
plane**: it owns state, makes decisions and incorporates results sequentially.
It can start parallel **data-plane workers** with read-only inputs. Workers own
their private working memory and return results; they cannot mutate their
controller's state. A worker can become a controller for its own workers, under
the same rules.

```text
application controller: owns application state and I/O resources
    |-- worker: reads immutable input, builds a private result
    |-- worker/controller: owns its private computation state
            |-- subworker: reads immutable input, builds a private result
            |-- subworker: reads immutable input, builds a private result
```

This is not an assertion that all concurrent programming is impossible to reason
about. It deliberately chooses a narrower model in which applications need not
reason about concurrent mutation of the same memory.

The proposed language excludes shared multi-party channels, `Mutex[T]`, lock methods, shared mutable
service receivers or actor inboxes. It does not replace them with queued method
calls, a generic `publish` mailbox, or a runtime container that hides the same
programming model.

## 2. A controller is serial, not globally pinned

One task executes a controller's decisions. Its functions may mutate its owned
state using ordinary mutable access. Independent controllers can execute on
different CPU cores, and a controller may move between OS threads when the
runtime schedules it. Single-threaded control means serialized execution within
a state domain, not one global control thread or mandatory OS-thread affinity.

A controller may suspend for I/O or child completion. Suspension does not let a
second handler enter and mutate its state. There are no reentrant actor methods
or automatically queued service calls.

## 3. Ownership and input access

The central invariant is:

> No ordinary memory is writable by one task while another task can read or
> write that memory.

Mutable storage has exactly one owning task. Ordinary task-local values remain
mutable; this proposal does not make sequential code functional or forbid
private buffers, collections and stateful algorithms. Module-level mutable
bindings must also have one controller owner and cannot be accessed from other
tasks, including indirectly through ordinary function calls. Task-local storage
remains private to its task; a global variable is not an escape from ownership.

Inputs derived from controller state are read-only for workers. Two mechanisms
fit the model:

- An immutable counted value, as with `shared T`, can be retained by several
  workers. Nothing reachable through it is mutable application state.
- Read access to a controller-owned place can be scoped to the workers' lifetime.
  The compiler prevents changes or destruction of that place until every worker
  using it has finished. This does not introduce storable references or lifetime
  parameters.

Read-only access alone is insufficient: the owner must not continue modifying
that same storage. It may change unrelated, disjoint state or construct a new
version privately. If it needs to revise the input itself, it must wait for the
readers or supply an immutable snapshot instead. A copied collection header is
not a snapshot if it still exposes mutable backing storage.

A worker cannot upgrade an input to mutable access just because it becomes a
controller. It can create private state, or explicitly clone an input into
private state, and control that instead. Existing exclusive mutable task loans
are outside this proposal: workers do not write directly into controller-owned
output slots. They build owned results and return them.

## 4. Structured work and result transfer

A controller starts children inside a scope. The scope retains its input storage
until its children stop, and cannot finish while a child is still running.
Children are not detached.

Starting work supplies immutable inputs. Completing work transfers an owned
result to its controller, or returns an immutable result that can be shared.
The runtime publishes a completed result only after its initialization has
finished. The controller obtains that result before inspecting it and applies
any resulting state changes sequentially.

A live child's completion handle remains with its creating controller. It is not
passed to siblings or descendants so that they can wait on arbitrary peers or
ancestors. Dependencies between workers are expressed by the controller: collect
one stage's result, then start the next stage. Structured waits consequently
follow the task tree downward rather than forming an arbitrary dependency graph.

The exact API for collecting one or several completed children is not settled
here. It must preserve those ownership and lifetime rules; a callback invoked in
a worker must not be allowed to mutate the controller's state. Completion
collection is not a user-programmable channel between arbitrary tasks.

Result arrival order need not be deterministic. Where order matters, the
controller retains job identity and combines results in a defined order.
Snapshot-based work may also be stale: results should carry a revision when
necessary, and the controller must validate it before applying them. Exclusive
state ownership prevents data races, not stale business decisions.

## 5. Nesting uses the same rules

A worker may subdivide its computation:

1. Read its supplied inputs and construct private state.
2. Establish immutable inputs for its children.
3. Start children in a nested scope.
4. Collect their results and update its private state sequentially.
5. Finish its children before returning its own result.

It becomes the control plane for that subtree, without gaining access to its
parent's mutable state. The parent can continue independent work, but any input
storage still used by the subtree stays protected until that use ends.

Parallel kernels follow the same pattern: immutable inputs, iteration-private
work, and owned partial results combined by the controller or a structured
reduction. User-visible shared atomic counters and histograms are not an
exception; use private partial counts and combine them.

## 6. What happens to the shared logger

There is no shared mutable logger service. A controller owns the logger's buffer,
connection and delivery state. Workers can receive an immutable logging context,
such as a job name and configuration, but not a writable logger capability.
They build log records privately and return them with their results.

The flow below is an algorithm sketch, not proposed BunnyHopper syntax:

```text
controller:
    own CloudWatchLogger
    publish immutable job inputs and logging context to child starts
    start order computation and inventory computation
    collect a completed job result
    append its log records to CloudWatchLogger
    validate and incorporate its business result
    repeat until the scope's work is complete
    flush CloudWatchLogger

worker:
    read job inputs
    compute using private state
    build private log records
    return { business_result, log_records }
```

The controller calls its owned logger normally. No worker sends to an inbox, and
no logger method secretly takes a lock. Mutable services owned by a single
controller remain ordinary sequential code; their constructor injection does
not require a concurrency mechanism.

The runnable [hierarchical-concurrency sample](../samples/hierarchical-concurrency.bhop)
implements this flow without channels, mutexes or atomics: two shop controllers
start nested workers, then return owned log records to the application controller.
Its network access is omitted.

The sample accumulates records in each worker until it returns. A worker that
needs to publish progress during a job can move records through a bounded
`std/sync` SPSC stream. The controller owns the receiver and decides when to
submit records from each worker.

## 7. Language boundary and runtime boundary

To make shared inputs immutable, removing `Channel[T]` and `Mutex[T]` alone is
not enough. User-visible `Atomic[T]` and equivalent shared-mutation facilities
would preserve an exception to the central invariant. The proposal therefore
also removes that exception from safe application code, including general
condition-variable and semaphore coordination APIs. Ordinary shared structs,
interfaces and closures cannot restore it through interior-mutation methods.

Immutable sharing and task completion still need synchronization internally.
The scheduler may use locks and atomics for reference counts, runnable tasks,
cancellation, I/O completion and result publication. Those are runtime-owned
metadata, not writable application payloads or exposed coordination objects.
A task may finish a result using private mutation, followed by release/acquire
publication so its controller sees all initialized contents. Runtime storage
must remain alive until its authorized readers finish.

There is no language-level guarantee that the runtime never locks. The guarantee
is that safe application code never obtains shared mutable memory or constructs
its own cross-task locking or messaging protocol. Unsafe C interoperability
remains an explicit boundary: it must not be advertised as preserving this
invariant when it introduces shared writes.

External effects are a separate concern. Exclusive ownership of an in-memory
handle does not prove that two independently opened handles refer to different
files, databases or remote resources. Their consistency still needs resource
ownership conventions or external transaction protocols.

## 8. Failure, shutdown and resource limits

Cancellation asks a subtree to stop; it does not permit the controller to reclaim
inputs that its children might still read. A scope waits for its children to stop
before releasing their input storage. A cancelled or failed child does not expose
a partially initialized result, and its controller must not treat cancellation
as successful completion. A panic ends the process without cleanup (spec 9.10).

Graceful shutdown means stop starting work, finish and collect outstanding
children, then finalize controller-owned resources. Cancellation is a distinct
policy and does not promise to preserve unfinished workers' logs or roll back
external effects. Existing cleanup cancellation rules are not silently changed
by this proposal and must be reconciled when it becomes a specification.

Without queues, resource control moves to work admission. Controllers bound the
number and size of in-flight jobs and retained results. They split large jobs
where necessary; immutable snapshots, private logs and out-of-order completed
results can otherwise consume unbounded memory. Fork/join does not make memory
pressure disappear.

## 9. Guarantees and limits

Assuming correct compilation and runtime behavior, the model rules out ordinary
cross-task memory races, arbitrary shared-state mutation, application lock-order
cycles, and channel send/receive cycles. Structured result waits have an acyclic
ownership direction. State changes within a controller are sequential.

It does not guarantee termination, responsiveness, deterministic result order,
transactional I/O or successful cleanup of external resources. A worker can
compute forever, and external I/O can wait indefinitely. Controllers need not be
pure, and private mutation remains allowed. The architecture is a deliberate
restriction, not a general proof that applications cannot hang.

## 10. Specification and verification work

The implementation work starts by specifying the ownership-domain state machine:
private construction, immutable sharing or scoped read access, child completion,
owned result collection, cancellation and subtree termination. The proof targets
are that writes never overlap another task's access, published results are
initialized, and input/result storage outlives all authorized uses.

The compiler must check task captures, transitive reachability through fields,
interfaces and closures, controller writes during child reads, and restrictions
on live completion handles. The runtime must enforce safe publication, ownership
transfer and termination. Frontend diagnostic equivalence is not a proof of these
execution properties; neither the abstract concurrency proof nor verification
of its runtime implementation is claimed to exist today.

Before implementation, independent conformance cases should cover legal nested
readers and private mutation; rejected controller writes, mutable captures and
shared interior mutation; result transfer exactly once; scope lifetime on
cancellation and failure; and bounded-job logging. Migration must account for
current channel pipelines, mutex-backed packages, atomic reductions, mutable
worker output loans, transferred live task handles and their tests.

### Implementation sequence

1. **Worker input boundary (first slice).** Reject mutable arguments and
   receivers, writable slice/view parameters, and parameter-only function
   callbacks in spawned calls. Preserve ordinary sequential mutation, read-only
   scoped inputs, copied stored callbacks and owned result transfer. Migrate the
   corresponding conformance cases and everyday examples. This slice adds no
   syntax and does not yet remove shared synchronization APIs.
2. **Immutable shared values.** Remove the public channel, mutex, atomic,
   condition-variable and semaphore APIs and migrate their package consumers.
   Rewrite logging around controller-owned resources and returned records,
   with private returned records. This stage removes the public primitives and
   their compiler intrinsic privileges. The existing pkg/par reduction already
   uses per-block private partial values, but still writes controller output
   slots through parallel kernel loans; that output API belongs to stage 3.
   Runtime-internal synchronization remains available to its implementation.
3. **Controller authority.** Restrict transfer of live completion handles and
   scope capabilities; reconcile global-state rules and worker captures so
   peers and descendants cannot acquire authority over an ancestor's tasks or
   mutable state. Remove writable controller-output loans from remaining
   parallel APIs or specify their replacement using private results.
4. **Execution and proofs.** Specify cancellation, failure and result publication
   in an abstract execution model, migrate runtime assumptions, and update the
   Lean rules and proofs. Diagnostic equivalence for earlier rules must not be
   presented as verification of this changed model.

The first checkpoint has a runnable nested-shop/logger sample and independently
authored conformance coverage: 28 existing fixtures migrated and two new fixtures
added. The regular suite reports 2,728 passing cases and one unrelated existing
`encode-erased-not-conforming` diagnostic failure, reproduced with the original
compiler. The sample passes debug and optimized ASan/UBSan with leak detection;
grammar examples and formal citation checks pass. These results validate the
bootstrap input restriction, not the later migration steps or a Lean proof.

The authority checkpoint introduces structural `Send`, keeps task/scope
capabilities controller-local, and checks shared values, stored captures and
error erasure. Its independent coverage and exact full-run/targeted-rerun results
are recorded in [the authority checkpoint](hierarchical-authority-contract.md#checkpoint-validation--2026-11-16).

The private-result checkpoint completes the bootstrap authority/output slice of
stage 3: `parallel for` and its device clause, iteration-part checks and runtime
chunk executor are deleted. Ordinary `pkg/par` map/reduce reads explicit contexts,
admits at most 64 jobs in 1024-value blocks and collects owned results in order.
Reduction keeps its fixed arithmetic tree. Samples now install updates only in
the controller. [The checkpoint record](hierarchical-parallel-results-contract.md)
identifies independent coverage, removed guarantees and validation limits.

These checkpoints are not an execution-level proof that every path to shared
mutation is excluded. The former shared channel, mutex and atomic APIs were removed. Lean migration, precise failure/result
publication semantics and execution proofs remain stage 4 work.
