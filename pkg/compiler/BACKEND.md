# The bhopc-ng backend boundary

The aim is to add native optimizations and device emitters without making one
backend depend on the representation chosen by another. Bootstrap already has
an important ordering constraint: `bootstrap/src/main.c` calls
`kernel_emit_table_c` **before** `kir_opt_program`. A device needs typed places,
helper calls and workgroup storage. Host lowering can erase all three. Conversely,
a GPU should never need to understand host stack slots or a host calling convention.

## What runs now

`cmd/bhopc-ng/main.bhop` resolves a `BackendPlan` before loading source. Its
loader methods keep the selected target, runtime profile, output mode and
optimization policy on `Program` and `CheckedProgram`. Standalone loader
functions default to the host. A different plan cannot reuse checked bodies.
`cmd/bhopc-ng/build.bhop` asks the checker to select roots for the requested output. It passes
`Program` (source and ASTs) and its matching `CheckedProgram` (types, symbols,
resolved expressions and selected bodies) to `BackendPlan.compile_owned_host_object`
when there are no device requests. After initial KIR construction and optional
verification, this path drops the checked file tables and module
ASTs before flow analysis. The remaining `Program` supports source diagnostics,
debug locations and linking, not another check, even if a later phase fails.
A source eligibility bit carried from KIR into LIR allows call-site analysis
without retaining the ASTs or borrowing the entire KIR during lowering.

`compile_host` and `compile_host_object` borrow reusable inputs; device jobs
also retain the full frontend. All paths share the same initial lowering and
flow elaboration in `backend.bhop`:

```
source + checked body order
  -> lower_program_to_kir -> optional verify_kir (Initial)
  -> flow checks, drop elaboration & effect analysis -> optional verify_kir (FlowElaborated)
  -> typed control-flow graph (KirModule)
       | borrow for zero or more device jobs -> owned KernelArtifact list
       | move to host after last borrow
       v
     optional run_kir_opt_pipeline -> optional verify_kir (Optimized)
       -> lower_owned_kir -> CPU LirModule -> optional dead-fn prune
       -> optional LIR pipeline (default or advanced SSA/SCCP/GVN/Ranges/LICM, --verify-lir)
       + validated TargetSpec + device artifacts = BackendUnit
       -> finalize (single-pass emission + freestanding validation -> immutable ValidatedNativeObject)
       -> emit_bytes (Mach-O or ELF bytes)
       -> driver installs object or links with hosted runtime & pkg/* native shims
```

A source error returns null with `DiagBag` populated. Target or emitter failure
returns an error, never a partial unit. The driver owns paths, link arguments,
runtime discovery and installing the executable. It does **not** request devices
or embed artifacts yet. For single-pass compilation and serialization (used by
the CLI via `BackendPlan.compile_host_object`), `BackendUnit.finalize(mut diags)`
validates SIMD/freestanding constraints and returns an immutable
`ValidatedNativeObject` (`emit_bytes()`, `requirements()`) that owns its
`AOTObject` privately and cannot drift from mutated LIR. Library callers that
mutate `BackendUnit.lir` directly get fresh emission from `unit.emit_object()`
and re-validation from `unit.finalize(mut diags)`. The device callback in
`backend_test.bhop` tests the boundary, not a shader compiler.

`verify_kir` (`--verify-kir`) enforces structural, stage-boundary (`Initial`,
`FlowElaborated`, `Optimized`), direct-call/`Spawn` arity and `mut` parameter
mode checks, return-local type consistency, and optimization preservation of
`is_kernel`, `inherits_overflow`, and `target_features`.

The host runs the LIR pipeline in `lir_pipeline.bhop` / `lir_opt.bhop`:
default (`--opt=1`) runs `Propagate`, `SimplifyCfg`, `Licm`, `LocalCse`,
`LateOpt`, `Dce`, `Layout`; advanced (`--opt=2`/`--opt=3`) adds `Vectors`, `EarlyMem`,
`Sroa`, `Sccp`, `Gvn`, and `Ranges`. `optimize = false` (`--opt=debug`/`--no-opt`)
bypasses KIR and LIR optimization passes, not flow checks, drops or language
semantics. `lir_oracle_test.bhop` provides a bounded scalar LIR execution oracle
to verify pass-by-pass semantic equivalence.

With the advanced pipeline, `--verbose` enables `LirPipelineOptions.loop_census`
at two separate snapshots. Counts need not match across scalar rewrites.

At `Ranges` input, `lir_loop_proofs.bhop` selects leaf loops with a contiguous
access. During range transfer it records the upper bound on **header visits**
(including an exit test, not an exact trip count) and binary integer add,
subtract and multiply sites. `checked` means a check survived, `discharged`
means scalar transfer proved it unnecessary, and `modular` means the input
LIR operation had no overflow check, including address arithmetic. The last
group does not imply either source-level wrapping syntax or no overflow.

