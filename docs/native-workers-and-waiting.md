# Native workers and waitable results

A controller needs to answer new requests while a database query blocks. Give the database connection to a long-lived operating-system thread. Submitting an owned `once fn` queues one call. The worker supplies the connection when invoking it. Only sendable request data and results cross the boundary. A blocked worker delays its next call, not the controller.

For example, the worker looks up an account, uses its plan ID to fetch a grace period, then uses the account ID and grace period to query overdue invoices. These are ordinary blocking function calls. Intermediate values stay on the native stack. A missing custom plan can be handled at the second lookup; other failures propagate to the caller. No callbacks between queries or implicit suspension are needed.

## Waiting for the answer

Successful submission queues the work and returns a one-shot result handle. Admission errors such as a closed queue are immediate; a database error belongs to the eventual result. The controller waits on that handle alongside its inbox and shutdown source. Waiting does not start work or execute user code.

Readiness persists until the result is taken. Finishing before registration cannot lose a wakeup. Selecting one ready input leaves the others ready. Taking transfers the result exactly once. Dropping the handle abandons the answer, not the database operation. The abandoned result must be destroyed once, whichever side finishes first.

## Scope and validation

Native threads are the only execution contexts. Remove the user-space thread scheduler while preserving structured task lifetimes. Worker submission remains a proposal. No async syntax, hidden scheduler or automatic cancellation is proposed. Queue capacity, shutdown policy and notification primitives remain open.

Test a result completed before registration, two simultaneously ready sources, submission to a closed queue, and abandonment before and after completion. A blocked worker must not prevent its controller from receiving a shutdown request.

## One typed collection for I/O and results

A controller can already use expression-form `select` with a `wait.WaitSet[T]`
of timers and readable files or pipes (spec 11.5). A timer owns an event;
a read watch owns a duplicate descriptor and a mapper that produces an event. Waiting returns one event, which ordinary `match` can
dispatch. Several registrations can produce the same variant and carry
different request IDs. A timeout applies to this call, not to the lifetime
of any registration. The original arm-based select statement remains available.

The next sources are proposals. A result registration would take a pending
handle and a `once fn` that maps its result to the event type. The next integration challenge is waking the same waiter
for a completed result and a descriptor without losing either notification;
only the selected source may commit, and its mapper must run after teardown.
A direct single-source form should not allocate a set. If it consumes a
handle, a timeout or cancellation that returns control must return the handle.

### Collecting a batch every 100 milliseconds

Keep the tick on a separate set from the socket registrations so arriving
bytes do not wake the controller early. At the tick, take an owned batch:

```kee
ticks.add_timer(time.now().add(100 * time.MILLISECOND), 1);
_ = try select(mut ticks);
let batch = try sockets.take_ready();
```

A `wait.WaitSet[ConnectionId]` produces a `List[ConnectionId]`, not a list of
open connections. To hand sockets to workers, the controller can use the
IDs to move their owners out of its connection table. Keep a watch out of
the set until the worker returns the connection if only one worker should
read it. Watches report readiness; they do not reserve buffered bytes.
For a fixed cadence, advance an absolute tick deadline rather than starting
a fresh 100 ms after each handoff. One-shot timers must be re-registered.

Each read set has a lazy native poll queue. Adding a watch registers it
once; the controller can wait on the queue itself, or drain it in batches
without sleeping. Linux and macOS keep idle sockets registered with the
kernel. Windows indexes registrations by descriptor and checks sockets in
batches of 64 with WSAPoll. When a socket-only queue fits in one batch,
Windows waits in WSAPoll so incoming traffic wakes the controller. Each
wait requests at most 5 ms before checking scope cancellation again. Larger
queues and mixed socket/pipe queues use periodic readiness checks, which
can visit every idle socket and pipe in the set. Timers use a minimum
deadline heap. For a Linux scale check, build the `select-ready-batch`
conformance fixture with its `shim.c` and run it with
`BHOP_TEST_50K_SOCKETS=1` and a soft descriptor limit of at least 100,010.
