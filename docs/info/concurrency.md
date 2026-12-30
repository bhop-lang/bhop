# Concurrency, cancellation, and channels

BunnyHopper uses structured concurrency: every spawned task belongs to a `scope` and
finishes before the scope exits.

## Scopes and tasks

```c
fn run_pair(a: []u8) {
    task_scope {
        let first = spawn checksum(a);          // overlapping read loans are fine
        let second = spawn checksum(a);
        io.print("{} {}\n", first.join(), second.join());
    }
}
```

- Workers take read inputs, owned results, and `shared fn` callbacks — never
  mutable access or borrowing `fn` closures.
- `Send` data contains no `Task` or `Scope` authority. Worker inputs/results,
  `share`, and stored captures require `Send`.
- `spawn (s) f()` targets a named `Scope` parameter; `spawn (stack = n) f()`
  sets a custom stack size.
- Cancellation: `s.cancel()`, `s.is_cancelled()`, and `fail_fast` scopes with
  `s.first_error()` (`bhopc info Scope`, `bhopc info Task`).

## Streaming and data parallelism

- **SPSC channels**: `sync.spsc[T](cap)` returns owned `(Sender[T], Receiver[T])`
  endpoints (`bhopc info std/sync`).
- **`select`**: multiplexes `sync.Op[T]` values such as `task.join_op()` and
  `rx.recv_op()`.
- **Data-parallel helpers**:
  - `par.map[C, R](range, ctx, pure fn(c, i) => r)` (`bhopc info pkg/par`).
  - `parallel (k, mut dst in out.chunks(n)) { ... }` writes disjoint chunks in
    parallel with read-only outer captures.
- Full specification: [spec/11-concurrency.md](../../spec/11-concurrency.md).
