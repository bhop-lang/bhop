# Projected Core-O: proof boundary

The self-hosted compiler implements §7.10's projected loans using §7.3
overlap and lexical duration. The bootstrap checker has not been migrated.
In the model `Place.root` names an owning slot, **not** the variable holding
a reference. Comparing two unresolved source paths would be unsound.

The self-hosted checker represents these relationships as edges to earlier
bindings. A reborrow reserves a path through its parent while that parent's
own reservation remains active. A returned scoped value conservatively
reserves its borrowed receiver and scoped arguments. KIR copies overlapping
a live read loan carry `keep_owner` so last-use elision cannot invalidate the
reference. This is an implementation strategy, not a verified translation
from the compiler to the model.

## What the Lean development establishes

All module names below are under `formal/lean/BunnyHopper/CoreO/`.

| Question | Mechanized result |
| --- | --- |
| Which writes conflict? | `Places.lean`: `overlap_iff` is prefix comparability after erasing index values. `Loans.lean`: `permits_root_read/write` agree with the whole-slot checker; `protects_ancestor` includes buffer replacement and owner destruction. |
| Can a sibling write invalidate a borrow? | `ProjectedStore.lean`: `disjoint_write` preserves the exact lookup under subtree replacement. `frame_write` also preserves the identity of the handle at an intermediate shared edge. `write_through` proves progress and readback for live exclusive targets. |
| Can an aggregate hold conflicting permissions? | `Projected.lean`: `capture_valid` checks fields in order against prior fields and outer loans. `capture_pop` restores the outer stack exactly. Reference fields are fixed bindings, separate from ordinary writable data. No constructor of `Obj` stores a scoped reference. |
| Does checking suffice over nested blocks? | `ProjectedBlock.lean`: `block_sound` proves progress and preservation for `check` versus `run`. `projected_e2e_sound` excludes `stuck` from empty permissions. A failed **fresh** lookup can trap (including absent, out-of-bounds or malformed projections); a lost captured target is **not** a trap and is ruled out. `run` has no loan checks. |
| Can a read reborrow see a change? | `ReadStability.lean`: `read_stable` and `read_reborrow_stable` preserve the exact referent across successful execution, including reference-index shifts under nested scopes. A same-target reborrow uses its parent's capability under a new name, not a second loan. |
| Are borrowed handles retained or mutable? | `Shared.lean`: borrow-only execution preserves the frame and its counts. `Valid.shared_live` witnesses a strong owner at the first shared edge. `shared_read_only` in `ProjectedStore.lean` forbids writes through it. `loan_blocks_transfer` rules out a destructive last use of any borrowed ancestor. |
| What about another handle to the same address? | `HandleAccounting.lean`: `put_balance` gives the exact incoming/outgoing count equation for every address. `release_alias` shows that a permitted release of a second handle removes one count but leaves a positive count and all loans valid. |
| What crosses a call boundary? | `ProjectedCall.lean`: a fresh reservation covers the receiver and **every** flattened scoped input field, not ordinary arguments. `reserve_storeOk` extends the existing typed `StoreOk` at acquisition without weakening `AllValsOk`. `input_outlives` locates each initialized owner in the earlier stack. `forwarded_live` proves liveness of a selected input after a checked continuation. |

## From named projections to concrete updates

`Bridge.named_sound` composes three results. Start with a typed `StoreOk`
caller, a matching frame, valid outer permissions, and a reachable counted
heap covering the frame's strong handles. Given successful `Forwarding.compile`
and `Bridge.prepare`, either a fresh projection traps or
execution agrees with the concrete heap updates. The post-state satisfies
`StoreOk`, the original permissions are valid again, and the same counted
heap backs every shared edge. `ProjectedExamples.lean` instantiates this
result with a receiver-derived write and rules out the trap branch.

- **HeapView.lean.** `Models` relates initialized slots to projected objects.
  `Target.put_image` uses unique ownership to prove that writing an integer
  cell through pairs and present optionals commutes with tree replacement.
  `write_ref` preserves recursive `AllValsOk`. `move_root` transfers the
  owner's distinct heap footprint. `exit_scope` uses the real reverse-order
  `popDepth` and preserves observations of surviving slots. Popped indices
  may still contain stale tree data; a typed lookup is required.
- **Counted.lean.** The transition system counts roots plus handles inside
  live immutable payloads. Allocation consumes existing handles, copying
  needs a source, and final release queues all payload handles for destruction.
  `loan_backed` checks every shared edge, not just the first one. `copy_frame`
  and `release_frame` relate projected updates to actual count changes.
  Fresh, immutable allocation makes the reachable graph acyclic. `drain_exact`
  constructs a finite sequence retiring every live allocation exactly once,
  even when freeing a parent grows the queue. This is sequential, with no
  address reuse; it does not model atomic memory order or generated code.
