# Extended collections

`pkg/collections` provides `SortedMap`, `SortedSet`, `PriorityQueue`, `SlotPool`,
`Slab` with generation-checked keys, and `Graph` with graph-local node IDs.
Import `"pkg/collections"`; the former `std/collections` path is removed.
The API contracts remain in [docs/std.md, section 3](../../docs/std.md).

These are ordinary package types. They use public std APIs, and their block
methods provide iteration without compiler recognition of their names.
Queues, slot pools, and slabs have structural zero values, each empty. Sorted maps and
sets must be constructed explicitly: their payload-enum root has no zero
value. This preserves the former `take` and zeroed-array restrictions without
package-specific compiler exceptions.

Sorted collections compare with `Ord`, maintain ascending iteration order,
and destroy entries from greatest to least. Map entries drop the value before
the key. A stale slab key remains stale when a slot is reused; stale access
uses the public caller-tracked `runtime.invalid_argument` boundary.

## Directed graphs

`Graph[T]` owns node payloads and directed edges. Start with `Graph[T].new()`
or the empty zero value. Use `Graph[T].with_capacity(n)` to reserve space for
n nodes. `insert(move value)` returns a copyable, hashable `NodeId`. IDs survive
graph moves. A removed ID stays stale after slot reuse. An ID issued by
another graph always fails lookup.

- `len()` and `edge_count()` report the current node and edge counts.
- `contains(id)`, `with(id) do (value) { ... }`, and
  `update(id) do (mut value) { ... }` report whether the node exists.
- `connect(src, dst)` and `disconnect(src, dst)` return true exactly when
  they change the graph. Both endpoints must belong to this graph. Self-loops
  are allowed. Each ordered pair can have one edge.
- `neighbors(id)` visits outgoing IDs and `predecessors(id)` visits incoming
  IDs. Missing IDs visit none. `for (id, value in graph)` visits live nodes.
  Traversal order is unspecified.
- `remove(id)` returns the owned payload or `null`. It removes every incident
  edge, including a self-loop, before returning.

Storage uses a slab plus two adjacency lists per node. Node lookup takes
constant time. Edge insertion checks for duplicates by scanning the shorter
of the source's outgoing list and the destination's incoming list.
Disconnect searches the same shorter list. Each adjacency entry stores the
peer's slab index and its position in the opposite list (two 32-bit words).
Removing an entry swaps in the tail and repairs its reciprocal position in
constant time. Removing a node therefore takes time proportional to its
own incident edges, even when its neighbors have much higher degree.
Traversal reconstructs each public node ID with its current generation.

## SlotPool

`SlotPool[T]` owns values in numbered slots. Insert returns a `u32` index;
removing an entry returns its value without changing any other entry's index.
The next insertion reuses the most recently freed slot, if any. Use a pool
when one component controls all uses of the indices—for example, a planner
that removes a node's graph links before recycling its slot.

An index is valid only in the pool that issued it and only until removal.
An empty or out-of-range slot is rejected, but **an old index can name a new
value after reuse**. The pool cannot detect an index passed to the wrong pool
either. Use `Slab` when a caller may retain a key after removal and stale
lookups must fail, or [`State`](../state/README.md) when IDs also need to be
checked against the issuing store.

| Operation | Behavior |
|---|---|
| `SlotPool[T].new()` | Empty pool, equivalent to the zero value |
| `SlotPool[T].with_capacity(n)` | Empty pool with room for `n` slots and their free-list entries |
| `pool.len()` | Number of live values |
| `pool.insert(move value)` | Takes ownership and returns a slot index |
| `pool.remove(id)` | Moves out the value and frees the slot; returns `null` for a missing slot |
| `pool.with(id) do (value) { ... }` | Reads the value in a scoped block |
| `pool.update(id) do (mut value) { ... }` | Mutates the value in a scoped block |
| `collections.slot_read[T](pool, id)` | Copies a `Plain` value; returns `null` for a missing slot |

`with` and `update` report whether they ran the block; neither calls it for a
missing slot. Slots start at zero. The pool supports at most `2^32 - 1` slots;
capacity requests or growth beyond that limit panic.