Each record retains the original mode and operand intervals at that site,
before a successful check can refine later operations. `exact_in` requires
inputs and mathematical result to fit both the original and proposed lane
domains. It does not prove a reordered reduction safe. Only aggregate counts
survive the traversal; do not reuse site proofs after rewriting the region.
`max_loop_proofs` caps records per function. Incomplete regions count only
as `exhausted`, without aborting scalar optimization.

Just before SSA address legalization, `lir_loop_summary.bhop` visits natural
loops inside out. It counts each access relative to its innermost loop, so an
outer index in a sub-slice base is invariant during the inner traversal.
`stream-nests` counts top-level non-leaf loops containing at least one leaf
with a contiguous scalar access. Leaf counts overlap: a loop may contain a
contiguous access (either direction), another nonzero stride, an unknown
address difference, calls and overflow-checked arithmetic. Unsupported or
budget-exhausted address expressions stay unknown.

These are static counts over committed SSA regions, including imported code;
regions above `max_loop_blocks` or with pending edge folds are omitted. They
are not execution frequencies or SIMD legality proofs. A contiguous stream
can still have loop-carried dependencies, conditional execution or traps.

## Adaptive optimization policy

`--region-opt` is the compatibility spelling for the native budget policy.
`off` (default) runs the ordinary optimizer, including interprocedural facts,
whole-tile and exclusive reductions, copy elimination, scans and dispatch.
`observe` reports the proposed adaptive policy but emits the same code as
`off`. `apply` spends extra effort on hot code using the same passes. The
mode never changes legality, target support, debug optimization level or
explicit unroll/vectorization restrictions. Use `--jobs=1` for reproducible
report order. JSON and Xcode diagnostic modes suppress text reports only.

On optimized AArch64 and x86-64 hosts, `optimization_policy.bhop` sets
profitability budgets, not legality. KIR uses its loop membership analysis
at each call site: the normal loop benefit multiplier is 2, adaptive 3.
This does not change `@noinline`, feature, stack or pressure checks.
`[policy-kir]` reports effective and suggested multipliers.

`lir_frequency.bhop` supplies the allocator and the candidate evaluator with
the same block order, nesting and execution weights (1, 16, 256, 4096).
These are static estimates. For functions up to 512 blocks and 4096 vregs,
repeated loads at the same base and offset across loop blocks can justify
one extra extended-basic-block CSE and propagation trial before late
optimization. This is a search hint, not proof of availability. `[policy]`
reports the suggested budget. The EBB pass handles clobbers as usual.

`lir_call_inputs.bhop` runs after
SROA and before refinement sealing on the advanced pipeline, or before the
local pipeline at level 1. Host lowering identifies integer and slice-length
slots among the first 64 ABI words. `[region-input]` reports a constant only
when every reference to the callee supplies the same bits. Roots, address
uses, unexamined calls, unresolved cycles and disagreements block publication.

The worklist propagates copies and re-runs SCCP on affected callers to
resolve computed arguments. Full-width differences with the same SSA base
also recover lengths of shifted slices. Each call slot contributes at most
once. `[region-equal]` reports pairs of equal incoming words among the
first eight eligible ABI positions (slots 1–8). A second worklist proves
these from shared SSA values, equal literals and forwarded pairs, even
when the common value differs across calls. No pointer equality is assumed.

On the advanced pipeline, `lir_call_contract.bhop` also listens to the
read-only SSA walk used for refinement sealing. It uses caller facts at
**the call**, not facts at a block exit or speculative callee requirements.
Among ABI words 1–8 it joins signed intervals (`[region-range]`) and keeps
the minimum proven slack `lhs + gap <=u rhs` (`[region-order]`) across all
calls. The hulls alone need not imply the order. The candidate seeds the
ordinary range and order tables; signed comparisons can use unsigned order
only within one half of the word. Unknown and unvisited references cannot
certify a contract. This is a single caller-to-callee transfer, not a
recursive assumption or general path-sensitive call graph analysis.

`[region-memory]` certifies disjoint byte prefixes of two incoming words.
Both must resolve to caller-owned storage on every call. Clip to both
remaining object sizes and, for two fields in one slot, their distance.
`lir_memory_copies.bhop` checks both full accesses before looking past a store
in the SSA memory graph. It can also omit a repeated or reverse block-local
copy of an unchanged disjoint range, retaining the first access. Unknown
writes, partial overlap, fences and opaque calls kill that equality. These
proofs do not imply heap uniqueness, non-nullness or permission to speculate.

