# Native optimization interactions

Snapshot at `e07bb11`, native `--opt=3`. The useful unit of comparison is a
chain: expose a fact, prove where it holds, eliminate work, and check what the
next consumer actually sees. Pass names and total instruction counts alone
are poor indicators of what to port.

## A worked example: four accesses, one parent frame

`pkg/json/decoder.bhop`, `Decoder.close` inlines `mark`. After popping the
current frame, `mark` guards `n > 0` and reads four fields of `frames[n-1]`.
Both compilers emit one large copy loop for the pop. The difference below is
**after** that loop, on the nonempty parent path. Counts are static ARM64
instructions, not samples. They exclude the pop, depth and position updates.

| Pipeline | Underflow branches | Bounds branches | Address MADDs |
|---|---:|---:|---:|
| Bootstrap | 0 | 0 | 1 |
| Without `lir_opt_prove` | 0 | 4 | 1 |
| Without `lir_opt_prove` and `lir_ssa_range_and_gvn` | 4 | 4 | 4 |
| Without local CSE and `lir_ssa_range_and_gvn` | 0 | 0 | 4 |
| Self-hosted | 4 | 4 | 4 |

These are **function-scoped** removals in bootstrap. All eight combinations
of the three switches passed the typed and dynamic record checksums. The
control disassembled identically to the reference. A separate global removal
of local CSE crashed the diagnostic executable; it is not evidence about the
normal compiler and is excluded here.

The last bootstrap variant demonstrates the distinction between proving the
index safe and actually sharing the address. Conversely, removing only the
first proof pass makes bounds checks return but leaves one address. This is
not a case for adding an ARM64 peephole that guesses two loads are equal.

## Where facts are created and consumed

### KIR: ownership, destinations and inlining

* Bootstrap `bootstrap/src/kir_opt.c` runs last-use conversion, forward drop
  state analysis, local retain/drop elimination and destination propagation.
  A proven move can make a drop flag false; removing the drop can make the
  flag stores dead. `kir_dest_prop_body` rebuilds def/use, escape and predecessor
  facts for up to 16 rounds. After bottom-up inlining it revisits ownership,
  destinations and tagged unwraps, with CFG cleanup and another destination
  pass. Concurrency constrains flag removal and CFG simplification.
* Self-hosted `pkg/compiler/kir_lower.bhop` calls `kir_mark_last_use_moves`
  before `backend.bhop` elaborates flow. `kir_opt.bhop` simplifies before
  computing summaries, specializes and devirtualizes while inlining, then
  folds tagged unwraps, redirects adjacent and single-predecessor call results,
  simplifies the CFG and updates summaries. Interprocedural constant
  propagation can simplify more branches. This is not a second ownership
  analysis. Re-elaborating drops on an already elaborated body is not an
  equivalent transformation. Preserve sibling views, aliases and cleanup on
  exceptional exits when changing ownership.

### LIR: two opportunities to collect dead work

* Bootstrap `bootstrap/src/lir_opt.c` threads branches, eliminates unread
  reachable slot stores, merges blocks and redirects return buffers. Scalar
  replacement exposes tags, so it threads again and recomputes reachable
  reads. Scalar SSA, proofs and local CSE precede the late `lir_opt_mem.c`
  merge and subrange forwarding. A second SSA region handles ranges and GVN
  before phi destruction. Mark-and-sweep starts at effects, traps and
  terminators; boolean threading can then kill more stores. Merging diamonds
  triggers another access scan and CSE. A new CFG can invalidate predecessor,
  dominance and use information even if no value was rewritten directly.
* Self-hosted `pkg/compiler/lir_pipeline.bhop` advanced mode does early
  forwarding and scalar replacement, then shares SSA across SCCP, GVN,
  ranges, SCCP and GVN. `lir_ssa_region.bhop` rebuilds graph facts after
  SCCP and runs `cleanup_ssa` after the first or a changed transform. This
  already collects dead cycles from roots. After SSA destruction it coalesces
  copies, simplifies CFG, hoists invariants, does local CSE (including
  write-only slot elimination), propagates and runs late rewrites. The late
  entry-payload proof simplifies the CFG before forwarding. Final mutable
  DCE uses recomputed use counts for up to 16 rounds, then layout. This is
  different from SSA cleanup: it can peel dead leaves but not a self-sustaining
  cycle. Neither an unconditional second SSA region nor another whole-pipeline
  iteration follows from that difference.