- **Forwarding.lean.** For already-live inputs, `origin` resolves a result
  binding to a receiver or scoped input plus a suffix, without increasing its
  access mode. `suspended` excludes parent names; `compile` checks projected
  results against each other, not against their own parked parents. All
  outer loans still restrict owner writes. `sound` restores them on success.
  This is conservative: the continuation can name only the result fields.

## Limits of the compiler evidence

The original `coreO_e2e_sound` still covers the original syntax. The combined
proof is for straight-line reads and `Box[int]` writes, not arbitrary incoming
objects. `Bridge.prepare` derives `Bridge.Typed` from the actual entry slot
layout, including optional presence and box addresses; this is a runtime
resolution model, not the original static type checker. `Forwarding.compile`
consumes binding IDs,
argument classifications and paths, not a parsed function body. A compiler
translation must justify those inputs, preserve permission modes, and route
handle creation and release through the checked ownership transitions. In
particular, unrestricted `Block.replace` is not a typed allocation operation.
No claim is made about retain instructions emitted by either backend.

## Differential gate (opt-in)

```sh
make lean
python3 tools/formal/diff_oracle.py --suite projected --verbose
python3 tools/formal/diff_oracle.py --suite projected --bhopc build/bhopc --no-sanitize --verbose
```

`make lean` includes `ProjectedExamples.lean`. `--suite core-o` still tests
only the original whole-slot calculus; `all` does not include `projected`.
The fixed cases under `tools/formal/fixtures/projected/` use the conformance
format but live outside the normative suite. Run them with `tests/run.py`
for the source-only contract. `diff_oracle.py` also checks each inline
`// model:` against the expected verdict and output **before** comparing
with `bhopc check`. A negative requires the exact diagnostic, including
location and multiplicity. A rejection at an earlier valid borrow is not
agreement. Only mutual accepts run, up to `--sanitize-limit` (default 15),
including the expected bounds panic. Any discrepancy exits nonzero.

### Oracle protocol

Join a fixture's model lines with spaces to obtain one command for
`formal/lean/.lake/build/bin/bhop_oracle`:

```text
(projected ((mut (fields 7 9))) () (scope ((ro (0 (field 0)))) (set (0 (field 1)) 8)) ((0 (field 0)) (0 (field 1))))
```

This returns `OK 7 8`. The four arguments are:

1. Ordered roots `(ro|mut object)`. Objects are integers, `(fields ...)`,
   `(buffer ...)`, `(box object)`, `(some object)`, `(none)` or `(handle i)`.
2. Immutable pool payloads. Indices start at zero; a payload may only
   reference earlier entries. This is a lookup pool, not a counted trace.
3. A `Block` or named `forward` command. Places are `(root projection...)`;
   projections are `(field i)`, `(element i)`, `box`, `shared`, `unwrap`.
   `(scope ((mode place) ...) body)` pushes loans, most recent at index 0.
   `(seq ...)`, `(read i)`, `(write i integer)`, `(set place object)` and
   `(reborrow i mode body)` use `Projected.check` and `run`. For distinct
   parent/child names, `(forward inputs args results body)` uses `capture`
   and `Forwarding.compile` before `run`. Inputs are `(id (mode place))`,
   arguments `(receiver id)`, `(scoped id ...)` or `ordinary`, results
   `(newId sourceId mode projection...)`. Its straight-line continuation
   uses names instead of stack indices. See `return-receiver.bhop`.
4. Scalar **final frame** places, in output order. These are not a trace
   of intermediate reads. `REJECT` is static; `TRAP` is an accepted fresh
   projection failure. `STUCK`, `PARSE_ERROR` and `BAD_OBSERVATION` are never
   valid fixture expectations.

The pairing is handwritten. A move or potential buffer growth is modeled by
its exclusive replacement requirement, not by executing a move or allocator.
`shared-index` starts after the successful pattern binding. No reference-field
assignment exists in `Block`; keep testing that source restriction directly
with `tests/conformance/07-memory/lexical-scoped-reassign.bhop`.

### Pre-change baseline (25 pairs)

| Binary | Accepted and ran | Exact rejects | Over-accepts | Over-rejects | Wrong diagnostics |
| --- | ---: | ---: | ---: | ---: | ---: |
| `bootstrap/build/bhopc` (sanitized) | 5 | 7 | 2 | 7 | 4 |
| `build/bhopc` (native) | 12 | 11 | 2 | 0 | 0 |

Bootstrap permits writing through a parent during a read reborrow, both
before and after the child's last read (`reborrow-live`, `reborrow-frozen`).
Before migration, native permitted reading the parent of an exclusive
projected child (`reborrow-suspended`) and an exclusive borrow through
`shared` (`shared-mut`). The self-hosted compiler now matches all 25 pairs:
12 accepted and executed, 13 rejected with the expected diagnostics. This
is not an allowlist or a proof of compiler correctness.
