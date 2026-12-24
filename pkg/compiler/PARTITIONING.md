# Partitioned compilation with whole-program planning

**Status: proposal for review, not an implementation or a change to the language or build contract.**

Keep whole-program knowledge available without keeping every implementation in
memory. A planner reads compact facts about declarations, concrete instances and
edges. Workers load the bodies needed to realize a decision, produce independently
reusable results, and release the bodies. A final planner places code and data
using the actual emitted sizes and relationships, not the order workers finish.

The first proposed milestone is narrower: **compile the compiler without a
resident whole-program LIR, preserving the existing native object byte for byte.**
It tests the separation of global knowledge from local work before committing to
a persistent IR format, a distributed scheduler or new optimization policies.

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

## Why start at LIR?

Today `program.bhop` loads ASTs, `sema.bhop:check_files` produces a unified
`CheckedProgram`, and `kir_lower.bhop` and `backend.bhop` build a `KirModule`
then a `LirModule`. `BackendPlan.lower_kir_phase` releases optimized KIR on
return, **after** building the entire LIR. `lower_host` then prunes and optimizes;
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
                                 layout -> fixups -> object -> link
```

Arrows describe dependencies, not mandatory barriers. A check-only request stops
without host lowering. A newly discovered instance can add work to the graph.
Each logical result can be recomputed, held briefly, spooled locally or retrieved
from a validated cache. Start with local execution and temporary storage.

### Identity and storage

| Concept | Lifetime and purpose |
| --- | --- |
| Declaration identity | Resolved package/module plus declaration name, qualified by owner and kind where needed. Moving files within a module does not rename a declaration. |
| Instance identity | Declaration plus canonical type/constant arguments and specialization identity. Distinguish generated helpers by owner and semantic role; distinguish wrapping, host and device variants. |
| Revision fingerprint | Content and observed dependencies of a particular result. A body edit changes a revision, not the declaration identity. |
| Dense ID | Fast index in one plan or materialized batch. Never serialize a session's `TypeId`, symbol index or function index as a durable identity. |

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
   startup clustering are future policies, not part of the equivalence milestone.

### Incrementality is a contract on reads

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

## First milestone: stream host LIR without changing output

Start with the hosted ARM64 Mach-O self-build, `--opt=3 --emit-obj`, behind an
internal experimental path. Keep whole-program checking and optimized KIR for
now. Keep the existing path as an oracle and for unsupported combinations.
No new user flag, language feature, persistent cache format or linker is required.

**The hard boundary is between discovery and pruning.** Lowering can append
variants, statics and glue. Pruning needs the complete pre-optimization reference
graph and remaps function indices. Layout needs the *post*-optimization direct
calls. Simply emitting each function on its first visit would get both wrong.

1. **Extract read-only views.** Audit `kir_to_lir.bhop`, `backend.bhop`,
   `lir_pipeline.bhop`, `lir_verify.bhop` and `aot.bhop` for reads of other
   functions. Replace body lookups used only for names, ABI, origins, bounds or
   placement with a descriptor table. First run this on the existing resident
   module. Compare the projected graph and remap against the existing traversals.
2. **Lower once into a bounded spool.** Follow `lower_kir_with_sources_for_target`'s
   existing host order and append rules. Keep the variant worklist, deduplication
   tables, statics and debug identity maps in the coordinator. Record each raw
   function's references and store its body in a temporary, indexed, sequential
   stream. Include `extra_fns` as they are discovered, preserving their eventual
   appended order and single-thread cleanup rules. Keep at most a bounded window
   of decoded functions. Do not drop a KIR body on first use: a later variant may
   need it. Release KIR when the worklist and its readers are finished.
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
complete references before lowering. The first milestone must not silently
fall back to the resident path on a supported test and claim bounded memory.

### Resource model and failure behavior

Steady-state target: resident index windows + coordinator state + admitted
workers' bodies and scratch + bounded output buffers. The first milestone still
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
  **not** a first-milestone gate: the reference run already exceeds that before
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

## Questions for review

1. Can the proposed descriptors represent every input to pruning, verification
   and per-function emission? Which reads still require another complete body?
2. Is an indexed temporary spool the right first boundary? What wall-time and
   temporary-space regressions are acceptable for a measured memory reduction?
3. Which global facts can change generated code under today's §7.3 rules? How
   should optimized variants be accounted for without weakening those guarantees?
4. Which package, generated-helper and type identities must be frozen before we
   can persist results? Which can remain build-local through the first milestone?
5. At what graph sizes do the coordinator, final object format, linker or a
   single function become the limiting factor? Which workload should gate each
   subsequent stage?