### Self-hosted SSA: load availability versus motion

Ranges and load PRE build the same `SsaMemory` snapshot on their respective
SSA revisions. `prev` links dominating accesses, including reads. `version`
skips reads and names the last write, barrier or join. For a join, follow
predecessor exit versions back to the immediate dominator's exit. Every
path, including backedges, must be clean for the requested bytes. Disjoint
writes can pass; unknown aliases, barriers or exhausted work lose the proof.
Only a dominating matching read or an exact full-width store supplies a value.
A query visits at most 512 nodes, subject to `max_memory_work` per snapshot.

Ranges can replace a load by a copy without changing memory. PRE queries
individual predecessor exits and preserves the original result name with a
phi. It can insert a missing read only on a live, single-successor edge and
never before a retained load or another possible trap. A predecessor slot
alone is not evidence of an edge: folded branches keep their phi slots until
SCCP repairs them. Neither snapshot survives cleanup or CFG restructuring.

### Self-hosted SSA: loop facts and placement

`SsaFacts` owns a lazy `SsaLoops` forest for the phi-aligned CFG. Value
cleanup and pending edge folds preserve it. SCCP graph repair and successful
jump threading invalidate it. Reverse dominator order lets each outer loop
contract already-discovered inner loops; subtree intervals represent
membership without a block set per header. Dominated exit tails are not
members. Irreducible cycles can remain inside a natural loop, so element
growth proofs still check acyclicity after accounting for bounded children.

Induction reads the entry phi slot, not the first predecessor visited.
`ssa_unit_step` recognizes an update, not termination: a narrow update must
fit before and after the step, and trip bounds require evidence on every
latch. A self-edge predicate says nothing about another latch.

At a loop header, load PRE can move a read to the end of the unique outside
predecessor only if its live successor is exactly the header. The address
must be available there, the read must precede any retained fault or effect,
and the header memory join must be transparent for its bytes on every path.
This preserves first-iteration fault order, including zero-trip loops. The
original SSA name moves with the read. Count this as `loop_loads_moved`,
not `gvn_reused`. No body-only read is speculated onto the entry path.

### Self-hosted SSA: facts at a use

`scalar_edge` decodes the condition that actually holds on a transfer. SCCP
can project a literal onto a single executable phi input without changing the
lattice value at other uses. The literal must follow from the edge and an
immutable definition: consulting another evolving SCCP value would require
another scheduling dependency. Range transfer, phi hulls and loop nonzero
proofs use the same decoder.

The range walk inherits predicates from the immediate dominator and adds a
guard only on single-predecessor entry. For a pair of SSA values, equality
and the four possible combinations of signed and unsigned order form five
outcomes. Intersect the outcomes allowed by matching guards and unsigned
slack facts. A bounded lookup can lose precision but never exclude a real
outcome. `ICmp`, `Select` and `BrCond` ask the same question after operand
canonicalization, including substitutions proven by the memory graph. A
known select becomes a copy; cleanup must still retain checked producers of
the unchosen value.

### Native code: consume proofs before losing them

* Bootstrap `lir_liveness.c`, `arm64_regalloc.c` and `arm64_emit.c` use
  liveness, coalescing, use counts and lookahead to avoid moves and fuse
  producers. Late LIR sinks a single-use comparison to its select so flags
  can replace a materialized boolean. The x86 emitter also uses dying-source
  hints to satisfy two-address constraints.
