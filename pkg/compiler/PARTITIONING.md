# Partitioned compilation with whole-program planning

**Status: proposal for review, not an implementation or a change to the language or build contract.**

Keep whole-program knowledge available without keeping every implementation in
memory. A planner reads compact facts about declarations, concrete instances and
edges. Workers load the bodies needed to realize a decision, produce independently
reusable results, and release the bodies. A final planner places code and data
using the actual emitted sizes and relationships, not the order workers finish.

Separate two questions and test them in order:

1. **Milestone 0 — technical viability demonstrator.** Can the existing resident
   compiler restrict what each pass can read without changing generated code?
2. **Milestone 1 — bounded host LIR.** Using those same interfaces, can we compile
   the compiler without keeping its whole LIR resident?

Both require byte-identical native objects. Prove the information flow before
investing in storage, scheduling or cache machinery.

## Goals and constraints

- A billion-line repository and a billion-line reachable program are different
  tests. Selecting a small target must not scan unrelated packages. A huge target
  may require work proportional to its graph and output, but not simultaneous
  residency of every source, body, graph edge and output byte.
- Preserve the language's checking and diagnostic obligations independently of
  code reachability. An uncalled declaration is not permission to skip a required
  check. Checking, instantiation, optimization and emission have different roots.
- Preserve global decisions about effects, specialization, inlining, code and
  data reachability, and placement. A physical partition changes neither the
  visibility rules nor the set of transformations allowed by the build policy.
- Identical semantic inputs and policy produce identical results regardless of
  worker count, memory budget, cache history, shard boundaries or completion order.
  Resource pressure may change residency or scheduling, **not** optimization choices.
- Keep `check`, LSP, JIT, device compilation and object-only builds usable without
  requiring a whole-executable build or a remote service.

