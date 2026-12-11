# Compiler input directives: contract and implementation checklist

This design adds a bounded set of compiler operations, not a text preprocessor or
macro system. It accompanies pkg/datetime's need for self-contained timezone data.
The approved contract is recorded in spec §4.1 and §4.7, including the source-relative
path policy. Compiler implementation and validation are in progress; the acceptance
criteria here are not a claim that all gates have passed. The datetime package remains
ordinary BunnyHopper and does not yet use these operations.

## Embedded constants

The agreed spelling places the operation where its value is supplied:

```text
const NOTICE = @embed_str("data/NOTICE.txt");
const TZDB = @embed_bytes("data/tzdb.bin");
```

These two reserved operations are permitted only as the complete initializer of a
module-level const, including a public const. They are not general expressions or
user-defined decorators. Local declarations, nested calls, arithmetic around the
operation, and arbitrary user-defined @ initializer operations are outside this design.
These initializers establish a fixed type even when the const has no annotation:
`@embed_str` establishes `str`, and `@embed_bytes` establishes `[N]u8`. That fixed type
is retained through constant aliases and imports; the value does not become an untyped
constant at either boundary. An explicit annotation must match the established type,
including the byte-array length; it cannot request implicit conversion or resizing.

Spec §4.1 now states this exception to the ordinary unannotated-const rule. The
fixed type and its propagation through aliases/imports must be validated in both
frontends; the specification amendment alone is not implementation evidence.

embed_str produces str and requires valid UTF-8. embed_bytes produces [N]u8, where N is
the file's exact byte length; an empty file produces [0]u8. Neither operation trims,
normalizes line endings, removes a BOM, adds a NUL, or interpolates source text. Embedded
text is data, never parsed as BunnyHopper. Both require exactly one ordinary string literal
path. Missing or unreadable files and invalid UTF-8 are compile-time diagnostics at the
operation; invalid UTF-8 should additionally report the resource byte offset.

Paths resolve relative to the declaring source file, never the process working directory.
Absolute paths and `..` components are rejected. Resolve symlinks and require the
result to remain within the resolved declaring source directory, respecting directory
boundaries. Only readable regular files are accepted. This deliberately conservative
policy requires no package-root discovery; a resource module can live beside its data. No environment expansion, globbing,
URL fetching, or network access is implicit in embedding.

The compiler reads one byte snapshot and uses that same snapshot for validation, hashing,
and emitted contents. Record resources as compilation dependencies before accepting
cached interfaces or code. Content changes, deletion, and path/selection changes must
invalidate the relevant cache results. An implementation that only re-reads resources
on uncached builds is incomplete. Resource dependency records must survive cache replay.

Embedded data is present in the resulting executable without sidecar resource files.
Embedded byte constants use static backing storage. Passing either `TZDB` or `TZDB[..]`
to a read-only slice parameter must borrow that storage without materializing a
resource-sized temporary copy, on the stack or elsewhere. In contrast, `var bytes = TZDB`
creates an independent mutable array value: changing `bytes` must not change `TZDB` or
another value initialized from it. Mutable-value copies follow ordinary array storage
rules; the no-temporary-copy promise applies to read-only borrowing, not to such copies. Repeated references need
not duplicate backing contents in one compilation unit; cross-unit deduplication is an
optimization, not a semantic requirement. Bounds and allocation-size arithmetic in the
compiler must be checked and resource limits diagnosed rather than truncated.

## Conditional declarations

@when is a reserved compiler attribute, not a callable decorator. It selects complete
module-level declarations or imports. It cannot splice tokens or condition fragments of
expressions, parameter lists, fields, or statements in the initial design.

The checked target vocabulary follows existing std/target facts and enums:

```text
@when(target.OS == .Linux)
import "pkg/platform/linux" as platform;
```

Inside a selection condition, `target` is a compiler-provided namespace available
before imports, not an imported module or a user binding. It exposes `OS`, `ARCH`,
`ENDIAN`, and `POINTER_BITS` with the same types and values as std/target. Enum cases
are checked against their fact's type: `.Linxu` is an error, not a false condition.
User declarations cannot shadow this restricted condition namespace. The specification
must define this pre-import vocabulary alongside std/target and existing platform-file
selection, without requiring std/target to be loaded to select an import.
Conditions describe the compilation target, never the build host.