* Self-hosted `regalloc.bhop` computes backward liveness and call crossings
  and prefers dying sources. `aot.bhop` tracks slot origins, colors stack
  storage and uses local def/use information to skip producers consumed by
  fused ARM64 addresses, shifts and multiply-adds. Scheduling runs on emitted
  regions. Both native `Select` implementations already carry comparison
  operands and emit CMP with CSEL or CMOV. Do not copy the bootstrap sinking
  pass for that representation. Check AOT, not the separate JIT emitters.

### Native addresses: identity, availability and encoding

The advanced native pipeline legalizes addresses after load PRE, before
phi destruction. `SsaFacts` can reuse PRE's address snapshot if the SSA
revision is unchanged. Value cleanup, renaming or graph repair invalidates
it. A memory identity is not always an operand: two `SlotAddr` definitions
can name the same bytes without dominating one another. Keep slot placement
with the frame machinery. For ordinary pointers, substitute a dominating
base only when the immediate producer is a single-use full-width `Add` and
the combined displacement is encodable. Preserve checked operations.

ARM64 folding and scalar emission both use `a64_mem_immediate`. Prefer
unsigned imm12 scaled by access size, then signed imm9 in bytes. For an
eight-byte transfer, +32760 is directly encodable but +4095 is not. Test
again after adding a rematerialized frame offset. x86-64 accepts signed
disp32. These decisions are independent of SIMD enablement and ALU immediates.

## Removal experiment: competing ways to avoid a copy

Same `tools/bench/json_codec` source, 4,000 records, Darwin ARM64. Switches
were applied to private compiler copies, not timed programs. K disables
bootstrap `kir_dest_prop_body` or self-hosted `kir_dest_prop_and_move_body`;
E disables bootstrap `lir_opt_mem_sret_sroa` or self-hosted `opt_early_mem`
(not SROA); L disables bootstrap `lir_opt_mem_post_cse_memcpy` or self-hosted
entry-payload threading and the two immediately following forwarders. The
switches group related work, **not equivalent implementations**.

Median paired percent change in decode time versus each compiler's own
control; positive is slower. Two warmups, 16 measured rounds, shuffled order
then its reverse, 24 typed or 15 dynamic decodes per process. Compared
`otool -tv` control output against the corresponding reference, checked
emitted JSON against input and bytes against control, then verified checksums
and zero output bytes each run. Separate matrices; do not subtract columns
to predict a port's benefit.

| Disabled | Bootstrap typed | Bootstrap dynamic | Self typed | Self dynamic |
|---|---:|---:|---:|---:|
| K | 3.05 | 3.77 | 3.29 | 5.69 |
| E | 6.72 | 0.18 | -0.52 | 0.59 |
| L | 2.33 | 2.55 | 5.34 | 4.90 |
| K + E | 13.14 | 5.04 | 2.57 | 5.74 |
| K + L | 5.93 | 11.37 | 7.94 | 10.80 |
| E + L | 12.18 | 8.30 | 5.14 | 6.33 |
| K + E + L | 25.11 | 23.38 | 7.32 | 12.31 |

For bootstrap `close`, K removal increases input LIR copies from 5 to 9.
With E and L both enabled either input ends with one 136-byte copy. Without
K **and** E, L still takes four copies down to one. Without all three, four
copy loops reach ARM64. Self-hosted `close` goes from three copies to one
in the late group alone. Repeating self-hosted destination propagation after
CFG cleanup did not change `close` or `read_model` copy counts or improve
timings (+0.47% typed, +0.31% dynamic). Do not retain that replay.

In `read_model[Value]`, self-hosted emits 19 paired-load copy loops versus
24 in bootstrap (count LDP/STP loops with a backedge to the load). They have
different strides and execution frequencies. Inlining also changes the set
of functions. Static copy counts do not explain the whole timing gap.

## Guarded-index experiment

Target the guarded index, not the JSON source. Separate the proofs:

1. On the dominating unsigned `n > 0` edge, prove `n - 1` cannot underflow
   across the full `usize` domain. Preserve traps outside the edge.
