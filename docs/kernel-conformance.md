# Kernel conformance and assurance

Section 12.2 defines the source subset and overflow modes. Section 12.5 defines
logical tile operations, collective participation and single-lane CPU behavior.
Sections 12.3, 12.4 and 12.6 leave the device capability, launch and numeric
contracts incomplete. Record tests of the Metal and PTX package ABIs as
implementation contracts. A disagreement outside the specified common subset
needs a design decision before it becomes a language conformance expectation.

| Obligation | Evidence in this tree | Next discriminating test or proof |
|---|---|---|
| Kernel admissibility is preserved through calls | Chapter 12 negative cases cover types, forbidden effects, closures, recursion and specialization limits | Pair each restriction with a legal neighbor, then move each operation through a generic helper and specialized callback. Assert the diagnostic slug on rejection. |
| A legal scalar program preserves its value | The driver runs one shared kernel with direct C and native calls and actual Metal and PTX dispatch when available. Python unbounded integers compute the expected u32 results modulo 2³². All 129 lanes are checked, including the two past the logical input end. | Cross signedness and width with boundary operands and caller overflow mode. Test traps in separate processes. Require an explicit capability error when a target cannot lower the operation. |
| Tile addressing preserves matrix coordinates | Chapter 12 exhausts the 81 rectangular extents of an 8×8 transposed load with distinct input/output strides. Exact values distinguish transpose and padding errors. Canaries check output row gaps. The tile driver also exercises overflowing strides. | Run the Lean tile corpus on each device runner. It checks rectangular transposes, padding, logical bindings shorter than the allocation, and destination canaries. |
| Collective results respect participation | The portable driver exercises divergence, barriers, shared storage, multidimensional groups and partial reductions. Its executable assertions use Metal. Its PTX instruction checks inspect emission. | Launch those cases on CUDA. Compute each expected prefix and reduction from the live coordinates. Cover widths 1, W−1, W, W+1 and two groups with different data. For CPU use the specified single-lane result. |
| Subgroup-uniform control and operands suffice for cooperative tiles | Lean module `BunnyHopper.KernelUniform` models workgroup/subgroup uniformity against multi-lane semantics (`checkExpr_sg_sound`, `checkExpr_wg_sound`, `checkProg_trace_sound`) covering constants, geometry, joins, broadcasts, and separated slice descriptor/element taint. `tools/formal/diff_kernel_oracle.py` differentially validates `bhopc check` against the compiled Lean oracle (`bhop_oracle`) on targeted and fuzzed programs. | Use the portable driver’s KIR diagnostics for helpers, back-edges and early returns. Extend the proof to a helper summary when a case requires it. |
| Tile range checks cover every touched address | Lean module `BunnyHopper.KernelTile` proves `rectangleFits` (natural-number equivalence), `transferFitsU64_iff_pointwise` (fixed-width 64-bit unsigned overflow, empty rectangles, and transpose), and `transferFitsSplit32_eq` (equivalence of Metal's division-free 32-bit split formula). `tools/formal/diff_kernel_oracle.py` differentially checks `bhop_oracle` against CPU calls and explicit device dispatch across 8×8, 8×16, and 16×8 transfers. | Require each device mode on its hardware runner. |

## Running the checks

Run these commands from the worktree root.

```sh
make test-driver PATTERN='kernel-oracle-*'
BHOP_REQUIRE_KERNEL_DEVICE=metal make test-driver PATTERN=kernel-oracle-metal
BHOP_REQUIRE_KERNEL_DEVICE=ptx make test-driver PATTERN=kernel-oracle-ptx
make test-driver PATTERN='kernel-broadcast-*'
make conformance PATTERN='tests/conformance/12-kernels/*' TEST_ARGS='--backend=c'
make conformance PATTERN='tests/conformance/12-kernels/*' TEST_ARGS='--backend=native'
make lean
python3 tools/formal/diff_kernel_oracle.py
# Each device mode requires its hardware.
python3 tools/formal/diff_kernel_oracle.py --only tile --backends metal
python3 tools/formal/diff_kernel_oracle.py --only tile --backends ptx
```

Use the required-device commands on the corresponding hardware. A default skip
records that execution evidence is missing. For floating-point comparisons,
use exact representable inputs for addressing and data movement. For reductions
with unspecified order, derive an error bound for the input family and require
the result to satisfy it, including explicit treatment of exceptional values.

The participation theorem observes workgroup barrier sites and subgroup tile
sites with operands in two projections of a structured, terminating program.
Each broadcast site receives a snapshot of active peer payloads. Tile stores
emit events. Shared-memory publication, loop termination, and recovery from
lane-local failures require separate execution contracts. The portable driver
exercises production control flow beyond this fragment.

For failed loads the tile harness checks that staged host outputs retain their
canaries. For failed bounded stores it downloads the resident destination and
checks the entire backing allocation. Resident device memory has no general
rollback guarantee. Metal exposes a command execution error; PTX exposes
IndexOutOfBounds. The CPU runner requires the index-out-of-bounds panic slug.

## Three kernel semantics checks

* **Specialization (§12.2).** `KernelSpecialize.specialization_domain` characterizes the admitted i32 expression fragment. `captured_call_sound` preserves the value or overflow trap across resolved kernel/poly helper calls and one kernel-written callback with an immutable scalar capture. It quantifies over all i32 arguments and captures. The source evaluator calls the closure; specialized code has only explicit arithmetic modes and value bindings. The model uses Core-T’s i32 type and assumes a finite resolved call tree. Name resolution, aliasing and generic inference remain front-end obligations. The differential checks actual instance IDs in KIR and runs both overflow modes and the captured callback on C and native.
* **Singleton (§12.5).** `KernelWorkgroup.singleton_program` specializes one full one-dimensional subgroup of u32 lanes to physical width one. It covers finite compositions of geometry queries, reductions, broadcast, count, prefix count and barrier on initialized values. CPU calls check singleton geometry. A one-invocation device launch checks observable collective results. A separate 128-invocation launch checks the actual geometry and uniqueness of subgroup/lane coordinates.
* **Handoff (§12.5–6).** `KernelWorkgroup.handoff` proves visibility for one initialized cell, one writer, one reader and one barrier across every reachable schedule of the modeled protocol. Its progress lemma and decreasing step count exclude an internal protocol deadlock on the successful path. The device fixture transfers a nonzero value from invocation 0 to invocation 97. A separate failing launch checks that a subgroup reporting a bounds failure before a workgroup barrier does not strand a peer subgroup or publish staged outputs. The proof assumes barrier release publishes the pending write; hardware dispatch checks this assumption. It gives no general GPU scheduling, race-freedom or driver liveness theorem.

From the worktree root after `make compiler` and `make lean`:

```sh
python3 tools/formal/diff_kernel_oracle.py --only calls
python3 tools/formal/diff_kernel_oracle.py --only workgroup
python3 tools/formal/diff_kernel_oracle.py --only workgroup --backends metal
python3 tools/formal/diff_kernel_oracle.py --only workgroup --backends ptx
```
