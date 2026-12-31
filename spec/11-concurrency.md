# 11. Concurrency

BunnyHopper programs run as *tasks* on native threads. Concurrency is structured: every
task belongs to a *scope*, and a scope does not exit until all of its tasks have
finished. There are no detached threads and no `async`/`await`. Code that waits
for I/O or another task is written as ordinary blocking code, and
only the waiting task is suspended.

Safe BunnyHopper code has no data races. This is guaranteed by three rules:

1. No value refers into another value (chapter 7), so a value handed to a
   task, as an argument or a task result, is moved or
   copied, and the task is its only user. Only task-free data, described below by `Send`, can be
   handed to a task this way.
2. A place lent to a task inside a `scope` (11.2) is a read argument of
   the whole `scope` statement under the overlap rule of
   [7.3](07-memory.md#overlap): while the task reads it, nothing else changes
   it. A worker is not given mutable access to its controller's places.
3. Ordinary data shared between tasks, `str` and `shared T` (7.7), is deeply
   immutable. Safe application code has no interior-mutation exception.

Each mutable state domain has one controlling task. It incorporates owned
worker results sequentially; workers can mutate private owned working state.
Independent controllers run concurrently, and a worker can control nested
workers. Runtime-internal synchronization and explicit unsafe/C FFI are distinct
from this safe application ownership contract.

The mechanisms for parallel and concurrent work, in order of preference:

| Construct | Use |
|---|---|
| `pkg/par` map/reduce | bounded data parallelism with private block results |
| `scope` and `spawn`, task results | structured task parallelism and concurrent I/O |
| `std/sync` SPSC `Sender[T]` / `Receiver[T]` | bounded wait-free streaming between two tasks via uniquely owned endpoints |
| `select` over child completion, SPSC `recv_op`, and timers | wait for a result, streamed item, or deadline |

A blocking call returns an ordinary result. It blocks its own thread, not its caller's siblings. Concurrency is explicit at `spawn`; no function is implicitly transformed into a resumable callback.

## 11.1 Tasks

The main task runs on the process's main thread. Each spawned task has a dedicated
operating-system thread from entry through task cleanup. It stays on that thread
across blocking operations and callbacks from C. While the task is alive, its
thread cannot run another task. For an ordinary spawn, the runtime may start a
new thread or reuse one whose previous task has finished cleanup. Programs must
work with either choice. Threads and stack reservations cost operating-system
resources, so bound the number of concurrent tasks.

### Scheduling

The operating system schedules threads. A computation need not call a function or reach a runtime safe point for another thread to run. `runtime.yield()` requests an OS scheduling opportunity; it promises neither ordering nor fairness. Cancellation and scope lifetime rules do not change when the OS preempts a thread.

### Stacks

Task stacks never move in memory, so places passed by reference (7.3) and raw
pointers into a stack stay valid while the task is suspended. A stack is one contiguous range of
memory, reserved up to the task's maximum stack size and used only as deep
as the task's calls go, so every call costs the same at any depth. The
defaults are large enough for a tree walk, a recursive descent parser or
an interpreter to recurse as deep as ordinary data does, written in its
natural form: on 64-bit targets, 128 MiB for the main task and 64 MiB for
other tasks. A task can be given a different maximum with
`spawn (stack = 256 << 20) f()`. The size is an `i64`, not necessarily a
constant, in bytes (a negative size traps with `invalid-argument`); the runtime rounds it up to its minimum and to whole
pages, and `0` means the default. The main task uses the native main stack, subject to platform limits.
Exhausting the stack terminates the process (9.10). A target may abort with an overflow report, terminate
with a native stack fault, or report a fatal `stack-overflow` diagnostic.

### The main task and pinned tasks

The program starts with one task running `main`, in the root scope. The main
task counts toward the pinned admission limit. A successful `spawn (pinned)`
starts a fresh OS thread. After the pinned task's cleanup, that thread exits.
Pinned admission is bounded and fallible (11.2).

### Task-local storage

`task_local var` declares module-level storage of a plain type with a separate
instance in each task (see
[4.6](04-declarations.md#46-module-level-variables)). Operating system
thread-local storage is reachable only through C interoperability. Each task
gets fresh BunnyHopper task-local storage even when the runtime reuses a thread.
C thread-local state follows the OS thread and can retain values from a previous
ordinary task. Destructors tied to thread exit run when the OS thread exits.

## 11.2 Scopes and spawn

```c
task_scope {
    let a = spawn compress(chunk_a);
    let b = spawn compress(chunk_b);
    let h = spawn checksum(data);       // h: Task[u64]
    consume(a.join(), b.join());        // collect owned worker results
    io.print("{}\n", h.join());
}   // all tasks have finished here
```

`scope` introduces a block in which tasks can be started. The block does not
exit until every task spawned in it has finished, and its tasks finish before
its deferred statements run and its locals are destroyed (6.8). A `spawn`
that names no scope must be inside a `scope` block of its function
(`spawn-outside-scope`); `main`'s root scope is not such a block. A
function literal is a function of its own: a `scope` block that encloses
the literal does not hold a `spawn` written in its body, which must name a
scope or be inside a `scope` block of the literal.

`spawn f(args)` evaluates or fixes the arguments in the current task (below),
starts a new task running `f`, and returns a `Task[R]` handle, where `R` is
`f`'s return type. `h.join()` takes the handle
(`join(move self) R`), waits for the task, and returns its result, which may
be an error union. A task returning `void` may be spawned as a statement,
unless the spawn is pinned, whose result is an error union (below). Otherwise the
handle must be used, like any non-`void` result: join it, store it, or discard
it with `_ = spawn f();`.

`Task[R]` is owned and controller-local. A handle may be stored, passed to
synchronous helpers, or returned within its controlling task, and joined once
there. It cannot cross into a worker or be a worker result. A result that is never taken by `join`
is destroyed with the handle, or, if the handle is destroyed first, by the
task as it finishes, before its scope exits.

The operand of `spawn` is a call (4.2) of a named function, of a method or
an associated function, also through its type (`T.f(args)`), or of a
`shared fn` value (`spawn-not-a-call`); a call of a `fn` value or of a
block is not one. The call takes no block argument: one given for a block
parameter is `parameter-only-type`, at `do`, since a block lives only
during the call it is given to, and one given to a callee without a block
parameter is `type-mismatch` (5.15). A method's receiver is an argument
with its receiver's mode, as any other argument.

### Worker inputs

`Send` is the structural, predeclared constraint for storable task-free data.
Neither `Task[R]` nor `Scope` is `Send`. The property follows reachable stored
fields and payloads, collections, boxes, tuples, arrays, optionals and error
alternatives, including private fields and recursive storage. Phantom type
arguments do not introduce authority. `Plain` includes `Send`; an unconstrained
generic type parameter does not prove `Send`.

A worker's arguments, receiver and result must have task-free data. Read slices
and views qualify when their elements do. A borrowed `dyn I`, `Box[dyn I]` or
`shared dyn I` needs `I` to include `Send`; local erasure without that guarantee
remains legal but cannot cross a worker boundary. A `shared fn` qualifies because
forming it requires `Send` captures, not because its parameter and result types
are `Send`. Raw pointers and C function pointers remain the unsafe/FFI trust
boundary. These rules also apply to pinned spawns.

A failed argument or receiver check is `task-input-not-sendable` at that operand;
a failed result check is `task-result-not-sendable` at `spawn`. Mutable-input and
call-form errors described below retain precedence. Rejected calls create no
loans. Generic bodies must prove these rules using their declared constraints.
`share(value)` requires `Send` (`shared-value-not-sendable` at the value), and each
stored closure capture requires `Send` (`capture-not-sendable` at its first use).
Existing parameter-only diagnostics retain precedence. Erasing an error requires
`Error.from[E: Format + Send]`, including implicit conversions to `Error`.

Task handles remain ordinary owned controller-local values: local containers and
synchronous helper arguments or returns may contain them. A synchronous helper
may take a `Scope` and spawn into it from the same controlling task. A worker
cannot receive that scope, including its own target scope, or return child
handles. Workers observe cancellation through `runtime.is_cancelled()` and open
their own scopes for nested work.

A spawned call cannot give the worker mutable access to its controller's
storage. A parameter in `mut` mode, a `mut self` receiver, a mutable slice
(`[]mut T`), a mutable higher-rank view (`[rank N]mut T`), or a parameter-only
function parameter (`fn(...) R`, `pure fn` and `hermetic fn` included) is
`task-input-not-read-only`, reported at the corresponding argument or receiver.
This applies to named and generic functions, methods, interface dispatch and
`shared fn` calls, including named-scope and pinned spawns. Each
such argument is reported once; its former mutable-lending, lifetime and
scope-overlap errors are not additionally reported. Use a `shared fn` parameter
for a callback: its captured values are owned copies with read-only access,
not borrowing access to the controller's variables. This is a restriction on
the parameter type and mode, even when a particular callback captures nothing.

This rule does not forbid ordinary mutable calls within one task. A worker
can construct or receive an owned value, mutate its private state, and return
an owned result. No writable view or mutable argument is a private value
transfer: a worker builds its output instead of writing into its controller's
output slots. A parameter-only read function is rejected even if the particular
function could be shown not to mutate a capture; use a stored `shared fn`.

Each permitted argument of the spawned call, the receiver included, is given
to the task in one of two ways:

- **Moved or copied.** The argument is evaluated in the spawning task, and
  the new task owns its value: a plain or counted value is copied and an
  owned value is moved, out of a place as an assignment moves it (7.2). A
  value converted to read `dyn I` is moved or copied first, and the task holds
  it. A function literal given to a `shared fn` parameter copies or moves
  what it uses at the `spawn` (7.5). Every argument that is not a place is
  given this way, as a temporary the task owns, and so is every argument
  that is not lent below. A temporary array given to a read slice or view
  parameter moves into the task, which passes it on as a view.
- **Lent for reading.** A place given to a read parameter is passed by
  reference, as to a call (7.3), when the `spawn` is in the body of the
  function or function literal declaring the target scope, outside any
  nested function literal, and its variable is declared outside that
  `scope` statement. Its storage therefore lives until the scope exits.
  Read slices, views and interface arguments follow the same rule. A
  module-level `var` or `task_local var` is never lent; a read value is copied.
  A `move` parameter receives ownership instead of lending.

A lent place is a read operand (7.3) of the whole `scope` statement, fixed
at the `spawn` until the scope exits. The controller may not write or move
an overlapping place during that interval (`overlapping-arguments`, at the
later conflicting use). Several workers may read overlapping places. A read
operand holding a plain or counted value that is not a slice or view is copied
at the `spawn` instead if that resolves the conflict, as in 7.3. Uses before
the spawn and after the scope do not conflict.

```c
fn checksums(chunks: List[List[u8]], out_v: mut List[u64]) {
    task_scope {
        let a = spawn checksum(chunks[0]);
        let b = spawn checksum(chunks[1]);
        out_v.push(a.join());
        out_v.push(b.join());
    }
}
```

A read slice or view that requires a lent place is `task-lend-inside-scope`
when its variable is declared inside the target scope, and `task-lend-escapes`
when used in a spawn into a parameter scope or from a nested function literal.
Both are reported at the argument; if both apply, only
`task-lend-inside-scope` is reported. A temporary view whose storage moves into
the worker does not require lending. `Scope` arguments are rejected by the
controller-authority rule before any lending analysis.

An argument moved into the worker must be a place that can be moved from
(7.2). An owned read parameter, or an owned enclosing variable used in a function
literal or block, given to a `move` parameter is `move-out-of-place`. A block
parameter cannot be given to a task (`parameter-only-type`): it lives only
during the call it was given to (5.15). A call with a block argument is rejected
by the call-form rules above, not as `task-input-not-read-only`.

A panic in any task terminates the process (see [9.10](09-errors.md#910-panics)).

### Named scopes

```c
fn serve(listener: mut Listener) void ! IoError {
    task_scope (s) {
        while (true) {
            let conn = try listener.accept();
            spawn (s) handle(conn);           // handle(conn: move Conn)
        }
    }
}

fn start_workers(s: Scope, config: shared Config) {
    for (i in 0..8) {
        spawn (s) worker(config);             // immutable owned/copied input
    }
}
```

`scope (s) { ... }` names the scope. `s` has type `Scope`, which is
parameter-only (3.6): besides the name a `scope` statement binds, it is only
the type of a parameter, so a `Scope` is never stored and every task still
finishes before its scope exits. If more than one name is given, each after
the first is `duplicate-option`, reported at that name. Only the first name
is bound; the body and following statements are still checked. A `Scope` may
be passed only to synchronous helpers in the controlling task, not to workers.
Workers cannot use ancestor
scope capabilities to cancel siblings or admit work into their controller's
scope. A `Scope`'s methods take `self`, so its synchronous use conflicts with
nothing. Its methods are
`cancel(self)`, `is_cancelled(self) bool` and `first_error(self) ?Error`
(11.3).

`spawn (s) f(args)` spawns into the named scope `s` instead of the innermost
enclosing scope. When `s` is a parameter rather than a scope declared in the
same function, the task may outlive the spawning function, so its arguments
must all be moved or copied: nothing is lent, and `s` cannot be a worker input.

Spawn options can be combined: `spawn (s, pinned, stack = 64 << 20) f()`. A `(`
directly after `spawn` always begins the options. Each option may appear
once (`duplicate-option`). A bare name other than `pinned`
must name a `Scope`.

A pinned spawn can fail, since it must start a fresh OS thread (11.1).
`spawn (pinned) f()` has the type `Task[R] ! SpawnError`, where `Task[R]`
is the handle a spawn without `pinned` gives. The spawn result is used like any error union:
`let ui = try spawn (pinned) run_ui(events);`, or `try spawn (pinned) f();`
for a `void` task spawned as a statement. It fails with
`SpawnError.PinnedLimit` when the process already has as many pinned tasks
as its limit allows ([std 3](../docs/std.md#tasks-and-synchronization)),
and with `SpawnError.NoThread` when the operating system does not start a
thread. Then no task starts, and the evaluated arguments are destroyed
before the spawn expression yields its error. A task has finished, and no
longer counts toward the limit, by the time `join` returns its result. A
spawn without `pinned` does not return an admission error: exhaustion of thread or stack resources is a fatal resource failure.

## 11.3 Cancellation and deadlines

```c
task_scope (s, timeout = 5 * time.SECOND) {
    let a = spawn fetch(url_a);
    let b = spawn fetch(url_b);
    ...
}
```

A scope can be cancelled explicitly with `s.cancel()`, or automatically when
its deadline passes. The deadline is given either as `timeout = d`, a
`Duration` measured from when the scope is entered, or as `deadline = t`, an
`Instant` such as `start.add(d)`. A timeout of zero or less is a deadline that
has already passed. Each scope option may appear once, and `timeout` and
`deadline` are not given together (`duplicate-option`); in option position the
option names win, so `scope (fail_fast)` sets the flag. A nested scope's
deadline is never later than its enclosing scope's, except that a scope
entered in cleanup code inherits no deadline (below). Cancelling a scope cancels
every task in it and in every scope nested inside it, and also the code of the
scope's own block and every function it calls, which runs in the task that
entered the scope. Code is *cancelled* when it runs inside a cancelled scope,
in its own task or in an enclosing one.

A scope whose block exits early, through an error, `return` or `break`, is
cancelled before it waits for its tasks, so that they finish promptly.

Cancellation is cooperative and is delivered as an error:

- A blocking operation in cancelled code fails with a cancellation error. In
  the standard library, every error type of a blocking operation can
  represent cancellation (for I/O, `IoKind.Cancelled`), whether the scope was
  cancelled explicitly or by its deadline, and `try` propagates it like any
  other error. The operation fails with the value of its own error type
  that its API names for cancellation, `E.cancelled()` of the `Cancel`
  interface (8.5), and nothing converts it implicitly: in a function
  returning `T ! Error`, it is converted as any other error is, by a
  written `Error.from` (9.5), as in
  `time.sleep(d) catch (e) fail Error.from[runtime.Cancelled](e)`.
- A blocking operation called in cancelled code fails with its cancellation
  error at once, even when it could complete without waiting. The exceptions
  are waiting with `join` and for a device, and blocking operations in cleanup
  code (both below).
- An operation completes entirely or not at all. An operation that fails with
  its cancellation error has no effect. An operation already completed while
  its caller waited returns normally even if the caller is cancelled before
  it runs again.
- `io.print` and `kprint` have no error type and are not cancelled: they
  write in cancelled code too.
- Computation that does not block is never interrupted. Long computations can
  check `runtime.is_cancelled()`, which reports whether the current code is
  cancelled, or `s.is_cancelled()` for a particular scope.
- Waiting for a task with `join` is not interrupted. A task in a cancelled
  scope observes inherited cancellation, but computation need not stop unless
  it reaches a relevant operation. Joining nonresponsive computation can
  therefore delay cancellation. A `join_op` in a
  `select` is interrupted like any other arm (11.5), and its handle is not
  taken.
- Cleanup code (`defer`, `errdefer`, `drop`) runs normally, and blocking
  operations inside cleanup code are not cancelled, so cleanup can complete;
  only a cleanup scope (below) entered in it can cancel them, by its own
  cancellation. Cleanup code is the statement of a `defer` or `errdefer`
  and the body of a `drop`, with every function they call, while they run.

Cancelling a scope does not stop the scope from waiting for its tasks; it
makes them finish sooner.

By default, a task that returns an error does not affect its siblings; the
error reaches whoever joins it. With `scope (s, fail_fast) { ... }`, the scope
is cancelled as soon as any of its tasks returns an error, so the remaining
tasks finish quickly. The scope records that first error, converted to
`Error`, and `s.first_error() ?Error` returns it. The code of the scope's
block usually sees only the cancellation that the error caused, so when the
block exits with a cancellation error after a `fail_fast` cancellation, in a
function whose error type is `Error`, the scope statement fails with the
recorded error instead, as Go's `errgroup` reports the first error. Its
trace is the one it gathered in the failing task, followed by the location
of the `scope` statement, as an unwrap of `try` would add it (9.8). Only a cancellation
exit is replaced: a block that exits normally, or with another error, is
unaffected.

A panic in a `fail_fast` scope terminates the process (9.10). The error type of every task
spawned into a `fail_fast` scope must convert to `Error` (9.5); otherwise
the `spawn` is an error (`fail-fast-error-not-convertible`). Whether a
scope is `fail_fast` is not part of the `Scope` type, so the rule applies
also to every task spawned into a scope that is a parameter, `spawn (s)`
with `s: Scope`, whichever scope the caller passes; a task whose result is
not an error union is never this error. In a scope without `fail_fast`,
`first_error()` returns `null`.

### Cleanup scopes

A `scope` statement executed in cleanup code starts its own *cancellation
domain*. It inherits neither the cancellation nor the deadline of the
scopes outside the cleanup code, so code inside it, in the task that entered
it and in the tasks spawned into it, is not cancelled when those scopes are,
even when they were cancelled before it was entered. Within the domain the
rules above apply as everywhere: the scope's own `timeout` or `deadline`,
`s.cancel()` and `fail_fast` cancel it and the scopes nested in it, and a
blocking operation in its block then fails with its cancellation error,
although the block is inside cleanup code. `runtime.is_cancelled()` in the
domain reports the domain's own cancellation. Cleanup code that the domain
runs, such as a `defer` in the scope's block, is again not cancelled, and a
`scope` executed there starts a domain of its own.

This bounds cleanup that waits for another task, which an uncancellable
blocking operation could otherwise wait for forever:

```c
fn close_session() void ! runtime.Cancelled {
    defer {
        task_scope (timeout = 100 * time.MILLISECOND) {
            _ = time.sleep(1 * time.SECOND);   // this domain bounds cleanup
        }
    }
    try time.sleep(1 * time.SECOND);
}
```

Only the code that runs inside the cleanup scope belongs to the domain. The
cleanup code around it, and a task spawned from inside it into a named scope
outside it (11.2), are cancelled as before. A panic in a cleanup scope also
terminates the process (9.10). A counted object's `drop` methods run in whichever task
releases its last handle ([7.8](07-memory.md#counted-objects)), so a `drop`
of a type that is shared between tasks bounds any waiting it does in this
way, or does not block.

## 11.4 Controller-owned state

A controller admits a bounded set of jobs, spawns workers with immutable inputs
or scoped read-only views, and incorporates their owned results. It bounds
in-flight jobs and retained results rather than a queue capacity. It may mutate
storage disjoint from workers' read views, but not the storage those views read.
A worker can return intermediate results in bounded stages or stream progress
through an owned `std/sync` sender while its controller holds the receiver.

The prelude does not provide `Channel`, `Mutex`, `Atomic`, `ChannelError` or
`LockError`. `std/sync` does not provide `Condvar`, `Semaphore`, `LoadOrder`,
`StoreOrder` or `Order`. These names are ordinary undefined names
(`undefined-name`); there are no reserved replacements or implicit mailboxes.
User-defined types with these names receive no compiler synchronization privilege.

## 11.5 Select

### Selecting from a collection

Collection-form `select` uses the structural interface `wait.Selectable[T]`.
A collection provides two visible methods on `mut self`: `wait_event()`
returns `T ! runtime.Cancelled`, and `wait_for_event(timeout: time.Duration)`
returns `?T ! runtime.Cancelled`. The untimed result determines `T`; both
signatures must agree even if the program uses only one form. The methods
need no special module or declaration annotation. `select(mut s)` calls
`s.wait_event()`; `select(mut s, d)` calls `s.wait_for_event(d)`. A generic
receiver may supply those signatures through its interface bound. The
collection implementation is responsible for readiness and cancellation;
checking a signature does not implement those semantics for it.

A `wait.WaitSet[T]` is an owned collection of one-shot registrations. The
timer operation `set.add_timer(deadline, event)` takes an
absolute monotonic `time.Instant` and moves the event of type `T` into the
set. To register a file or pipe for readability, first call `read_watch()`
while its handle is live. This duplicates the descriptor or fails with
`io.IoError`. `set.add_readable(move watch, mapper)` transfers that watch
and a `once fn(?io.IoError) T` into the set. The mapper receives null on
readiness (including EOF), or an I/O error if the readiness check failed.
It runs once, after selection and removal, and supplies the event. Readiness
neither reads nor reserves bytes; a subsequent read can still report EOF,
would-block, or an I/O error. Dropping the set closes its remaining watches
and drops uncalled mappers and undispatched timer events.

`select(mut set)` waits for one registration and yields `T ! runtime.Cancelled`.
`select(mut set, timeout)` takes a relative `time.Duration` and yields
`?T ! runtime.Cancelled`. On success the selected registration is removed;
other registrations are unchanged. When several are eligible, callers must
not rely on which is taken. A timer is eligible once its deadline passes,
provided the deadline is no later than the timeout cutoff. A nonpositive
timeout polls. On timeout the result is null. Cancellation observed before
selection returns an error, even when polling a ready set. Neither timeout
nor cancellation removes a registration. An empty set with no timeout waits
for cancellation. The mutable borrow lasts only for the wait.

`set.take_ready()` takes a nonblocking batch, returning `List[T] ! runtime.Cancelled`.
Unlike `select(mut set, 0)`, which takes at most one event, it collects all
ready registrations observed during the poll. Its timer cutoff is a single
monotonic clock reading. Descriptor readiness racing the poll may be observed
now or by a later call: this is not an atomic snapshot of the outside world.
The batch membership is fixed before any user mapper runs. An idle poll
returns an empty list; it does not wait for the first event or for every
socket to become ready. Cancellation observed before commit leaves the
registrations ready for a later wait; after commit the batch completes
without a partial cancellation result. Event order is unspecified.

### Selecting among statement arms

`select` waits until one of several operations can complete, and completes
exactly one of them:

```c
let first = spawn compute(input);
let second = spawn compute(other);
select {
    value = first.join_op() => use_result(value),
    value = second.join_op() => use_result(value),
    time.after(1 * time.SECOND) => idle(),
    _ => nothing_ready(),
}
```

Each arm is `op => body,` or `binding = op => body,`, where the body is
written and checked as the arm of a `match` statement is (6.6): an
expression, a jump or a block. `op` is a call of one of the *operation
functions*, the methods and functions in the table below, written as the
whole head of the arm: it names an operation that has not started, and
has the type given in the table's last column, which is the type of the
result bound to `binding` if the arm is chosen. An operation function may
be called only there: a call of one anywhere else, such as in the
initializer of a `let`, after `_ =`, as an argument, returned, or inside
a larger expression in an arm head, and naming one as a value
(`Task[i64].join_op` or `task.join_op` without a call), is an error
(`op-outside-select`). An arm head that is not a call of an operation
function at all is `op-outside-select` too. There is no type of operations, so an operation is
never a value: it is used exactly once, by the `select` that evaluates
it, and a `join_op` cannot take a task's result twice or lose it. An optional default arm, `_ => body`,
runs if no operation is ready, making the `select` non-blocking. An optional
`cancelled` arm runs if the task is cancelled while waiting.

Semantics:

1. The arms' operation expressions are evaluated in order.
2. In cancelled code, no operation completes, even one that is ready, and the
   `select` is cancelled as described below.
3. If one or more operations are ready, one is chosen uniformly at random
   among them. It completes, and its arm's body runs.
4. Otherwise, if there is a default arm, it runs.
5. Otherwise, the task waits until an operation is ready or the task is
   cancelled, then continues as in step 2. An operation already completed
   before cancellation runs its chosen arm (11.3).

Operations not chosen have no effect. A completion arm moves its task handle
only when chosen; the controller retains unchosen handles.

If the `select` starts in cancelled code, whether or not an operation is
ready, or the task is cancelled while waiting, the `cancelled` arm runs; a
default arm does not run in cancelled code. Without a `cancelled` arm, the
`select` statement fails the enclosing function with `E.cancelled()`, as
`fail` would, where `E` is the function's error type. `E` must conform to the
predeclared interface `Cancel` (see
[8.5](08-generics.md#85-predeclared-interfaces)), as `IoError`, `runtime.Cancelled`
and `Error` do; a `select` without a `cancelled` arm in a function that has no
such error type is a compile-time error.

The operation functions are those of this table; the standard library
documentation marks each of them, and any it adds, such as readiness
operations of `std/io`, as an operation function:

| Operation | Ready when | Result |
|---|---|---|
| `task.join_op()` | the task has finished | the task's result; `join_op(move self)` moves the handle on the path of its arm only (7.2), so it may still be joined where another arm ran |
| `receiver.recv_op()` | an item is available or the ring is closed | `?T`, with `null` after the last buffered item |
| `time.after(d)` | the duration `d` has passed | `void` |
| `io` readiness operations | a file or socket is readable or writable | `void ! IoError` |

## 11.6 Data-parallel algorithms and `parallel`

Ordinary `for` is sequential. Data-parallel work uses either the structured
disjoint-chunk `parallel` statement (below) or private-result `pkg/par`
map/reduce over ordinary structured tasks. Kernel functions remain useful for
allocation-free inner computations (12).

### Disjoint-chunk `parallel` statement

```c
parallel (tile, mut dst_re in out_re.chunks(stride),
                mut dst_im in out_im.chunks(stride)) {
    fft_tile(in_re, in_im, mut dst_re, mut dst_im, tile);
}
```

`parallel` partitions one or more mutable output sequences into mathematically
disjoint chunks and runs its body synchronously for each chunk index `0..N` on
a work-stealing runtime thread pool, joining all workers before the statement
completes:

- **Chunk bindings:** Each `mut x in target.chunks(size)` partitions a mutable
  slice (`[]mut T`), `List[T]`, array (`[M]T`), or mutable sub-slice
  `target[lo..hi]` where `T: Send` and `size: i64`. The binding `x` has the
  parameter-only type `[]mut T` inside the body, covering
  `[k * size .. min((k + 1) * size, target.len()))`. Any other chunk source
  form, non-mutable target, non-`i64` size, or non-`Send` element type is
  `parallel-bad-chunk-source`.
- **Optional chunk index:** A leading `k,` binds `k: i64` to the zero-based
  chunk index (`0..num_chunks`).
- **Runtime bounds:** `size <= 0` traps with `invalid-argument`. If multiple
  chunk bindings have different chunk counts `ceil(len / size)`, the statement
  traps with `invalid-argument` before running any chunk. When `num_chunks == 0`,
  the body does not run.
- **Disjointness and overlap:** Every chunk target is a mutable operand of the
  `parallel` statement, and every enclosing variable or field path read inside
  the body is a read operand of the statement under [7.3](07-memory.md#overlap).
  Overlapping targets, or a captured outer read that overlaps a target, is
  `overlapping-arguments`.
- **Read-only `Send` captures:** The body may only read enclosing variables
  (which must be `Send`, with read slices and views qualifying when their
  elements are `Send`; otherwise `parallel-capture-not-sendable`). Mutating or
  moving an enclosing variable inside a `parallel` body is
  `parallel-mut-capture`. Only the chunk bindings `x` and local variables
  declared inside the body may be mutated.
- **Control flow:** `return`, `fail`, `try`, and `break`/`continue` targeting
  an enclosing loop are rejected inside a `parallel` body
  (`parallel-control-flow`). Loops declared inside the body may use their own
  `break` and `continue`. A `parallel` statement nested inside another
  `parallel` body executes sequentially on the current worker thread.

### Private-result `pkg/par` map and reduce

`par.map[C: Send, R: Send](range, context, callback)` returns `List[R]` in range
iteration order. Its callback is `shared fn(C, i64) R`. Context is read, not
cloned or moved; workers cannot mutate it. An ordinary struct of owned collections
can provide several related inputs without hiding a borrowed capture.

`par.reduce[C: Send, T: Plain](range, context, init, fold, combine)` takes
`shared fn(C, T, i64) T` and `shared fn(T, T) T`. Each block folds left to right
from init; adjacent block results are combined in a fixed balanced tree, with an
odd last node promoted unchanged. Init must be an identity of combine. The tree
and block partition depend only on the range, not worker count, preserving the
same floating-point grouping across worker counts.

Both APIs partition the range into blocks of at most 1024 consecutive values
and admit at most 64 block jobs at once. Every worker builds its own block result;
only the controller holds handles and collects results. Map invokes its callback
once per range value and returns results in range order, not completion order.
For an empty range, map returns an empty list and reduce returns init without
calling either callback. Stepped, reversed, inclusive and nonzero-start ranges
follow their normal iteration order.

The bound limits jobs and in-flight blocks, not result byte sizes or the final
output list. Panics and cancellation are ordinary structured-task behavior, not
a separate kernel-launch protocol. No callback receives writable controller
output slots or ancestor task/scope authority. See
[std 3](../docs/std.md#tasks-and-synchronization) for the package signatures.

## 11.7 Moving data between tasks

Data that a task hands to another is owned data, moved:

```c
struct Document { title: str; blocks: List[Block]; links: Map[str, u32]; }

let doc: Document = try parse(text);
task_scope {
    let h = spawn render(doc);         // doc is moved: constant time, no checks
    ...
}

fn render(doc: move Document) Image { ... }
```

A `List`, `Map` or `Box` moves by copying its header, whatever its size.
Data with sharing or cycles between its parts, such as a graph, is
represented with indices: nodes in a `List`, and edges as node numbers.
Such data moves like any other owned value, and can also be shared
(11.8).

## 11.8 Sharing

```c
let graph: shared Graph = share(build_graph());
let cfg: shared Config = share(try load_config(path));
```

`share(v: move T) shared T` moves a value into an immutable counted object
(7.7). Its handles can be copied to any task, since the count is atomic,
and the object is destroyed when the last handle is released, in the task
that releases it (7.8). `unshare` gives the value back, moved out when the
handle is the last one and cloned otherwise.

Nothing reached through a handle can be modified by safe code, including
nested fields and collection elements. Mutable resources belong to a controller;
workers receive immutable context and return private results, not shared output
slots. The runtime may use locks and atomics for reference counts, scheduling,
I/O coordination, cancellation and result publication. These are trusted
implementation mechanisms, not application-controlled mutable shared values.

## 11.9 Immutable sharing boundary

The synchronization APIs formerly described here are removed (11.4). Sequential
mutable calls remain valid, and owned values may move into workers and be
mutated privately. Unsafe code and C FFI can violate the safe-memory invariant
and remain explicit trust boundaries (chapter 13).

## 11.10 Blocking operations and C calls

Blocking in C or in a runtime wait blocks the calling thread. Other tasks continue on their own threads. The runtime may use a native helper to observe descriptor readiness and wake a waiting task. A call into BunnyHopper on a foreign thread attaches runtime task state for the duration of the call. It does not move the call to a different thread.

## 11.11 Memory model

Safe application memory follows the ownership and immutable-sharing rules above.
The runtime must publish completed owned results before a successful join reads
them and keep read-view storage alive until its readers finish. Runtime-internal
atomics and locks implement these obligations; no application memory-ordering
API is exposed. This is not a promise of deterministic completion order,
termination, freedom from external I/O hangs, or transactional external resources.