2. Establish that each bounds operand is still the guarded length. Track
   base, byte range and reaching write; invalidate on overlap, unknown calls,
   aliases, unsafe joins or changes to the list. Never equate arbitrary loads
   merely because their offsets match.
3. Feed the proven subtraction and eliminated edges to existing GVN and
   cleanup. Check if a single address survives into native code. Measure the
   contribution of each proof separately, including live-range and spill cost.

The range walk now consumes `u_lo` even when the signed interval spans the
high bit. It records the unsigned relation before rewriting `SubOvf` to
`Sub`. A same-base store can retain a dominating load when the byte ranges
are disjoint. This does not mark the base readonly. Later passes see plain
SSA operations and copies, not a table keyed by obsolete register numbers.

ARM64 parent-frame path in `Decoder.close`, excluding the earlier pop and
its unrelated arithmetic. Timing columns are median paired changes in
record decode time relative to neither proof (30 samples per mode, two
warmups, shuffled then reversed order, checked output and checksums).
The two endpoint binaries matched the uninstrumented builds byte for byte.

| Proof enabled | Underflow branches | Bounds branches | Parent address arithmetic | Typed | Dynamic |
| --- | ---: | ---: | --- | ---: | ---: |
| Neither | 4 | 4 | 4 MADD | baseline | baseline |
| Unsigned only | 0 | 4 | 1 MUL + 2 ADD | −2.00% | +0.09% |
| Disjoint stores only | 1 | 0 | 4 MADD | −0.53% | −0.03% |
| Both | 0 | 0 | 1 MADD | −1.24% | −0.30% |

All four use a 144-byte frame with no spills in the parent access sequence.
Both proofs together recover bootstrap's address shape, but unsigned alone
was faster on typed records in this run. A separate baseline-vs-both run
measured −1.12% typed and −0.77% dynamic. These are small whole-workload
changes, not additive speedups or native x86-64 measurements.

## Reusing successful operations and stored values

Starting from `bb130c1`, a scratch compiler varied five switches: checked
arithmetic GVN, shift GVN, forwarding full-width stores, preserving disjoint
loads over bulk writes, and repeating Ranges → SCCP → GVN. The 32 combinations
produced 16 distinct JSON binaries. Bulk-write handling made no difference
there. Shifts and unconditional replay did not provide a consistent additional
decode win. The regex capture result motivated the selective load refresh
below rather than a blanket extra round.

Two changes survived the screen:

- **C:** The first checked add, subtract, multiply or negate still traps at
  its original site. Reaching an identical dominated expression proves that
  check succeeded. GVN keys include mode and operand order; this is not
  permission to speculate the operation or delete an unused first check.
- **F:** A full-width store supplies the exact bits for a matching load.
  Record it after killing overlaps. Unlike a readonly parameter load, this
  value cannot survive a call, fence or multi-predecessor join. Narrow stores
  invalidate overlaps but do not supply a result because they truncate.

Median paired time changes on ARM64, 30 measured pairs per comparison with
two warmups, byte-checked emit output and per-sample checksums. The last row
is a separate two-way confirmation against the same starting compiler.

| Change | Typed numbers encode | Typed records decode | Dynamic records decode |
| --- | ---: | ---: | ---: |
| C | −11.17% | −0.44% | +0.35% |
| F | −0.25% | −0.84% | −1.06% |
| C + F | −11.26% | −1.46% | −0.95% |
| C + F + selective placement | −11.20% | −1.30% | −1.09% |

### Selective load refresh after late GVN

In `backtrack_captures`, late GVN gave seven tag loads the same address.
The first range pass had already run. Repeating just that pass removed six
`ldrb` instructions from the dispatch chain; neither another SCCP nor
another GVN changed this function.

At `7c1e5a5` the advanced LIR schedule remembered the last load base
changed by GVN. Seeing it again requested one `RefreshLoads` step.
This constant-space hint can miss interleaved candidates or match sibling
blocks. It never authorizes reuse: `prove_ranges` rechecks dominance, load
shape and memory barriers on the repacked SSA body. A skipped refresh
needs no new def/use index. No refresh rebuilds the dominator tree.

