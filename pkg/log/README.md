# pkg/log

This package separates immutable record-building context from controller-owned
output. Import `pkg/log`; it is not part of the standard library.

```c
import "std/io";
import "pkg/log";

pub fn main() {
    let backend: Box[dyn log.Backend] = Box[log.Text[io.Stdout]].new(
        log.Text[io.Stdout].new(io.stdout(), .{ time = false }));
    var logger = log.Logger.new("api", .Info, backend);
    logger.info("ready: {}", 3);
    let context = logger.context().with[str]("request_id", "r-17");
    if let (event = context.at(.Warn)) {
        logger.submit(event.record("slow request"));
    }
    logger.flush();
}
```

A controller owns `Logger`, its routes and their `Box[dyn Backend]` values.
Output, reconfiguration and flushing require mutable access. A backend owns its
ordinary mutable sink or batch; there is no mutex, shared logger, global default,
or implicit mailbox.

Workers receive read-only or shared immutable `Context` snapshots, build private
`Event`s, and return owned `Record`s alongside their results. The controller
explicitly submits the records and flushes. For live logs, a worker can send owned records over a caller-supplied
SPSC stream for the controller to submit. A snapshot's
level does not track later controller changes, and submission filters again using
the controller's current level.

Fields are encoded when attached. Disabled logger methods evaluate arguments
normally but do not format them. Optional chaining after a disabled `at` skips
its remaining arguments. Backend delivery and flushing run as cleanup code, so
cancellation does not suppress them. External resources can alias across
controllers; this is not a transactional or cross-controller line-atomicity API.

See [the complete contract](../../docs/std.md#10-logging) and the runnable
[nested-controller sample](../../samples/hierarchical-concurrency.bhop).
`JsonLines` uses `pkg/json/text` without importing the complete JSON codec.
Generated clone/format methods for Record, Field and Value live in
`log_derived.bhop`; Record.format selects the datetime presentation profile.
Regenerate derived methods with `python3 tools/derive/derive.py pkg/log/log.bhop`.