The constraints come from [module interfaces and separate compilation](../../spec/10-modules.md#103-module-interfaces),
[generic compilation](../../spec/08-generics.md#87-compilation-model),
[build tests](../../docs/test-contract.md#7-build-tests) and [backend invariants](BACKEND.md).
The bootstrap's `bootstrap/src/incr_unit.c` is a reference for recording reads
and early cutoff, not a requirement to reproduce its in-memory representation.

## Why start at the host LIR boundary?

At the original baseline, `program.bhop` loads ASTs, `sema.bhop:check_files` produces a unified
`CheckedProgram`, and `kir_lower.bhop` and `backend.bhop` build a `KirModule`
then a `LirModule`. `BackendPlan.lower_kir_phase` used to release optimized KIR
only **after** building the entire LIR. The [owned host path](BACKEND.md#extending-the-resident-host-boundary)
now releases individual bodies during lowering, but LIR still accumulates.
Host-only CLI builds also release module ASTs and checked file tables after
initial KIR construction, before flow. This shortens their lifetime without
bounding the frontend peak. `lower_host` then prunes and optimizes;
`BackendUnit.finalize` emits the native object. Parallel function passes do not
by themselves shorten these lifetimes.

A reference self-build at `c40d206a` (Apple M2 Pro, macOS ARM64, 16 GiB,
`build/bhopc-ng build --opt=3 --emit-obj build/profile.o pkg/compiler/cmd/bhopc-ng`)
peaked at 829–845 MiB RSS over three runs. A separate instrumented compiler
produced identical object bytes and reported these boundary measurements:

| Boundary | Live malloc blocks | RSS |
| --- | ---: | ---: |
| After checking | 151 MiB | 147 MiB |
| Optimized KIR | 378 MiB | 583 MiB |
| LIR built, KIR still live | 649 MiB | 831 MiB |
| KIR released | 421 MiB | 685 MiB |
| LIR optimized | 254 MiB | 773 MiB |

At overlap, measured list capacity was 94 MiB AST, 46 MiB semantic tables,
208 MiB KIR and 249 MiB LIR. LIR instructions alone occupied 216 MiB of
capacity for 152 MiB of elements. `vmmap` also showed 146 MiB resident in empty
large malloc regions in a separate paused run. These figures are **not additive**:
list capacity, live heap and resident pages measure different things. Releasing
IR does not guarantee an equal RSS reduction. Rebaseline on the implementation
commit. Smaller records, tighter lists and less dense KIR flow scratch are
complementary optimizations, not substitutes for changing lifetime bounds.

## Logical architecture

```text
selected files -> declaration interfaces -> checked bodies -> typed KIR artifacts
                        |                       |                   |
                        +----------- facts and dependency edges ----+
                                                |
                                      global program index
                                                |
                             roots, fixed points, optimization plan
                                                |
                        bounded workers: import -> optimize -> emit
                                                |
                           native fragments + final edges and sizes
                                                |
                                 layout -> fixups -> object(s) -> link
```

Arrows describe dependencies, not mandatory barriers. A check-only request stops
without host lowering. A newly discovered instance can add work to the graph.
Each logical result can be recomputed, held briefly, spooled locally or retrieved
from a validated cache. Start with local execution and temporary storage.

### Four independent partition choices

| Partition | Driven by | Example |
| --- | --- | --- |
| Semantic | Language visibility and dependencies | A declaration checked against module interfaces |
| Optimization | Proven relationships and policy | A caller and selected inline imports |
| Execution | Worker capacity and available memory | A bounded batch of unrelated functions |
| Output | Locality, target constraints and reuse | A stable group of relocatable fragments |

A large module may span many batches. A hot call chain may cross several
modules. Neither worker scheduling nor cache packing determines which calls can
be optimized or where the resulting code belongs. For a given output policy,
physical batch boundaries must not affect output partition membership.

### Identity and storage

| Concept | Lifetime and purpose |
| --- | --- |
| Declaration identity | Resolved package/module plus declaration name, qualified by owner and kind where needed. Moving files within a module does not rename a declaration. |
| Instance identity | Declaration plus canonical type/constant arguments and specialization identity. Distinguish generated helpers by owner and semantic role; distinguish wrapping, host and device variants. |
| Revision fingerprint | Content and observed dependencies of a particular result. A body edit changes a revision, not the declaration identity. |
| Dense ID | Fast index in one plan or materialized batch. Never serialize a session's `TypeId`, symbol index or function index as a durable identity. |

Before persisting results, define canonical keys for:

- Resolved packages and module-relative paths, distinguishing separate package
  instances without embedding absolute checkout paths. Qualify methods by owner
  and exact specializations by their specialization key, not just primary name.
- Nominal types by declaration identity; structural types by canonical shape;
  generic parameters by binder and position rather than spelling.
- Generated items by owner and role: drop/retain glue by concrete type, vtables
  by type and interface or format kind, once getters by global, anonymous items
  by enclosing declaration and local syntactic ordinal. A wrapping variant names
  its base instance. If an ordinal shifts, revalidate the revision before reuse.

Separate logical identity from implementation configuration. Hosted and
freestanding code for the same drop helper may share a logical owner, but not a
native cache entry. Include all observed target, runtime and policy inputs in
that entry. These persistent conventions are not required for the first spool.

Artifacts carry stable references or an explicit local-to-stable dictionary.
Canonicalize structural types, recursive references and generated names without
using discovery races, machine-local paths or allocator addresses. Keep source
identity and positions where diagnostics, traps, debug info or generated bytes
observe them. Version the encoding and validate lengths, references, target and
producer compatibility before use. A cache miss or corrupt entry is not a
negative lookup. Recompute from the same input snapshot; publish complete
artifacts atomically, never partial outputs from failed jobs.

A logical cache entry is not a file, worker task or source module. Pack small
entries together with an offset index. A planner can scan only the columns it
needs: roots, declaration facts, ordered call/reference edges, effects, size
estimates or artifact locations. Store adjacency lists and reverse dependencies
in independently readable shards. Keep dense IDs local to a shard when needed;
check all narrowing conversions and file offsets. At 20 million functions, even
64 bytes per function costs 1.19 GiB before edges. A single resident table of
rich summaries would recreate the problem. Memory mapping alone is not a budget:
measure touched pages and bound active shards, queues and decoded records.

### What the planner knows

1. **Selection and checking.** Resolve manifest, target, `@when`, file selection,
   implicit names and embeds before using a cached result that depends on them.
   Extract module interfaces, then check declarations against the precise parts
   they read. Keep instance obligations and kernel capability checks explicit;
   signatures alone do not discharge them. A requested target includes its
   required check closure even when its emitted graph is smaller.
2. **Body summaries.** Produce local effects, explicit and implicit calls,
   address-taken functions, vtable and static references, destructor and task
   edges, instance requests, arithmetic policy and estimated cost from typed
   bodies. Preserve ownership, mutability, escape and concurrency facts at the
   stage where they are justified. Summaries name their IR stage. A pre-inline
   call graph is not the final layout graph.
3. **Global analysis.** Deduplicate instance requests by identity. Explore from
   appropriate roots including exports, retained symbols, data relocations,
   runtime glue and device requests. Propagate effects over call edges to a
   fixed point, iterating recursive strongly connected components (SCCs) over
   summaries, not resident bodies. Recompute affected components when edges
   disappear as well as when they appear. Unknown external calls and open-world
   dynamic dispatch require conservative effects and reachability. Narrowing a
   target set requires a recorded proof that the set is closed for this output.
4. **Realization.** Workers receive a body, requested layouts, callee facts,
   selected import revisions and target policy, not unrestricted access to the
   program. Preserve the existing cross-module `@inline` boundary. Discoveries
   such as wrapping variants or glue enter a deterministic worklist. Resolve
   new facts before committing dependent results; invalidate provisional plans
   if their assumptions change. Finish device readers of typed KIR before host
   mutations, or retain an immutable pre-host revision. Never reconstruct device
   input from optimized host IR.
5. **Placement.** Emit relocatable function/data fragments with stable symbolic
   references, alignment, section constraints, literal pools, code size, ordered
   final call edges, source mappings, unwind/debug records and codegen statistics.
   Choose a global order independent of batches. Assign offsets, resolve fixups,
   handle branch ranges and target-specific relaxation deterministically, then
   stream sections and metadata. Reuse unchanged fragments on placement changes
   unless an encoding actually depends on placement. Object layout is under our
   control; final executable placement also depends on the platform linker.
   Preserve the current linker boundary initially. Profile-guided hot/cold and
   startup clustering are future policies, not part of either equivalence milestone.

### Scaling global analysis and output

At large graph sizes, summarize internal edges behind a boundary: for each
entry, which exits, effects and retained data can it reach? Compose these facts
across packages or graph-derived regions. An SCC may span packages; splitting
its storage must not split its fixed point. Track reverse dependencies on the
boundary facts so a local change with identical outward facts stops there.
A planner may answer a query at this level, descend to individual edges for
placement, or load bodies for an import. If an exact boundary summary would
explode in size, keep the underlying graph sharded and refine on demand. A
conservative answer is safe only where the policy permits it; changing shard
size must not silently change a transformation or lose a root. Compare against
a flat reference planner on tractable graphs.

The single object is an equivalence target for Milestones 0 and 1, not the
end state for large hosted builds. [Parallel builds](../../docs/parallel-builds.md)
proposes module objects, separate instance shards and a `LINK_GROUP` tree of
partial links (`ld -r`). Use those groups as a starting point. The placement
planner can subdivide large groups or cluster related fragments across modules
where visibility and linker semantics permit. Use measured section sizes,
relocation limits, alignment and target capabilities, not source line counts.
Choose deterministic split points based on stable identities and local size
bounds rather than cutting a global byte stream at fixed offsets. Check that a
small edit does not reshuffle all later objects. A warm build must reproduce the
cold plan without consulting previous placement as a tie-breaker.

Preserve externally visible symbols, retention and explicit section placement
through partial links. Object boundaries alone do not ensure branch reach:
check final displacements or rely on a verified linker range-extension mechanism.
Keep single-object `--emit-obj` semantics distinct from internal link shards;
report an unsupported representation rather than silently changing the output.

A logarithmic number of invalidated link groups does **not** imply logarithmic
I/O: a parent may rewrite all its children and the final link may still touch
the entire image. Measure changed groups, bytes read and rewritten per level,
and final link time separately. Keep symbolic fragments reusable if these costs
later justify incremental final placement instead of a full system link.

### Incrementality is a contract on reads

Optimization policy, cache reuse and execution strategy are independent. A cold
build and a warm build under the same policy must agree; cache availability must
never select weaker optimizations. Keep checked bodies, canonical KIR and
optimized variants separately reusable. For example, a caller relying on an
inferred read-only effect records that fact, not the entire callee revision.
An inline import also records the imported revision. An unchanged effect can
preserve the first result but cannot validate stale imported instructions.

Record the facts consumed, including absence and implicit resolution, rather
than using a whole-program digest for every function. On an edit, recompute
changed producers and stop propagation when the observed result is unchanged.
Key target, ABI, runtime, arithmetic, definition values, compiler revision and
other options at the first affected stage; segregate incompatible artifacts.

| Changed input | What to reconsider | What should normally survive |
| --- | --- | --- |
| Private body, same interface and effects | Body, emitted fragment, actual inline consumers, layout if needed | Caller checks and non-importing caller code |
| Private field layout, same public summary | Readers of the concrete representation | Importer checks using only the public summary |
| Generic body | Its own instances and separately keyed imported bodies | Callers checked against its signature; unrelated instances |
| Missing definition becomes present | Conditions or fallbacks that read it, selected imports and downstream facts | Unrelated packages and non-readers |
| New dynamic implementer or concurrency edge | Closed-set proofs, effect consumers and affected reachability | Decisions that did not rely on those facts |
| Placement or profile change | Layout and any explicitly profile-dependent transformations | Placement-independent fragments |

For example, if a callee starts spawning, a caller's check interface may be
unchanged while an optimization relying on single-threaded execution becomes
invalid. `kir_module_has_concurrency` is already a global lowering input. Ignoring
it is unsound; keying every check on it is wasteful. Record it on the affected
transformation, separate from the checked body and baseline code decision.

[Build contract §7.3](../../docs/test-contract.md#73-work-a-cached-run-does-not-repeat)
limits repeated work, not just incorrect results. A separate optimized artifact
key does not by itself permit extra `codegen` work. Before enabling persistent
reuse, map each transformation to the contract and its observable build-log
events. Where a global assumption cannot meet those bounds, use code that does
not depend on it for that policy or seek an explicit contract decision. Do not
hide recompilation behind a new event name. Retain prior revisions for A → B → A
reuse and revalidate the reason for a cached decision not to emit code.

**Decision before persistent optimization reuse:** [§10.4](../../spec/10-modules.md#104-separate-compilation)
describes an `@inline` exception and §8.7 discusses separately keyed optimized
instances. Neither establishes a blanket exception to §7.3 rule 4. Specify and
test the allowed work for imported bodies, inferred effects, closed target sets
and concurrency changes. If a distinct whole-program policy needs different
invalidation guarantees, review that policy explicitly. The streaming milestone
changes neither optimization choices nor the build contract.

## Milestone 0: technical viability demonstrator in the resident compiler

**Hypothesis:** after host KIR optimization, lowering one function needs its own
body and facts about other functions, not their implementations. Native emission
has the same property for optimized LIR. Global pruning and layout need edges
and roots, not arbitrary instruction access. Test this in the existing pipeline,
with the same algorithms, traversal order, optimization decisions and lifetimes.

The coordinator still owns `KirModule` and `LirModule`. It projects the facts
for each consumer at the stage that consumer observes today. Enforce the
boundary in signatures, including transitive helpers: a view containing a module
reference or a callback that can fetch any body does not count. Use build-local
IDs and small, consumer-specific tables, not a universal program index. Do not
introduce a spool, persistent keys, a scheduler or an alternate compiler path.

### Demonstration sequence

1. **Establish the differential test first.** Save a reference compiler from
   before the refactor. Have reference and candidate binaries compile **the same
   fixed source tree**, including `pkg/compiler/cmd/bhopc-ng`, under matching
   paths, target and options. Comparing each compiler's own changed sources
   would confound a codegen difference with a program change.
2. **Isolate native emission.** In `aot.bhop`, pass one `LirFunc`, target,
   debug policy and a table of original names and native symbols to the ARM64
   and x86-64 emitters. Include `color_stack_slots` and `sc_call_may_retain`:
   the latter recognizes drop/retain glue by original name. Keep the existing
   per-function emission results and serial/parallel assembly coordinators.
3. **Separate graph extraction from decisions.** First make `order_functions_dfs`
   consume ordered post-optimization calls and seed information. Then split
   `backend.bhop:prune_dead_lir_functions` into pre-optimization reference
   collection, a body-free reachability/remap calculation and application to
   the resident module. Compare the exact DFS sequence, live functions and
   statics, and old-to-new IDs against the original traversals. The two graphs
   represent different moments in the pipeline and are not interchangeable.
4. **Isolate KIR → LIR lowering.** Project the facts below from the actual KIR
   presented to `lower_kir_with_sources_for_target`, not reconstructed frontend
   signatures. Pass one `KirBody` and the projection into `lower_lir_body` and
   its helpers. Keep shared type, symbol and source inputs explicit for now.
5. **Separate reads from discovery.** Keep immutable facts distinct from mutable
   requests for wrapping variants, glue, vtables, statics and debug records.
   The resident coordinator preserves first-discovery order, deduplication and
   final indices. It can supply the same KIR body again for a wrapping variant.
   Compare the discovery sequence and resulting LIR before changing scheduling.

### What the lowering projection must preserve

| Consumer | Facts to supply instead of other KIR bodies |
| --- | --- |
| Direct calls in `kir_to_lir.bhop` | Return type, symbol identity, effects and ordered parameter type, by-pointer and move flags. Preserve `param_locals` mapping, positional fallback and missing-entry behavior. |
| Spawn and `arithmetic_callee` | Target name and overflow inheritance; distinguish original KIR identity from the requested LIR variant. |
| `lir_drop.bhop:find_lowering_method` | Host-only symbol-to-function mapping and concrete type arguments for generic method lookup, including `Map`. Preserve first-match order. |
| `lir_builtins.bhop` | Lookup by emitted name and the same parameter facts for slice passing and shared-value ownership. |
| Lowering coordinator | Host closure and order, concurrency result, static inputs, ABI and debug policy. Keep device-only bodies out of host emission. |

### Decision gate

Run the comparison after each extraction. Start with hosted ARM64 `--opt=3`
`--emit-obj`; expand to debug, unoptimized, default and advanced policies,
serial and parallel jobs, and both native emitters where supported. Include
fixtures for generic drops, moves, slices, wrapping, spawn, static-only roots
and invalid assembly. Check intermediate decisions as well as object bytes:
dead functions can mask a lowering discrepancy. Compare diagnostics and exit
status on failures, and retain the independent Stage 2/3 fixed-point check.
Report descriptor bytes, compile time and peak memory; this experiment may
add temporary duplication and does not claim bounded residency.

**Proceed to streaming only when** the restricted signatures hold through the
helper chains and the comparisons match. If an output differs, locate the first
divergent fact or decision. Supply the precise missing fact or document a real
body dependency and revise the boundary. Do not restore unrestricted module
access, disable an optimization or accept a smaller benchmark suite to pass.

### Follow-on boundaries, not prerequisites for host streaming

- Replace `[]LoadedModule` reads with source path and position queries. Audit
  type/layout and symbol reads before introducing another copy of those tables.
- Split `effects.bhop` into local masks and edges, a body-free fixed-point solver
  and writeback. Compare every mask, including cycles, unknowns and host hooks.
- In `kir_opt.bhop`, distinguish local rewrites, decisions based on summaries
  and actual imports. Record which revision of a callee an inliner observes:
  importing B after it has inlined C is not equivalent to importing original B.
  Audit constant propagation and recursion decisions before changing order.

Success here establishes a host backend boundary, not that every KIR optimization
can run from summaries or that the full compiler scales to a billion lines.

## Milestone 1: stream host LIR without changing output

Start with the hosted ARM64 Mach-O self-build, `--opt=3 --emit-obj`, behind an
internal experimental path. Keep whole-program checking and optimized KIR for
now. Keep the existing path as an oracle and for unsupported combinations.
No new user flag, language feature, persistent cache format or linker is required.

**The hard boundary is between discovery and pruning.** Lowering can append
variants, statics and glue. Pruning needs the complete pre-optimization reference
graph and remaps function indices. Layout needs the *post*-optimization direct
calls. Simply emitting each function on its first visit would get both wrong.

1. **Reuse the resident interfaces.** Keep the Milestone 0 projections and
   decision procedures unchanged. Move the point where records are collected
   and bodies released, not the facts available to each consumer.
2. **Lower once into a bounded spool.** Follow `lower_kir_with_sources_for_target`'s
   existing host order and append rules. Keep the variant worklist, deduplication
   tables, statics and debug identity maps in the coordinator. Record each raw
   function's references and store its body in a temporary, indexed, sequential
   stream. Include `extra_fns` as they are discovered, preserving their eventual
   appended order. Compute `kir_module_has_concurrency` once up front. When
   false, apply `inline_single_thread_str_rc_in_glue` to generated glue first,
   then `strip_single_thread_cleanup_hooks` to each completed function before
   spooling. No second cleanup scan is needed. Keep at most a bounded window
   of decoded functions. Retain the owned path’s last-use rule: an overflow-
   inheriting body may be needed by a late wrapping request.
3. **Freeze the graph.** Reproduce `prune_dead_lir_functions` roots, static
   relocations, reachability and old-to-new remap on descriptors. Keep output
   `fn_idx` distinct from `LirOrigin`. Only retained bodies need reloading.
   Verify every referenced target resolves. Preserve current policy for modes
   without pruning. A transient spool may use build-local IDs with its own
   remap; it must never be treated as a reusable artifact.
4. **Optimize and emit bounded batches.** Reload, remap, perform target rewrites
   and run the existing function-local passes with the full retained-function
   count. Preserve verifier stages, diagnostic ordering and codegen checks.
   Capture ordered direct calls after optimization. Emit each function against
   descriptors into a relocatable fragment, then release its LIR. Bound both
   pending jobs and completed results awaiting assembly. Spool large fragments
   rather than building a second unbounded queue.
5. **Assemble in reference order.** Reproduce `aot.bhop:order_functions_dfs`,
   including seed, edge order and visited rules, using final edges. Merge
   fragments in that order with identical symbols, sections, relocations and
   metadata. Validate before publishing. Retain the current object writer for
   this milestone; its output-sized buffers remain a separate scaling limit.

A spool trades temporary I/O for a simple correctness boundary. Compare it with
re-lowering after a cheap discovery pass **only** if measured I/O warrants that
complexity. A future planner may remove most temporary writes once it can prove
complete references before lowering. Milestone 1 must not silently
fall back to the resident path on a supported test and claim bounded memory.

### Descriptor and publication contracts

The descriptor table holds original name, export name, native symbol, retention
and placement. Keep entry ID, debug policy, static names/aliases, retention,
placement and relocation edges alongside it. Pruning needs pre-optimization
`CallDirect` targets and resolved `StaticAddr`/`CallExternal` names (look up
both functions and statics). Preserve the no-roots behavior. Per-function LIR
verification and passes take the retained count, not the batch size. DFS needs
`main` and ordered **post**-optimization direct calls. Do not reuse the pruning
graph as the layout graph. Profiling instrumentation remains on the resident path.

Collect applicable LIR checks before releasing a body. Publish results in
`BackendUnit.finalize` order, never worker completion order. These rules also
specify the later no-SIMD and freestanding paths; they do not add them to the
hosted milestone.

1. If required, publish `simd_allowed` failures in post-prune function order.
   Stop on failure.
2. Merge fragments in DFS layout order, including `asm_errors`, `fn_stats`,
   `dw_lines`, `dw_fn_syms` and `dw_vars`, preserving section filtering and
   offset adjustment. Publish assembly errors and stop if any exist.
3. For freestanding output, publish the LIR half of `runtime_allowed_on_object`
   in post-prune function order, then final object requirements in traversal
   order. Stop if either check failed.
4. Check codegen statistics in fragment merge order before publishing the object.

Test simultaneous failures in different phases: sorting all diagnostics after
emission would expose messages the reference path suppresses.

### Resource model and failure behavior

Steady-state target: resident index windows + coordinator state + admitted
workers' bodies and scratch + bounded output buffers. Milestone 1 still
adds the resident frontend, KIR and final object. Track these terms separately.
Reserve estimated bytes before admitting jobs; `--jobs` is a ceiling, not a
memory budget. Charge imports, optimizer scratch, serialized buffers and queued
results. Apply backpressure before reading another batch. Never let a worker
hold the last reservation while waiting for a dependent worker to acquire it.

A giant SCC need not be a giant batch. A single giant function can still exceed
the budget, particularly `kir_flow.bhop`'s blocks × slots matrices. Detect this
case, run alone if it fits, otherwise use a bounded algorithm or report an
explicit resource failure. Do not claim a hard process RSS cap from list sizes.
Bound temporary storage too; handle cancellation, disk exhaustion, interrupted
writes and failed verification without publishing partial results. Reclaim
per-build scratch on success and failure.

## Validation and rollout

- **Equivalence:** use the same source revision, target and flags on reference
  and streaming paths. Compare object bytes directly, not just successful
  execution or Stage 2 == Stage 3 (both stages could share a bug). Run
  `make -j4 compiler`, driver regressions, verifier-enabled cases, determinism
  and ABI tests. Compare diagnostics and exit status on negative cases.
- **Adversarial scheduling:** one-function windows, different worker counts,
  shuffled completion, recursive calls, late wrapping variants, drop/retain glue,
  vtables, static-only references, placement attributes and duplicate symbols.
  Add debug, profiling, freestanding, other architectures and device cases before
  enabling their respective paths. Unsupported paths stay explicit.
- **Measurements:** report peak RSS and physical footprint where available,
  live bytes by stage, maximum in-flight decoded LIR bytes and body count,
  coordinator and output bytes, temporary bytes read/written, wall time and CPU.
  Compare multiple clean runs. A useful self-build goal is below 512 MiB RSS,
  **not** a Milestone 1 gate: the reference run already exceeds that before
  LIR lowering. Require a demonstrated reduction and quantify the time tradeoff.
- **Scaling:** grow independent functions at fixed maximum body size and fixed
  budget. Decoded LIR residency must plateau; report separately any linear graph,
  frontend or output growth. Also vary fanout, generic instances, SCC size and
  largest body. Grow an unrelated repository subtree with a fixed target and
  check that target work stays fixed. Do not extrapolate billion-line viability
  from the self-build alone.
- **Later cache gates:** cold/warm/no-op, A → B → A, edits to interfaces,
  private layout, generic bodies, effects, negative lookups and conditional
  imports. Compare clean versus cached bytes, diagnostics and the work allowed
  by §7, including across workspace locations. Test stale and truncated artifacts.

After host streaming, move KIR effects and call planning onto summaries, then
materialize KIR on demand. Introduce stable persistent keys and a local artifact
store before incremental frontend integration. Shard the index and stream final
output; only then evaluate remote workers and shared storage. Each transition
needs its own equivalence and scaling measurements. New optimization and layout
policies should land separately from representation changes.

## Scale workloads and review gates

For the Milestone 1 streaming self-build, aim for at most 10% wall-time regression
(about 8.9 s against the historical 8.1 s run), peak live heap near or below
450 MiB, and at most 350 MiB peak temporary storage including fragments. Treat
these as provisional targets, not promises. Compare matched runs on the same
machine and report spool size relative to actual encoded LIR bytes, not list
capacity. Byte identity, matching diagnostics and bounded decoded LIR residency
are required regardless of timing.

| Stage | Generated workload | Evidence to collect |
| --- | --- | --- |
| Resident demonstrator | Fixed compiler sources and targeted ABI, discovery and graph fixtures | Restricted signatures, identical decisions, objects and diagnostics |
| Host streaming | Grow independent reachable functions through 50K; separately stress one giant function | Decoded LIR plateau at fixed budget; largest-body scratch and failure behavior |
| Graph planning | Deep chain, high fanout, large recursive SCC, static-only paths | Traversal depth, propagation work, retained set and agreement with flat analysis |
| Persistent reuse | Generic-heavy target, one-body edits, reverted edits, changes to global assumptions | Unique instances, exact invalidation set and §7 work log |
| Partitioned output | 500K emitted functions, then grow one function near a shard boundary | Placement stability, branch reach, object churn, partial and final link I/O |
| Hierarchical planner | Generate up to 20M summaries directly, varying boundary density | Coordinator RSS, CPU time, bytes scanned and regions revisited per edit |
| Target selection | Grow unrelated packages toward a billion-line repository with a fixed small target | Files opened and declarations visited stay tied to target and required discovery inputs |

These are independent experiments, not predictions of where a given LOC count
will hit a limit. A synthetic index isolates planning costs; it does not replace
an end-to-end reachable-program test. Review measurements at each boundary
before committing to a persistent format, a link strategy or a larger rollout.