The current scheduler instead records load expressions in GVN's existing
dominator scope. The key includes the numbered base, full displacement,
width and extension; the entry records the original base, **not** a load
result. A match with a different original base requests reanalysis even
when only one address changed. Siblings cannot match. A match says nothing
about intervening writes: the memory graph must still prove availability
after cleanup.

On ARM64, 20 checksum-checked samples per build gave median capture times
of 0.555 ms at `73bdafe`, 0.521 ms selective and 0.520 ms with unconditional
Ranges → SCCP → GVN replay. Replaying only `backtrack_captures` at eight
matched entry offsets (0–112 modulo 128, step 16, 12 samples each) reduced
time by 5.7–7.7% at every offset. Other regex, graph and JSON timings
changed by less than 1%. Algorithm, call, physics and numerical kernel
executables were byte-identical to the baseline.

A separate trace counted functions reaching the first range pass, those
refreshed and those changed by the refresh. End-to-end `--opt=3` build
costs are median paired differences versus the original schedule, using
uninstrumented compilers built by the same stage, 12 samples after two
warmups. These are workload-specific measurements, not self-build timings.

| Target | First pass | Refreshed | Changed | Selective cost | Full replay cost |
| --- | ---: | ---: | ---: | ---: | ---: |
| Regex | 80 | 3 | 3 | −0.03% | +1.53% |
| JSON | 198 | 35 | 18 | +0.87% | +1.63% |
| Graph | 15 | 2 | 2 | — | — |
| Compiler | 1,295 | 53 | 41 | — | — |

### Filtering field walks and cleaning up folded edges

Late GVN now also requires evidence of a repeated address or a repeated
field offset among merged loads. Two 64-bit masks approximate these sets.
The two signals can arrive in either order. Requiring an exact base and
offset pair instead lost two productive JSON refreshes. The masks cut JSON
refreshes from 35 to 24, retaining the same 18 productive functions. The
other three rows retained the same refresh and productive counts.

Across the seven replay targets (including the compiler), unconditional
replay removed three checked operations, all already reached selectively.
It folded 29 branch terminators, six outside the trigger in four functions.
All 29 proved unsigned less-than true and discarded an `Unreachable`
successor, the shape of a lowered bounds guard. The six remaining misses
were in `Parser_parse_class` (2), `arm64_sched_window` (2), `opt_simplify_cfg`
(1) and `opt_forward_loop_adj_store` (1). None was a general branch fold
with two returning paths.

After fresh comparison folds, `RefreshBranches` runs SCCP to filter stale
phi inputs and prune unreachable blocks before SSA destruction. Otherwise
an obsolete predecessor can still receive phi copies. This changed SSA in
both selected JSON functions and all 11 selected compiler functions. An
unchanged SCCP can reuse dominance unless range comparisons changed.

All seven benchmark binaries matched `7c1e5a5` byte for byte on ARM64.
Paired build times versus that commit were +0.27% regex and +0.43% JSON
(16 pairs after two warmups, same compiler stage). This reduced unnecessary
analysis, not demonstrably elapsed time.

### Why placement matters even when the loop is unchanged

Shrinking earlier functions moved two algorithms by 176 bytes. A controlled
sweep displaced code in 16-byte steps through eight placements in each build.
The normalized ARM64 bodies, including relative branch destinations, matched.
Both builds slowed at the same function entry offsets modulo 64: 16 for
Levenshtein, 48 for Smith–Waterman. Neither slowed at 0 or 32 on this host.
This is a layout effect, not evidence that GVN improved either loop body.

Compared 32- and 64-byte entry alignment for all leaf functions with loops
and for just those with multiple distinct loop headers. The latter at 32
bytes restored Smith–Waterman with 80 extra text bytes in the algorithms
binary and 96 in JSON versus C + F. Set the section alignment as well as
padding each affected entry. Internal loop-header padding is unchanged.

