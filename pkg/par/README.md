# Private-result parallel algorithms

Import `pkg/par` for bounded map and deterministic reduction over ranges.
They are ordinary structured-task functions, not special kernel launches.

`map[C: Send, R: Send](range, context, callback)` returns `List[R]` in range
iteration order. Its callback is `shared fn(C, usize) R`. Context is read for
the call, without cloning or moving it. Workers build private result lists;
the controller alone collects them. A storable context struct can hold several
related collections without storing borrowed views.

`reduce[C: Send, T: Plain](range, context, init, fold, combine)` uses
`shared fn(C, T, usize) T` and `shared fn(T, T) T`. It folds consecutive blocks
of 1024 values from init and combines adjacent block results in a balanced tree.
An odd result is promoted unchanged. Init must be an identity of combine.
Grouping never depends on worker count, including for floating-point arithmetic.

Each call admits at most 64 block jobs at once. The bound is on jobs and
in-flight blocks, not the size of variable-sized results or the final output.
Empty map returns an empty list; empty reduce returns init; neither calls its
callbacks. Stepped and reversed ranges retain their iteration order. Panics and
cancellation follow ordinary task/scope rules.

There are no writable output slots, borrowing callbacks, package-specific
compiler privileges or GPU dispatch syntax. Kernel helpers can still perform
allocation-free computations on immutable inputs or worker-private storage.
See [the library API](../../docs/std.md#tasks-and-synchronization) and
[the concurrency contract](../../spec/11-concurrency.md#116-private-result-parallel-algorithms).