Call analysis queues entry definitions without editing code. Refinement
sealing sees the same unspecialized LIR. `lir_candidates.bhop` forks the
ordinary pass schedule only where it diverges: at entry for input facts,
or before late optimization for a local trial. Both alternatives use the
same passes. A guarded copy can use a length literal defined at its bounds
check: `last < len` and `offset < len - last` bound every index from `k`
through `last`. Disjointness, overflow and fallback checks still apply.

`[policy-choice]` compares completed alternatives. The shared selector
protects packed and bulk coverage, gives limited credit for gaining it,
and charges frequency-weighted work plus one eighth of static work. At
equal coverage within 32 weighted work units (64 or 128 with adaptive
loop budgets), including ties, the AArch64 allocator scores both versions.
A compacted spill slot costs eight work units. `spills=-1` means allocation
was skipped. This is not a dynamic spill count or cycle prediction. Ties
keep the incumbent. Only winning pass statistics are counted. The alternate
body owns all mutable pass state, including argument and extern pools and
value bounds. Signatures and caller-side traps are unchanged.

`[region-scan]` uses the same selector after layout.
On AArch64 it tries one natural-loop exit per function: `any(m)` branches
to a unique hit block consuming `bitmask(m).trailing_zeros()` on the same
16-byte mask. No other use of either scalar or intervening write is allowed.
The alternative carries four bits per lane over the edge (CMTST, SHRN,
FMOV), then counts trailing zeros and divides by four only on a hit. It
trades one extra instruction on a promoted no-hit iteration for a shorter
hit path. Both process the same packed lanes. The ordinary exit remains
available. No assumption about JSON, byte values,
trip count or padding is required.

To capture and replay the **local sum choice** from the repo root:

```sh
build/bhopc build --opt=3 --jobs=1 --verify-lir --region-opt=observe \
  --emit-obj build/tiles.o tools/bench/refinement_tiles.bhop 2>build/tiles.capture
build/bhopc build --opt=2 -o build/replay pkg/compiler/regionopt/cmd/replay
build/replay build/tiles.capture 1
build/replay build/tiles.capture
build/bhopc run --opt=3 --verify-lir --region-opt=apply tools/bench/refinement_tiles.bhop
```

`pkg/compiler/optpolicy` contains the cost model and sum policy. The replay
command retains its historical path. A `sum-v1` record describes an existing packed prefix with a
scalar final iteration; `sum-s1` describes a scalar incumbent. Both contain
target (1 NEON, 2 SSE2), input and result widths, signed-load, modular-add,
safe-exit, zero-start and zero-seed flags, then an exact count or -1.
`[region]` identifies the site and local decision. Its `applied` flag
refers to the proposed body; `[policy-choice]` can still reject that body.
Replay ignores diagnostics and rejects malformed or unknown sum records.
It does not rerun program analysis or authorize rewrites. The live pass
additionally budgets guard branches: for unknown-length equality loops
with a packed prefix, the two extra wrap and residual guards fit the
adaptive budget but not the ordinary budget.

Budget 0 keeps the incumbent. Budget 1 can pack an additional 64-byte
chunk, or try a guarded prefix for unknown lengths. This is a heuristic:
extra guards need not pay off. Budget 2 (default) can remove the guards
and tail for a proven positive multiple with zero start and seed. A typed
merge normalizes narrow results.

`lir_opt_sum.bhop` checks the current CFG after rotation, including
liveness of skipped results. For equality latches a wrapped count falls
back to the scalar loop. For exclusive self-latches the entry guard must
prove the same strict order; zero trips bypass the new code. Only a
nonempty residual enters the scalar tail. Failed validation retains
ordinary lowering, including overflow protection for checked sums.

## Information that must survive

| Producer | Consumer and invariant |
| --- | --- |
| Body selection | `body_order` gives KIR indices. Resolve requests via `sym_to_fn_idx`, not name or declaration order. Calls and destructor edges refer to this same graph. The first `host_count` bodies form the complete CPU closure. Device roots extend the order **before** lowering without changing CPU indices. |
| Checked files | Keep `mod_id`, symbol and file identity alongside types, fields, variants, modes and source spans. The device callback borrows all tables synchronously. Do not copy the AST into a job or infer a type from emitted text. |
| Typed KIR | Keep local and projection identity, copy vs move, drop flags, workgroup address space and call operands until their last semantic consumer. An entry is `kernel fn`; `kernel? fn` helpers inherit overflow policy. Host and device are not mutually exclusive uses of a body. |
| Host lowering | `LirFunc.fn_idx` is the **output** index. `LirOrigin` records the input KIR index, symbol and effective wrapping policy, including appended wrapping helpers. A JIT function may have no origin. Never parse `.wrapping` suffixes. Keep the existing source path and instruction location through rewrites; cross-file inlining will need per-site file identity too. |
| Target selection | Keep the host spec attached to the unit through object emission. Accept ARM64 Darwin/Mach-O, ARM64 Linux/ELF and SysV x86-64 Linux/ELF only. A descriptor alone does not provide a writer, linker or cross-target semantic layout. Device kind/version/exactness are independent of host CPU features. |
| Device emission | A request names one resolved symbol and one variant. The caller expands versions and resolves duplicates. Validate all roots first, then emit in request order. Only `Unsupported` on an optional job may be skipped. Return owned bytes (length, not a C string), grid rank, buffer count, argument size, group limit and map kind. Keep source name and variant with the payload for `runtime/bhop_kernel_table.h`. Do not cast language records to that C layout. |