| ARM64 median ms, 11 runs | Starting compiler | C + F | With placement |
| --- | ---: | ---: | ---: |
| Levenshtein | 0.849 | 0.678 | 0.671 |
| Smith–Waterman | 0.740 | 0.909 | 0.740 |
| Held–Karp | 2.401 | 2.427 | 2.219 |

All ten algorithm results matched. The eight numerical kernels and physics
also matched their starting checksums; their final 15-run medians were within
1% of the starting compiler. Placement sensitivity may differ on other CPUs.

## ARM64 call overhead and entry alignment

Build `tools/bench/cpu_calls.bhop` at `--opt=3`. Each row prints a checksum
and elapsed ns for four million dependent iterations. Inspect the helper and
caller together: these are loop timings, not an isolated branch latency.
On an M2 Pro, 20 measured runs per compiler after two warmups, alternating
order within randomized pairs, gave these median ns/iteration:

| Multiply-add recurrence | `6df978c` | ABI hint + register-only leaves |
| --- | ---: | ---: |
| Hand-written | 1.156 | 1.157 |
| Automatic inline | 1.155 | 1.158 |
| Forced inline | 1.152 | 1.162 |
| Direct noinline | 1.228 | 1.005 |
| Via noinline forwarding wrapper | 1.431 | 1.153 |

Ordinary and forced inline both remove the call. Like the hand-written loop,
they still emit MUL then ADD, whereas the separate helper fuses MADD. That
explains why this is not evidence to disable inlining. Bootstrap also fuses
MADD in the loop. A separate XOR screen showed no direct-call timing win
(0.888 vs 0.889 ns), despite reducing the helper to EOR and RET. Forwarding
went from 1.239 to 1.191 ns. All variants returned matching checksums.

Prefer the incoming x0..x7 only when available in the caller pool, free,
and not live through a call, for single-block returns. Extending hints to
loops regressed Levenshtein and Held–Karp. Keep the standard frame unless a
non-debug, stackless leaf has only register arguments and explicitly allowed
nontrapping operations. Hinting without frame removal slowed forwarding;
even a single-branch wrapper did not consistently fix that regression.

Bootstrap ARM64 aligns functions to 16 bytes and loop headers to 8. Runtime
SPSC head/tail separation (`runtime/rt_spsc.c`) addresses data sharing, not
instruction placement. The host reports 128 bytes via `hw.cachelinesize`;
that is not a prescription for function alignment. Aligning one-block
functions to 64 or 128 bytes added 1,872 or 4,560 JSON text bytes without a
consistent call win. Keep the selective multi-loop policy. The chosen call
changes instead saved 312 JSON text bytes; 30 paired JSON changes ranged
from −0.16% to +0.29% versus `6df978c`.

### Multiply-accumulate after SSA destruction

The hand-written and inlined loops in `tools/bench/cpu_calls.bhop` reuse
one virtual register for the old accumulator, product and sum. Counting
uses across definitions hid the single product read. An adjacent add or
subtract that reads the product once and overwrites it proves the product
is dead. Keep the existing arithmetic and operand-order restrictions.

ARM64 medians, ns/iteration (20 samples, matching checksums):

| build | hand | auto | forced | direct | forwarded |
| --- | ---: | ---: | ---: | ---: | ---: |
| bootstrap | 0.944 | 0.931 | 0.931 | 1.746 | 2.579 |
| `14b4180` | 1.180 | 1.175 | 1.174 | 1.028 | 1.176 |
| adjacent fusion | 0.947 | 0.950 | 0.943 | 1.017 | 1.176 |

These time the whole recurrence, not isolated call latency. A separate
factorial experiment measured auto at 1.157 ns unchanged, 1.158 with
multiword constants pinned, 0.921 with fusion, 0.926 with both. Keep only
fusion. JSON `scan_i64` also gained MADD, but typed numbers decode did
not improve (+0.42% median paired time, 30 samples). The four JSON cases
ranged from −0.85% to +0.42%. Algorithm, numerical kernel, physics, graph
and regex benchmark executables were byte-identical to `14b4180`.
