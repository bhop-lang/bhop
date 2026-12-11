# Scope-owned state with typed IDs

`pkg/state` is a prototype for components that need to work on instances by
ID without keeping references to them. `State[T]` owns its instances. Calling
`insert(move value)` transfers ownership and returns an `Id[T]`. An ID can
be stored or copied, but it does not keep the instance alive or give direct
access to it. Different parts of a program can own separate states, including
states with the same payload type.

Pass `mut state` and an ID to a helper. The helper can make several calls
without asking its caller to perform each operation:

```bhop
import "pkg/state";

fn add(numbers: mut state.State[i64], id: state.Id[i64], delta: i64) i64 ! state.LookupError {
    return try numbers.apply[i64](id, fn(n) {
        n += delta;
        return n;
    });
}
```

For immediate mutation, `edit(id) do (mut value) { ... }` runs a scoped block
in place. The block may capture surrounding locals without allocating an owned
callback. A stale or foreign ID returns `NotFound` without running the block.

Use `apply[R]` when the caller already has an owned operation or needs a result.
`apply[R]` consumes the operation and runs it once against the instance in
place. The operation gets a temporary `mut T` and returns a result by value.
Use `apply[void]` if it only needs to mutate. An ID with the wrong payload
type is a compile-time error. An ID from a different state, or for an entry
that has been removed, produces `NotFound`; the operation and its captures
are dropped without running the operation.

For `Plain` values, `state.read[T](storage, id)` returns a checked copy without
a callback. Use it when the caller needs a snapshot, not a mutable place.

Use `inspect[R](id, reader)` to read an instance without giving the reader
mutation access or constructing an owned operation. The reader is synchronous
and returns a result by value. A stale or foreign ID returns `NotFound` without
calling the reader. Use `id.eq(other)` to compare IDs; this checks the issuing
state as well as the slot and generation.

`remove(id)` returns ownership of the instance and invalidates the ID.
Reusing an internal slot does not revive an old ID, and moving a `State`
does not invalidate its IDs. Dropping a `State` destroys its remaining
instances. A later call using an ID still needs access to the state that
issued it. This package provides no global registry, retained borrow, or
cross-task request endpoint.

To run the example from the repository root:

```sh
bootstrap/build/bhopc build tests/conformance/std/state-apply.bhop -o /tmp/bhop-state
/tmp/bhop-state  # prints 18
```