Indices are compilation-local, not incremental cache keys. Cache a body by
stable instance and dependency fingerprints, including arithmetic policy, target
and relevant options. A device variant also depends on reachable helpers,
version and exactness. Never reuse a host-optimized body as the device input.

## Extending the resident host boundary

The [partitioning demonstrator](PARTITIONING.md) separates information flow,
not storage. The coordinator still owns both modules. `lower_lir_body` sees one
body, shared type/symbol/source tables, policy and the immutable `LoweringFacts`
projection. This projection covers exactly the host prefix: device-only symbol
mappings become `SYM_NONE`. Calls and prologues use the same `is_track_caller_abi`
fact from the source KIR index, even for appended wrapping variants. Mutable variant discovery (`HostLoweringWork`), glue, statics and
debug records are outputs. Native emission gets one `LirFunc`, a
`NativeEmissionContext` and debug sources. `LirReferences` is a pre-optimization
function/static graph; `PlacementGraph` is a separate post-optimization ordered
call graph. Do not substitute one for the other.

`lower_owned_kir` takes ownership only after the last device reader and KIR
pass. It transfers static images and empties each ordinary body slot after
lowering unless `inherits_overflow` permits another request. A wrapping variant
is queued at most once per source, so its completion also ends that source's
lifetime. Slots never move. Unrequested variant candidates are released when
the owned module drops. Any new kind of deferred body request must extend this
retention rule. `lower_kir_with_sources_for_target` borrows instead and leaves
the input intact. Both paths use the same per-body lowering and finalization.

When a new LIR optimization needs KIR information:

1. Identify the producer, validity stage and conservative unknown case. For a
   callee property, project it in `lowering_facts.bhop` from the exact KIR
   revision being lowered. Keep purely local facts on the current body.
2. Transfer the needed result to LIR before releasing KIR. For example,
   `lower_lir_body` copies `effects` into `call_effects` and augments it for
   indirect returns. For a large or rarely used fact, prefer a dedicated table
   over widening every instruction. Never treat a remapped LIR ID as a KIR ID.
3. Define what cloning, call replacement, variants and missing origins do to the
   fact. If a rewrite cannot preserve it, invalidate it or recompute it. Test
   both the positive case and the conservative fallback. Do not pass an entire
   module or a body-fetch callback through to a local pass.

For representation-only changes, save the old compiler before editing. Compare
both compilers on identical inputs from the repository root:

```sh
python3 tools/compare_native.py build/reference build/bhopc pkg/compiler/cmd/bhopc-ng
python3 tools/compare_native.py build/reference build/bhopc \
  --target aarch64-macos --target x86_64-linux --jobs 1 --jobs 4 \
  --opt none --opt 1 --opt 2 --opt 3 --opt debug \
  tests/conformance/11-concurrency/spawn-arguments-evaluated-in-spawner.bhop \
  tests/conformance/13-c-interop/asm-basic.bhop \
  tests/conformance/08-generics/clone-implicit-copy-run.bhop \
  tests/conformance/05-expressions/wrapping-operators.bhop
python3 tools/compare_native.py build/reference build/bhopc \
  --target aarch64-none --target x86_64-none --freestanding --no-simd \
  --opt debug --opt 3 --jobs 1 --jobs 4 tests/driver/native-comparison/integer.bhop
python3 tools/compare_native.py build/reference build/bhopc \
  --target aarch64-none --target x86_64-none --freestanding --no-simd \
  --opt debug --opt 3 --jobs 1 --jobs 4 --expect-error tests/driver/native-comparison/no-simd-errors.bhop
```

## Bootstrap map and integration order

The following describes the **C reference**, not features already ported. File
names in this section are relative to `bootstrap/src/`.

### Host

1. **Semantic transformations** (`kplace.c`, `kir_opt.c`). Classify effects on
   projected places before flattening aggregates. Propagate possible concurrency
   over call edges; cleanup and control-flow rewrites are not universally safe
   across task boundaries. Last-use retain-to-move, drop elaboration, retain/drop
   cancellation, destination propagation and tagged unwrap folding interact.
   Bottom-up inlining can expose new opportunities, so rerun affected cleanup.
   Put these mutations after the device fork, never in the shared check path.