Only a documented set of target facts, literals, equality/inequality and boolean
composition should be available initially. Do not accept arbitrary function calls,
environment variables, filesystem probes, user-defined feature flags, or arbitrary
constant expressions by default. Unknown target facts or invalid condition types are
errors, not false conditions. Validate names, enum cases, operators, and types across
the entire condition before evaluating it, including operands that boolean short-circuit
evaluation would skip. Thus `false && target.OS == .Linxu` must still be diagnosed.

Processing order is fixed: parse a complete declaration, validate/evaluate its selection
condition, then resolve and check the selected declaration and its other annotations.
Attribute order does not change this rule. Inactive declarations need valid syntax but
are not name-resolved or type-checked. Inactive imports are not loaded, and inactive
embedded constants do not read or require their resource files. Selected conflicting
names are normal duplicate-declaration errors; no priority order chooses a winner.

At most one @when applies to a declaration; boolean composition expresses conjunction
or alternatives. No region-based #else/#endif equivalent is introduced. A future target
matrix check may validate multiple configurations, but a single-target check must not
claim to validate excluded code.

## Implementation sequence and acceptance criteria

1. Specify the checked target namespace and fixed-type const exception, and settle
   resource path policy against existing target selection and package-root behavior.
   Add specification and grammar rules.
2. Add equivalent AST/parser and diagnostic support in bhopc and the Lean frontend.
3. Perform selection before imports and declaration registration; keep selected target
   identity in incremental-cache keys. Preserve existing platform-file selection.
4. Load and hash selected embedded inputs before cache reuse, represent typed constants,
   and emit static data with no runtime resource dependency.
5. Author focused positive/negative grammar, type, placement, UTF-8, byte-preservation,
   empty-data, conditional-import and incremental-resource cases. Validate both frontends
   and generated data access, including cold/warm cache and resource deletion.
6. Test fixed-type retention through aliases and cross-module imports, rejecting
   mismatched annotations (including lengths) and incompatible uses. Test invalid
   enum cases, facts, and types even behind short-circuited boolean operands.
7. Test both `consume(TZDB)` and `consume(TZDB[..])` for a read-only slice parameter,
   with a resource larger than the test process's configured stack budget. Exercise
   debug and optimized builds, inspect generated storage/call lowering for static
   backing and absence of resource-sized temporaries, and run the calls successfully.
   Separately test `var bytes = TZDB`: mutate it and verify the constant and a second
   copy are unchanged. The mutable-copy test may use a smaller resource consistent
   with ordinary array storage limits; it must not mask borrowing failures.
8. Only then use embed_bytes in a timezone-data module; ship the pinned dataset, version,
   provenance and applicable notices with the package sources.

## Implementation checkpoint

Implementation is complete in the bootstrap compiler and Lean frontend. Both
currently target the native platform, as their existing platform-file selection does;
this work does not add a cross-compilation command-line interface. Each resource has
an explicit 16 MiB implementation limit while byte arrays use per-element constant
representations. Larger inputs are diagnosed rather than truncated. This is not a
language-wide array size limit.

Validation on Linux passed the full bootstrap conformance suite, the standard Lean
gate (including proofs, exact tests and supported conformance cases), and the focused
resource and sanitizer tests. The resource driver checks static backing in generated
C as well as runtime behavior; read-only access is a source-language guarantee, not
a promise about C qualifiers or object-file sections.

The datetime package remains independent of these directives. No timezone dataset
is added in this change; dataset provenance and distribution remain separate work.

## Running the acceptance tests

The conformance fixtures are in `tests/conformance/04-declarations/`: the
`compiler-inputs` directory and files named `when-*.bhop` and `embed-*.bhop`.
The resource driver creates isolated files and runs compilers from a different
working directory so accidental current-directory lookup cannot pass.

```sh
python3 tests/driver/compiler-inputs.py --keep
python3 tests/driver/compiler-inputs.py --compiler compiler/tools/check_types.sh --check-only
```

Use `--case NAME` to repeat a specific driver case. The full bootstrap run checks
resource changes, deletion, resource symlink retargeting and declaring-directory
symlink boundary changes through caches; parenthesized aliases and exact annotations;
mutable-copy independence; and 4 MiB direct/sliced borrowing with a 1 MiB process
stack at debug and opt3. Generated C is also checked for global backing and absence of large
automatic temporaries, rather than relying on optimizer removal of unused copies.
`--keep` preserves the generated C for inspection.

The Lean gate `compiler/tools/check_all.sh` additionally runs
`compiler/tests/InputDirectivesTest.lean`, which changes resources and source
selection while reusing the loader cache in one process. Lean remains a types-only
frontend; it does not claim the executable storage checks exercised by bootstrap.