2. **Representation and call summaries** (`lir_lower.c`, `lir_lower_builtin.c`,
   `lir_lower_simd.c`). Bootstrap computes readonly and argument-memory facts to
   a fixed point across calls. Escape and mutation facts govern direct aggregate
   returns, return-slot reuse and immutable aliases. Carry proven effects onto
   calls, not just a source `pure` bit. Unknown calls invalidate cached memory;
   a SIMD lane store writes memory. Preserve width, sign, checked vs modular
   arithmetic, trap site, alignment, by-reference arguments and hidden results.
   ng currently flattens aggregates into words. Before expanding ABI coverage,
   use one target-aware layout and call classification for caller and callee;
   `layout.bhop` now uses the selected OS for zero-sized layouts.
3. **CPU-independent optimization** (`lir_opt*.c`, `lir_ssa_ir.c`). Split
   nonescaping aggregate fields, forward loads/copies and eliminate dead stores.
   Promote eligible slots to single static assignment (SSA) values for sparse
   constant propagation. Dominance, loop and difference-bound proofs enable
   check removal and hoisting; counted and strided loops have specific SIMD
   transforms. A later explicit SSA round combines ranges with global value
   numbering, then resolves phi nodes into edge copies before final cleanup.
   ng vregs can be redefined. Do not assume one definition per vreg, or remove
   an unused checked operation just because its value is dead.
4. **Machine preparation** (`lir_liveness.c`, `arm64_regalloc.c`,
   `x86_64_emit.c`). Share CFG-based loop depth, cold blocks and spill weights;
   distinguish addressable slots from virtual values. Compute live ranges after
   the last CFG rewrite. Keep register classes, reserved scratch registers,
   call clobbers, stack alignment and saved-register sets target specific.
   Bootstrap's x86 emitter uses the shared stack-slot coloring helper.
5. **Machine-specific choices.** ARM64 promotes scalar/vector slots, coalesces
   copies and allocates temporaries. `arm64_sched.c` schedules critical paths
   **after** allocation within safe machine regions. Flags, memory dependencies,
   calls, traps, branches, fixups and relocations constrain movement. x86-64
   exploits dying operands for two-address instructions and has fixed-register
   constraints such as SHA-NI's implicit XMM0. `x86_64_scan.c` runs at O3 before
   allocation: it guards narrow SIMD lanes and resumes the scalar loop on a
   failed guard. Neither transformation belongs in generic LIR cleanup. Keep
   feature probing distinct from lowering ARM SHA-256/512 and x86 SHA intrinsics.
6. **Packaging** (`native.h`, `macho_emit.c`, `elf_emit.c`, `coff_emit.c`).
   Preserve symbol visibility, section offsets, relocations and debug ranges
   until code layout is final. For `aarch64-windows` object output, ng writes
   ARM64 COFF directly (`obj/obj_coff.bhop`) and emits CodeView C13 records
   from final frame and line data (`dwarf/codeview.bhop`). Bootstrap is not
   a fallback. A future C path should consume semantic IR, not
   reverse-engineer machine LIR.

### Devices

`kernel_target.c` handles manifest scope, explicit vs opportunistic requests,
version floors and table construction. Keep eligibility and specialization in
individual emitters. An optimization legal for one version must not mutate KIR
seen by another. Share analyses only where the proof assumptions match.

| Reference | Approach and required inputs |
| --- | --- |
| `msl_emit.c` (Metal) | Walk reachable helpers for workgroup storage, pass that storage into inline helpers, reconstruct structured branches/loops with a block-dispatch fallback. Preserve subgroup IDs, barriers, tile shape and scratch lifetime for SIMD-group operations and reductions. |
| `ptx_emit.c` | Specialize reachable blocks using target queries, inline helpers, keep 64-bit index and slice length semantics. Dominators, affine indices, bounds and loop cost drive check hoisting and selective unrolling. Tile register eligibility, storage coloring and adjacent multiply/add fusion need use counts, shapes and target capabilities. |
| `hlsl_emit.c` (D3D12) | Restricted u32/f32 scalar maps and indexed f32 kernels. The host chooses physical group shape. Preserve logical IDs, buffer bindings and checked failure before invalid accesses. Do not infer collective support from a map signature. |
| `ane_emit.c` | Lower a restricted elementwise graph with one to eight f16/f32 inputs. Convert simple diamonds with a common join to selects. Reject unsupported control flow rather than treating ANE like a general GPU. |

## Freestanding design constraints

Antti's boot experiment (#13) needed hosted runtime stubs even for unused
library functions. That is a useful acceptance test: an object exporting one
entry that uses streaming digest code should need neither main nor an allocator
just because the same module contains allocating helpers. The following are
**design decisions for future work**, not implemented flags or settled language
syntax. Keep the CPU/device fork: an OS kernel is a CPU program, not a compute
`kernel fn`. Here the CPU target need not be the machine running the compiler.

### Resolve the build before loading source (#13, #28, #31)

- Separate machine and data layout (architecture, ABI, object format), execution
  environment (hosted services or explicit hooks), output (object or linked
  program) and code generation policy. A hosted object is valid too. Do not
  infer a runtime from ELF, or assume a freestanding build is Unix.
- The driver now resolves the target before file suffix selection, `@when`,
  imports, layout and checking, lowering and emission. `_unix` explicitly
  selects Linux and macOS. Current profiles are little-endian and 64-bit.
  `--emit-obj` bypasses linking, not hosted runtime assumptions. Add
  `--freestanding` for the object-only, no-implicit-runtime profile.
  Include these inputs in future cache keys at the first phase they affect.
- Check unavailable OS modules at import time. For mixed modules, account for
  services used by reachable code, not every declaration. Fixed-buffer formatting
  and explicit allocation are library choices; do not make all collections or
  formatting synonymous with an ambient heap. Keep task-runtime availability
  separate from hardware atomic support.

### Plan roots, symbols and runtime requirements (#13, #28, #30)

- Generalize main-based selection to a set of roots: optional startup, exported
  entries, retained data/functions and requested device entries. Follow function
  addresses, global initializers and drop edges as well as calls. Keep device-only
  reachability distinct from the CPU emission set even when both share KIR.
- Record linkage, external name, definition vs import, section, alignment,
  retention and zero-fill separately from source names. Move `bhop_main`
  rewriting out of generic symbol spelling. Replace the single text buffer with
  sections and section-relative symbols/relocations before implementing placement.
  Compiler retention alone cannot guarantee linker retention: use format-specific
  retention or an explicit linker-script contract. Share field offsets between
  constant evaluation, foreign ABI classification and lowering.
- Track compiler-required services with the originating span. Check after
  optimization and again against the actual object's undefined references,
  distinguishing declared foreign dependencies from implicit helpers. Even
  scalar code can acquire `bhop_aot_integer_cast` in `kir.bhop` or
  `bhop_aot_arithmetic` in `aot.bhop`. Skipping the linker is insufficient.
  Preserve checked traps via permitted hooks or native lowering; diagnose
  unsupported requirements rather than silently dropping checks. The final hook
  ABI is open. Object output must not require the hosted runtime archive.

### Give each function a machine contract (#27, #28, #30)

Carry the calling convention, permitted register classes, stack/red-zone and
probe policy, and required CPU features through specialization and inlining.
Keep the code model available to address selection and relocations. Distinguish
features guaranteed by the target, instructions allowed in a specialized body,
and runtime detection. A runtime test does not raise the baseline. Do not inline
specialized code into an incompatible caller. A ban on implicit SIMD applies to
copies, zeroing, register allocation and spills, not just vectorization. Reject
unsupported calling conventions rather than emitting an ordinary frame. Keep
whole assembly files and their include dependencies in the driver build graph.

### Preserve effects through scheduling (#14, #15, #27, #29, #30)

The GCC-style draft (#14) and structured alternative (#27) need not choose the
IR syntax. Normalize either into typed operand lists with explicit uses, defs,
ties, early/late writes, fixed registers, classes, immediate alternatives,
memory places and clobbers (including flags). Use a side table for variable
operands, not the single `LirInst.dst` or an opaque call. Allocation must see
these constraints before choosing registers. A C fallback is not available in
ng and must not silently bypass machine policy.

Keep these properties independent in KIR and LIR:

- Address, width, guaranteed alignment and read/write footprint. Unaligned is
  not synonymous with volatile.
- Observable execution: a volatile access must occur exactly once at its width
  and in volatile order, even for an unused result. It is not a hardware fence.
- Atomic operation and ordering, including separate success/failure orders for
  compare-exchange. Distinguish compiler barriers from hardware fences.
- Register clobbers and actual calls. PR #15 uses pseudo-calls conservatively;
  ng's `lir_op_is_call` also affects register allocation. An observable read
  need not clobber caller-saved registers. A readonly function can still contain
  an observable operation, so readonly alone cannot authorize call elimination.

Test at optimized and baseline settings: inspect undefined symbols and retained
sections of a no-main object, select target-specific files on a different host,
check instruction classes for aggregate copies, and verify that a polling loop
reloads and adjacent volatile stores survive. Test both CPU emitters; an object
inspection is not a boot test.

## Development checklist

- [x] Establish the backend skeleton and test the host/device boundary.
- [x] **1. Compilation environment.** Resolve the target before loading source.
  Propagate layout, runtime policy, code generation restrictions and output mode
  through checking and emission without changing hosted defaults.
- [x] **2. Reachability.** Support exports, retained symbols, data initializers,
  function addresses, drops and independent device roots without requiring main.
- [x] **3. Effects (IR infrastructure).** Build KIR call summaries and preserve volatile accesses,
  atomic ordering, fences and assembly constraints through LIR.
- [x] **4. Runtime and objects.** Track implicit dependencies and emit sections
  with explicit linkage, alignment, retention and relocations.
- [ ] **5. Optimization and emission.** Integrate shared optimizations, target
  lowering and register allocation under per-function ABI and feature constraints.
  Integrate device emitters at the KIR fork.
- [ ] **Acceptance.** Run hosted regressions, inspect a no-main digest object for
  unintended dependencies and prohibited instructions, then boot the #13 demo
  in QEMU.

### Stage 2: selection versus emission

`roots.bhop` starts with `main` (required for executables), `@export` functions
and `@used` declarations. Public visibility alone does not select a body.
The worklist follows resolved references, including function values, reachable
initializers and local drops. `data_order` records reached globals. Application
bodies still receive diagnostics; standard library bodies are checked on demand.

Use `check_with_device_roots` with module IDs and source names. The resulting
`device_entries` gives symbol IDs in request order for `KernelRequest`. One
visited set deduplicates all bodies. Device readers see all KIR, but CPU LIR
starts with just the host prefix and appends its own overflow variants. A CPU
variant index can equal a device-only KIR index; use `LirOrigin` for identity.

Selection does not implement indirect calls or guarantee linker retention.
Unsupported lowering fails rather than silently dropping retained data. Hosted scalar exports preserve their C labels and use runtime attachment
hooks. General C ABI classification and section/linkage policy remain separate.
Run `tests/packages/compiler/roots.py build/bhopc-ng` with Python to exercise
C linkage (using test hooks), implicit drops and no-main failure paths.

### Stage 3: call effects

`effects.bhop` computes what a body may do outside its own activation. After
flow inserts drops, it scans all blocks, then propagates reads, writes, traps
and observable execution back to callers until the masks stop changing.
Recursive calls and destructors use the same worklist. Unresolved edges and
hosted export hooks get the conservative unknown mask. A zero mask does not
prove termination. Checked and wrapping variants share the conservative mask.

Direct LIR calls inherit the callee mask using the original KIR index. An
indirect result also writes scratch storage. Unknown calls invalidate cached
memory facts. Proven read-only calls can preserve those facts in local CSE and
loop motion, but observable calls remain barriers and no call is removed.
Register clobbers are still determined separately by `lir_op_is_call`.

### Stage 3: ordered memory (native IR only)

`OrderedLoad`, `OrderedStore` and `Update` operate on naturally aligned
unsigned 8-, 16-, 32- or 64-bit words. Reads zero-extend to a register and
writes use only the low bits. The IR producer guarantees alignment and
scalar operand types. These are
not source builtins or VM instructions. A load can be volatile, relaxed,
acquire or sequentially consistent. A store can be volatile, relaxed, release
or sequentially consistent. Compiler and hardware fences carry a separate
order. The optimizer treats all these operations as observable memory barriers,
not calls. Their individual orders remain on LIR instructions, not just in
function summaries.

For ordinary cacheable memory ARM64 uses LDR/STR for volatile and relaxed
accesses, LDAR/STLR for stronger accesses and DMB ISH for hardware fences.
x86-64 uses MOV, adding MFENCE after sequentially consistent stores and for
hardware fences. Both conservatively strengthen weaker hardware fences.
Compiler fences emit no bytes. This does not specify device-memory ordering.

Atomic exchange, wrapping fetch-add and strong compare-exchange return the
old word. Compare-exchange takes the expected value as a third input. Use
`CasOrders.checked` to reject failure orders stronger than success. ARM64
uses exclusive retry loops without requiring LSE. The success order can
strengthen the unsuccessful load. x86-64 uses memory XCHG, LOCK XADD and
LOCK CMPXCHG. Updates are never discarded for having an unused result.

`ordered_test.bhop` and `atomic_test.bhop` check instruction selection on
both targets. Host execution covers neighboring bytes, zero extension,
wraparound, CAS mismatch, four contending workers and a release/acquire
publication handshake. These stress tests do not prove the memory model.

### Stage 3: assembly constraints (internal IR only)

`assembly.bhop` describes one target-specific assembly site and a range of
operands in the owning function. Inputs and outputs are scalar locals in KIR
and virtual registers in LIR. Ties are relative to the site, so copying an
operand range during lowering does not change them. Flow checks all reads
before assigning any outputs. Explicit memory operands carry an address,
width and read/write direction. Unknown memory, register and flags clobbers,
observable execution, traps and calls are independent properties.

`AsmSite.plan_registers` takes target-provided integer and floating-point
register masks. The caller must exclude reserved and live-through registers.
The planner excludes clobbers, reserves fixed registers, binds tied operands
and allows late outputs to reuse consumed inputs. This is a local assignment,
not a whole-function spill or save/restore plan. Optimization retains operand
uses, clears local value facts at the site and skips loop motion in functions
with assembly until it accounts for multiple definitions.

The build pipeline rejects assembly before device dispatch. The IR contract
does not implement a source syntax, instruction encoding, VM support or
integration with whole-function register allocation. Those remain separate
from the Stage 3 requirement to preserve constraints through LIR.

### Stage 4: native dependencies

`BackendUnit.native_object()` returns the object before serialization. Both
emitters resolve named references after collecting all definitions, appending
one undefined symbol per missing name in first-use order. ELF and Mach-O use
the same zero-based indices; only ELF adds one for its null symbol.

`AOTObject.requirements()` reports each runtime use and unresolved reference
with its relocation index and optional source span. Classification comes from
the call producer, not symbol spelling. Runtime uses remain visible even if a
definition satisfies the name. A shared overflow stub reports the first check
that requested it. This inventory covers emitted references, not transitive
requirements of linked libraries.

`--freestanding` requires `--emit-obj`. Exports omit hosted attachment, not
argument normalization or checked traps. The backend checks optimized LIR for
runtime calls, then checks the native relocation inventory for runtime uses
and unresolved internal references. Foreign references are distinct. Failure
reports `freestanding-runtime` before installation, preserving any prior output.
This profile does not validate machine feature restrictions, OS imports,
foreign code, or a final link. Those are not implied by a clean object.

### Stage 4: section-aware objects

`AOTObject.sections` owns code, read-only data, writable data and zero-fill.
Section zero holds native code. Definitions and relocation sites use offsets
relative to their own section. Resolve symbols after collecting definitions:
locals precede globals and imports. ELF adds a null symbol and uses one RELA
table per relocated section. Mach-O adds the section address to each defined
symbol value. Both support native calls and absolute 64-bit data references;
use zero-filled pointer slots and zero addends for portable data references.

The shared layout requires power-of-two byte alignment and puts zero-fill last.
Zero-fill contributes to memory size only. Section retention maps to
SHF_GNU_RETAIN or S_ATTR_NO_DEAD_STRIP. Mach-O BSS uses N_NO_DEAD_STRIP on
its symbols so readers see an unmodified S_ZEROFILL type. Retention is coarse:
`@used` on a function retains the shared text section.
The host package test links an initialized pointer to a local constant and
checks aligned, writable zero-fill. Cross-target serialization does not prove
linker retention or execution on those targets.

`static_data.bhop` builds sparse images from the host data closure only.
The checker supplies target layouts for explicit array, tuple and non-generic
record literals. Integer expressions up to 64 bits, boolean literals and
addresses of exported functions are supported. Padding is zero. Mutable zero
images use BSS unless explicitly placed. Relocated pointers use writable
storage. `@section("name")` groups data with compatible permissions; Mach-O
names are limited to 16 bytes. Function placement, omitted record defaults,
zero-sized images and file-backed images over 64 MiB are not supported.

Global scalar accesses materialize a local address with RIP-relative PC32
or an ADRP/ADD relocation pair. They conservatively use ordered memory
operations with the declared width and signed extension. This is not a
language-level atomicity guarantee. Aggregate access and mutable argument
copy-back still need richer place/ABI lowering; static images alone do not
provide them.

Hosted task-local reads/writes ask `bhop_native_task_locals` for the current
task's copy of the image. A static `once let` needs no code. For a dynamic
scalar initializer, a private getter branches on `bhop_once_begin`, stores
before `bhop_once_end`, and loads only after publication. Guards follow the
64-bit `bhop_once` layout in `runtime/bhop_rt.h`. Getter indices follow the
original CPU body prefix and precede device-only bodies. Runtime-dependent
forms are rejected by the freestanding profile.

### Implementation notes

Recompute summaries after inlining or call-edge changes. Keep CFG,
dominance, use counts, alias proofs and liveness as temporary analysis results:
edge edits invalidate graph facts; operand edits invalidate use and memory
facts; allocation cannot survive new calls. Bound expensive proofs and fall back
to unchanged code on budget exhaustion. Avoid a global pass cache until a
measured cost justifies tracking invalidation.

Then compare optimized and baseline native runs for identical results, panic
sites and cleanup order. For devices, next add a single
scalar-map emitter plus table round-trip; test two versions of one kernel and
compare with the CPU kernel before adding tile or loop optimizations. Object
serialization tests on another host do not establish native execution parity.
