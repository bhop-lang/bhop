# bhopc design, from milestone 2

This document describes how bhopc goes from parsed files to an executable:
modules and names, types, the checker, KIR, C emission, the runtime and the
driver. The lexer, the parser and the syntax tree are described in
[README.md](README.md). The plan these follow is
[docs/bootstrap-plan.md](../docs/bootstrap-plan.md), sections 2.1 to 2.5.

Each section says what exists and what is still to be written. The core
redesign (bootstrap/REDESIGN-STATUS.md) removed loans, the borrow checker,
`ref` objects and their marks, derived methods, contracts and C header
imports; the sections on them are reduced to a note, but passing mentions
of them elsewhere may remain and describe the old design. Every step
accepts only what it can handle and reports everything else as not
implemented, so it never gives a wrong answer.

## Hierarchical-concurrency migration boundary

The bootstrap now rejects writable worker inputs and removes public synchronization
primitives and their compiler-specific type identities, intrinsic bodies, atomic
eligibility checks and address-preserving read-parameter exceptions. Older
Channel/Mutex/Atomic implementation descriptions below are historical, not public
API support. The runtime retains internal synchronization. Logger output is owned
by a controller; worker context and results contain no output capability. Opaque
JSON parser identities use the runtime's non-reusing identity allocator.

Structural `Send` keeps task/scope authority controller-local. Its memoized,
coinductive storage walk follows private fields and recursive payloads; generic
bounds, shared formation, stored captures and worker boundaries prove task-free
data. Dynamic storage needs an interface including `Send`. Phantom parameters
are not storage edges. Writable parallel loops, their compiler paths and runtime
chunk executor are removed. `pkg/par` uses bounded ordinary tasks returning private
results. Sections 7.10–7.12 describe that implementation; scattered older mentions
of parallel-loop scheduling elsewhere are historical, not available behavior.
Lean rules and execution/publication proofs remain pending; see
[the checkpoint](../docs/hierarchical-parallel-results-contract.md).

## 1. Pipeline

```
program_load ─▶ program_collect ─▶ program_resolve ─▶ program_decorate ─▶ check_program ─▶ lower_program ─▶ cgen_program ─▶ cc
 modules,         declarations,      signatures,        decorated          bodies,           KIR, flow        one C file      + runtime
 files, ASTs      duplicates         layouts, main      bodies             constants         analyses
```

| Step | File | Errors it reports |
|---|---|---|
| load | `program.c` | lexical, syntax, A.7, missing modules, `import-cycle` |
| collect | `program.c` | `duplicate-declaration`, attributes |
| resolve | `program.c` | undefined and private names in types, `module-let-needs-type`, `recursive-struct`, union fields, `@align` arguments, `missing-main`, `invalid-main`, `no-mutable-source` |
| check | `check.c` | every type rule of chapters 3 to 6, constants (`constant-does-not-fit`, ...), `kprint` |
| decorate | `decorate.c` | `invalid-decorator`, `forwarded-parameter-in-decorator-argument` |
| lower | `memcheck.c`, `lower.c`, `kir.c` | `overlapping-arguments`, `task-lend-*`, `use-before-assign`, `use-after-move`, `missing-return`, `type-too-large` of locals and module-level variables |
| emit | `cgen.c` | none: it runs only on programs without errors |

`main.c` stops after the first step that reported an error and exits 1,
except that bodies are checked after errors in signatures too (the
resolve and check steps report together).
`bhopc check` runs every step up to and including lowering, because the
flow-sensitive rules are checked on KIR. `bhopc build` continues with C
emission and the C compiler.

### Not implemented means exit 2

A construct that a step does not handle yet is reported with
`not_implemented` (`program.h`). This writes the tool failure
`not-implemented` at the construct, once per construct, which is not a
diagnostic, and counts it in `Compiler.unimplemented`. When any
count, the driver exits 2, even if errors were reported too, since they may
be consequences of the construct it skipped. That is the test
contract's status for an internal limitation (contract 1): bhopc never claims
a program is valid, or builds it, when it has not checked all of it. A test
that fails for this reason fails as "internal error", not as a wrong
verdict.

### Tool failures

Every path that exits 2 says why with a tool failure (test-contract 1,
diagnostics.md "Tool failures"): `tool_fail`, `tool_fail_at` and
`fatal` (base.h), `compiler_unimplemented` (compiler.h) for a construct,
`cc_failed` (main.c) for the C compiler. Without `--diagnostics=json`
each is the plain line `bhopc: [file:line:col: ]message`, as before; with
it, one JSON object of severity `fatal`, so standard error holds only
JSON lines. `main` sets `tool_json` by scanning argv before anything is
parsed, so even a usage error before the flag is JSON, and the usage text
is left out. The C compiler's output goes into `message`, its line feeds
escaped. Failures of the cache and the log, silent in the plain form
(7.1), are JSON records only (`tool_fail_json`). In the JSON form the
count line "N constructs are not implemented yet" is left out, each
construct having its record, and a run that would end with 2 having
written no record writes `internal-error`. Nothing else in bhopc writes
to standard error.

### Diagnostic ranges

A diagnostic carries `end`, the exclusive end of the source range it is
about (`Diagnostic.end`); `--diagnostics=json` writes it as `end_line`
and `end_col`, the human form not at all. `diags_write` writes the range
only when it is non-empty, inside the file, and starts at the
diagnostic's own `line` and `col` (`source_range`), so a diagnostic
whose point is not the start of its span (`kerr_end`, the last byte) or
a replayed one whose line moved gets the right range or none. The end's
line and column come from the file's line-start table, built once per
file (`source_line_col`), by binary search. `diag_report` cuts the range
at the end of the file and before trailing white space.

The range is the node's (`node_range_end`, program.c) for diagnostics at
a node: the whole span of an expression, a type or a name; the head of
a construct with a body, from its start to the body (`for (x in xs)`,
`if (c)`, `match (e)`, `catch`, `defer`, a match arm's patterns); a
declaration through its name (`pub fn Type.name`, `struct S`); a
binding through its name and type (`let x: T`). A diagnostic known by a
span only (the KIR's, the borrow checker's, the lexer's) takes
`span_head_end`: the span, or for one of several lines its first line
without a trailing comment or `{`. All of these read at most the first
line of the span, so a diagnostic costs no more than its line.

The build cache keeps each diagnostic's range as its length from the
offset (9.6), so a replay gives the same range; `CACHE_FORMAT` 7.

### Bounded recursion

Binary operator chains are left-nested and as deep as they are long (README,
"Walk trees iteratively"). Every pass that walks expressions must either use
an explicit stack or recurse only on forms that the parser's nesting limit
bounds (parentheses, blocks, prefix operators, type expressions). Graph
algorithms over declarations, modules and types (SCCs, type emission order)
use explicit stacks. Recursion over type structure is allowed, since type
expressions are nested no deeper than the parser allows, and each such
function also carries a depth guard.

Nesting must be supported to at least 1024 levels (diagnostics.md,
`nesting-too-deep`), and operator chains and place or method chains do
not count. So bhopc runs on a thread of its own with a 512 MB stack
(`main` in main.c, `BHOPC_STACK`; mapped lazily, so only what is used
costs memory), and every recursive pass guards on the stack rather than
on a count alone: `stack_deep()` (compiler.c) is true once half of the
stack is used, and the parser's `enter` (its count is 4096), the
checker's `enter` and `pred_eval` (100000), the kernel walk (200000) and
lowering (`lower_expr`, `lower_stmt`) report `nesting-too-deep` when it
is. A count limit that a chain could reach would reject valid code; the
stack is what actually runs out. Chains are iterative: the parser's
`??` and `catch` chains (`parse_coalesce`, a stack of operators, the
right-nested tree built from the end), binary chains in the checker,
the kernel walk (`kw_expr`'s `N_BINARY` case walks the left spine with
`KW.spine`) and lowering (`lower_binary`). A method chain still
recurses, one frame per step; about 40000 steps fit, and beyond that
the guard reports `nesting-too-deep` cleanly. When bhopc cannot make
the thread, it runs on the main thread with the guard set from
`RLIMIT_STACK`.

## 2. Modules and loading

`program_load` (`program.c`) builds `Program` (`program.h`):

- **The root module.** A directory argument is the root module: its
  included `.bhop` files, in name order. It is a program when it has a
  `main.bhop`, or when the command is `build`. A single file is a module of
  its own; `build` treats it as a program, `check` does not (contract 1).
  Imports resolve against the root directory, or the file's directory.
- **Included files** (10.6, 10.7): `*_test.bhop` files are left out, and so
  are files whose name ends in an OS or architecture suffix (`_linux`,
  `_unix`, `_x86_64`, `_linux_aarch64`, ...) that does not match the host.
- **Imports.** Each `import "a/b"` binds `b` (or its `as` name) in its own
  file only (10.2). `std/...` resolves to `lib/std` of the repository, found
  from `$BHOPC_STD` or by walking up from the executable. Other paths are
  directories under the root. Modules are loaded breadth first, each once,
  keyed by path. A path that names no directory with `.bhop` files, or
  that cannot name a module (`.` or `..` components, escapes), is
  `unknown-module` on the import line, and the import's uses check
  silently. `std/fmt` is loaded into every program, imported or not
  (section 4.11). Two imports of one file that bind the same name are
  `duplicate-declaration` at the second.
- **Cycles.** Tarjan's algorithm (iterative) finds the strongly connected
  components of the import graph, and every import whose two modules are in
  one component (or that imports its own module) gets `import-cycle`.
- **Diagnostic paths.** A file is reported as the command-line path joined
  with its path inside the directory (contract 1).
- With `--stop-after=parse` imports are not followed: the files of the root
  module are checked on their own.

### 2.1 C header import

Removed in the core redesign (`import c`, cimport.c, libclang, the C
wrapper units). C functions are declared with `extern fn` (13.4); see
bootstrap/REDESIGN-STATUS.md, K1.

### 2.2 Exports, `extern fn` values and objects given to C

- **`@export("sym")`** (13.5) sets `DA_EXPORT`; the symbol, which must be
  a C identifier in a plain string literal (`invalid-attribute-argument`),
  is in `Program.export_names`. Its parameters and result must be
  C-compatible (`type_c_compatible`, memoized in `TM_C_COMPAT`: the
  scalars of 13.2, raw pointers, `cstr`, `extern fn` and their optionals,
  C-style enums, and `@c` or plain structs and unions of such fields),
  else `not-c-compatible` at the type; so must those of an `extern fn`
  type wherever it is written. Both checks wait until the containment
  cycles are known (`pending_c_types`). Exported methods, generic
  functions and parameters other than borrowed ones are not implemented.
- **Entry points.** The function is generated as usual, and its piece
  also defines `R sym(P...)` with C's types, which calls it between
  `bhop_export_enter` and `bhop_export_leave` (section 7.2), passing a
  parameter that the function takes by address by its address. The
  symbol is external.
- **`extern fn` values.** A name of an exported function converts to an
  `extern fn` of its type (`coerce_base`, lowered to `KR_FN_VALUE` typed
  `extern fn`, emitted as `(void *)&sym`); nothing else does, and a
  `ref fn` never does. An `extern fn` is a `void *`, and a call of one
  (`unsafe`) casts it to the C function pointer type of its signature.
- **Objects given to C** (13.6). `ref_into_raw`, `ref_peek_raw`,
  `ref_from_raw` and `shared_peek_raw` are `KR_MANAGED` with `KM_RAW_GIVE`,
  `KM_RAW_PEEK` and `KM_RAW_TAKE`; `shared_into_raw` and `shared_from_raw`
  are casts, a `shared` object's count being frozen and shared by every
  task. `ref_into_raw` needs the target type `@exposed` (`not-exposed`).
  Each thread keeps a table of the objects of its heap that C holds counts
  of, with the counts (`bhop_raw`, open addressing with backward-shift
  deletion): give adds one and a reference count, take removes them, and
  peek and take panic with `raw-wrong-heap` for an object that is neither
  in the table nor frozen. A task ends at the closing brace of the
  function it runs (the spawn thunk and `bhop_main` call `bhop_raw_end`
  with that location; a spawned `shared fn` value reports the spawn's)
  and panics with `c-counts-held` while the table is not empty. A stopped
  task whose table is not empty leaks its heap (section 7.6).
- **Raw slices** (13.1). `raw_slice(owner, p, n)` and
  `raw_slice_mut(mut owner, p, n)` are universe builtins
  (`check_raw_slice`). Lowering takes `&owner` (`&mut owner`) into a
  temporary and makes `KR_BUF` `KB_RAW_SLICE` of that reference, the
  pointer and the length. The borrow checker needs no rule of its own:
  the slice reads the reference temporary, so by the transfer (5.8) it
  holds that temporary's `REF` loan of owner's place, whatever owner's
  type, and returning it asks the source predicate about owner's place,
  as `return &owner;` would. Code generation makes the slice of the
  pointer, after a check that panics `invalid-argument` for a null
  pointer with a nonzero length.

## 3. Declarations, names and types

### 3.1 Declarations

`program_collect` makes one `Decl` per module-level declaration, in module
order, then file order (path order), then source order, so "the second in
source order" of `duplicate-declaration` (10.1) is simply the second one
met. Methods (`fn T.m`) are collected in a second pass, because `T` may be
declared later or in another file; they go into `T`'s `methods` map, not into
the module namespace. Struct and union fields and enum variants are stored in
`Program.fields` and `Program.variants`; a declaration holds the range
(`first`, `count`) and a name map (`members`).

A module-level tuple `let` (`let (a, (_, b)): T = init;`, 4.6) becomes one
hidden, unnamed `LET` of the whole tuple and one `LET` per name, whose
`whole` and `path` select its element. The hidden one is resolved, checked
(`tuple-pattern-arity`) and evaluated once; each name takes its element's
type and value, and is a module-level variable of its own in C.

Attributes (4.7) are checked where declarations are collected
(`check_attributes` in `program.c`): `unknown-attribute`,
`duplicate-attribute`, `misplaced-attribute` (against a table of the
declaration kinds each attribute applies to; `@extensible` also needs a
`pub` enum) and `invalid-attribute-argument`. `@packed`, `@extensible` and
`@deprecated` become flags in `Decl.attrs`; the argument of `@align` is a
constant `usize` expression, evaluated in `program_resolve` into
`Decl.align` or `Field.align`, and must be a power of two. A use of a
`@deprecated` declaration from outside its own item warns `deprecated`
once per use site (`note_use`). A `@deprecated` field or variant
(`Field.deprecated`, `Variant.deprecated`) warns the same way at each
access, initializer, variant value or pattern that names it from outside
its type's item (`note_member_use`); the sites warned about are a hashed
set per file (`deprecated_uses`), so a file with many uses costs linear
time. `@align` on a payload field raises the field's alignment in the
variant's layout and in its `TY_PAYLOAD` struct, as on a struct field.
Decorators (unknown attributes on functions, 4.7) are not implemented. Function bodies are checked even
when signatures had errors, since anything of type `TY_ERROR` checks
silently.

### 3.2 Name lookup

Lookup of a name in a body, innermost first:

1. locals (the checker's scopes);
2. the imports of the file (`lookup_file_name`);
3. the module's declarations, from any of its files;
4. the universe: primitive types, the vector, matrix and complex aliases
   (`f32x4`, `f32x4x4`, `c64`), the built-in functions (`kprint`, `sizeof`,
   `alignof`, `panic`) and the built-in generic types (`vec`, `mat`,
   `complex`, `Range`).

The name `builtin` comes before all of these (`NK_BUILTIN_NS`, `P_BUILTIN_NS`
in the checker): `builtin.x` looks `x` up in the universe only
(`lookup_universe`), so it reaches a predeclared name that the module hides
(4.1), in types (`builtin.i32`, `builtin.vec[f32, 4]`, `enum E:
builtin.u8`, `: builtin.Format`) and in expressions
(`builtin.panic(...)`, `builtin.vec[f32, 2](3)`). No declaration may take the
name: a module-level declaration (`reserved_name`, with the built-in type
names), a local or any other binding of a body (`declare`) and an import
(`bind_import`, which then binds nothing) are `duplicate-declaration`.
Fields, variants and loop labels are none of these (4.1) and may.

The predeclared interfaces of 8.5 are not in the universe: they are named
in a type's list of interfaces and in constraints (`resolve_bound`), as
`TY_IFACE` types with `TYF_PRED` and their `PredIface` in `n`. A bare
`Format` there means the predeclared interface only when the file's
imports and module do not hide it (`names_interface`, `names_predeclared`,
which `lists_interface` and the `kprint` check use);
`builtin.Format` always does. A name that names nothing is
`undefined-name`, and something that is not an interface is
`not-an-interface`. `check_interface_list` checks the list when the type
is resolved: every interface listed, user, generic or predeclared,
must be satisfied by the type's written methods (`does-not-conform`,
section 4.9); nothing is derived (section 4.10). A union lists none.

`a.b` where `a` is an import looks `b` up with `lookup_module_member`, which
reports `not-public` from another module and `undefined-name` when it does
not exist. A local never takes the name of an import (`shadows-import`, the
checker's job; `file_imports_name` tells).

### 3.3 Types

Types are interned (`types.h`): a `TypeId` is an index into one store, and
structurally equal types have equal ids, so type identity (3.10) is `==`.
The primitive types have fixed ids equal to their kind (`TY_I32` is both).
Constructed kinds: `ARRAY`, `SLICE`, `BORROW` (with a mut flag), `OPTIONAL`,
`ERRUNION` (`T ! E`: `a` the value type, `n` the error type), `TUPLE`, `RANGE`, `VECTOR`, `MATRIX`, `COMPLEX`, `FN` (result and
`(type, mode)` pairs), and the nominal `STRUCT`, `ENUM`, `UNION`, `DISTINCT`,
one id per declaration. Aliases have no id: an alias resolves to what it
names. `TY_ERROR` is the type of anything that failed; every check accepts
it silently so one mistake is reported once. `TY_VAR` is an inference
variable of the checker (section 4); none survives checking.
`TY_UNTYPED_INT` and `TY_UNTYPED_FLOAT` are the declared types of untyped
`const`s. `TY_ANYERROR` is the predeclared `Error` (9.5), a leaf type that
the universe scope names `Error`; a module may declare its own `Error`,
which hides it in that module only.

`program_resolve` resolves every signature, field type and declared type with
`resolve_type`. Aliases resolve on first use (they may refer forward); the
aliases being resolved form a stack (`Program.alias_stack`), and meeting
one of them again reports `recursive-struct` on every alias from it to the
top of the stack, the whole cycle. A name used as a type that names a
function, a constant, a `let`/`var`, a module or a unit variant
(`E.Unit`) is `not-a-type`; one that names
nothing is `undefined-name`. Array lengths in types are constant
expressions; `resolve_type` asks the env's evaluator, or
`check_array_length` (`check.h`) for signatures.

Indirect enum fields and `recursive-struct` (4.4), in one pass
(`mark_cycles`): a graph whose nodes are the struct, union, enum and
distinct declarations and whose edges are by-value containment (through
arrays, tuples, optionals and payloads, not through slices or borrows),
and its strongly connected components (iterative Tarjan). A payload field
or value variant's value of enum E whose edge stays in E's component
contains E, and is marked `Field.indirect`. The components of the graph
without the indirect fields' edges are the cycles left: every declaration
on one is reported and marked `recursive`, and layout refuses it. The
pass runs once over the declarations of `program_resolve`, then over the
instantiations made later, each batch once, when the outermost
`instantiate_type` returns (`program_mark_instances`): an earlier
declaration never contains a later one, so the edges to earlier ones are
left out and every declaration is in one pass. An instance's fields are
decided on its own arguments: the `Some(T)` of `Opt[S]` in
`struct S { o: Opt[S]; }` is indirect, that of `Opt[i32]` is not.

An indirect field is a pointer to its *box*, a heap copy of its value
(`bhop_box_new`, made where an aggregate builds the field). `type_class`
joins an indirect field as owned (never plain), and `type_needs_drop`
holds for its enum. In C, a place through an indirect field is
`(*x.f_name)`. A move out of one (a `KO_MOVE` operand) frees the box
after its statement and leaves the pointer null (`bhop_box_free`); a
statement storing into one makes the box again if it is null
(`bhop_box_ensure`); a drop of one (`KS_DROP`, drop glue) destroys the value
and frees the box (`bhop_box_drop`), and skips a null box. The borrow
checker sees the field as any other, so no null box is read. `bhop_box_drop`
destroys boxes nested to any depth with a heap stack of boxes, not C
recursion: each box type has step glue (`kbstep_<h>`, `CK_BSTEP`), its drop
glue in steps, flattened through the structs, payloads, enums (guarded by
their tags), tuples and optionals that hold a box in their own storage,
which returns at each box it meets so the runtime destroys the box first
and then resumes (7.4 order). Step glue is copied into each unit of code
that names it, as free glue is (9.8): whether a type is ever boxed is
decided by the enums that hold it, such as `Opt[S]` in `struct S { o:
Opt[S]; }`, whose unit is not the type's. A box reached through anything else, such as
a `List` of the enum, is destroyed by that part's drop glue, by C
recursion. Free, trace and finalization glue follow boxes recursively. A
move out of a part *inside* a boxed value leaves the box to the partial
destruction of its owner (`expand_drop`), which frees it (`KS_DROP` with
`KDROP_BOX`) after destroying the parts left in it.

Each interned type carries its depth (3.10, `Type.depth`, computed from
its components when it is interned; a constant argument is no component)
and whether it mentions an inference variable (`Type.has_var`), so
`zonk` and the variable checks skip types without one in O(1). A
written type deeper than 64 is `type-too-deep` where `resolve_type`
meets it, and so is a binding whose inferred type is (`check_binding`);
for instances, see 4.9. Generic aliases (`type Pairs[T] = ...`) resolve
their target once with their own parameters, and each use substitutes
its arguments (`resolve_generic_type`); a generic alias written without
arguments is `type-argument-count`.

`E.Variant` used as a type is the variant's payload type, `TY_PAYLOAD`
(enum, variant): a struct type with the variant's fields, the type of a
payload binding too. A union's fields must be plain (`non-plain-union-field`,
checked by `type_class` once every type is resolved) and have no defaults
(`union-field-default`).

`type_class` (plain, managed, owned or second-class, 7.1) is memoized
per type. A type whose class depends on itself, as `Tree[T]` holding a
`List[Tree[T]]` does, is decided coinductively: a type still being
decided counts as plain, and the types that depend on each other (a
strongly connected component, found as by Tarjan's algorithm on the
recursion stack) all take the class of the first, since each contains
the others. Before `program_resolve` has found every `drop` method and
recursive type (`Program.cycles_checked`), what one call learns is
forgotten when it returns. Bound: each type's components are visited
once per memo lifetime.

Every other question asked recursively of a type's structure is
memoized per type too, since nested tuples and arrays share components
(a type built as `(T, T)` repeated 32 times is 32 types deep but has
2^32 paths): whether it needs drop glue (`needs_drop`,
`TypeStore.drop_memo`), its layout (`TypeStore.layout_memo`; failures
other than "too large" are not stored, since they are reported where
they are found), whether it is open (`type_is_open`,
`TypeStore.open_memo`), and in the checker which operators it supports
(`supports`, `need_compare`: a memo per query). `type_name` stops at
4096 bytes and ends the text with `...`. Bound: each question visits a
type's distinct components once.

### 3.4 Layout

`type_layout` computes size and alignment, because `sizeof` and `alignof` are
constant expressions (5.9) and cannot be left to the C compiler. The C
emitter asserts with `_Static_assert` that C agrees, for every type it
emits.

| Type | Layout |
|---|---|
| `bool`, `char` | 1, 4 |
| integers, floats | their width; `i128`/`u128` align 16; `isize`/`usize` 8 |
| `[N]T` | N times T |
| tuple, struct | C rules: members in order, each aligned, size rounded up; `@packed` drops the padding and aligns to 1, `@align(n)` on a field or the struct raises its alignment (GCC's and Clang's `packed` and `aligned` attributes, which the emitter writes) |
| union | C rules, with `@align` as for structs |
| `?T` | `{ bool has; T value; }`; for `?ref T` and `?Weak[T]`, the reference itself (section 5.9); `null` is all zero |
| `ref T`, `Weak[T]` | a pointer to the object's value: 8; `ref dyn I` and `ref fn` add a table or code pointer: 16 (section 5.9) |
| `T ! E` | `{ bool err; u32 trace; union { T value; E error; }; }`, without `value` when T is `void` or `never`; `trace` is the last location of the error's return trace (section 7); an error held out of line (section 5.6) is `E *error`. The value and the error share their bytes, so `i64 ! E` with E out of line is 16 bytes and is returned in two registers: 8 |
| `Error` | 48, 16: the runtime's `bhop_error` (section 7), a tag and a 32-byte value (a `str` is the largest) |
| C-style enum | its integer type |
| payload enum | `{ tag; union of the payload structs }`, the tag being the smallest of u8, u16, u32 that counts the variants ; an indirect field (4.4) is a pointer: 8 |
| `vec[T, N]` | N rounded up to a power of two, times T; aligned to its size, at most 64 (the target maximum, test contract 2); emitted as `struct __attribute__((aligned(A))) { T a[N']; }` |
| `mat[T, R, C]` | C columns of `vec[T, R]`, emitted as `{ column a[C]; }` |
| `complex[T]` | `{ T re; T im; }` (emitted as `T a[2]`) |
| `[]T` | `{ pointer; u64 length }`: 16, 8 |
| `str` | `{ pointer; u64 length; buffer }`: 24, 8; `buffer` holds the atomic count of a string made at run time (7.8), which its slices share, and is null for a literal |
| `&T` | a pointer: 8 |
| `Range[T]` | `{ T first; T last; u128 stride; bool desc; bool empty; }` (section 5.2) |

No type may be larger than `TYPE_MAX_SIZE`, 2^47 bytes (the user address
space of x86-64 and AArch64 Linux), bhopc's maximum object size; every size
computation is checked against it, so none can overflow. 5.9 makes a larger
type an error: `type_too_large` tells it from a type with no layout, and
`sizeof` or `alignof` of such a type, and every KIR local and module-level
variable of one, are `type-too-large`. `@align(n)` above 2^28 is reported
as not implemented. Values that fit the limit but not the stack (a local
array of a gigabyte) overflow the stack at run time (section 7).

## 4. The checker

`check.h` is the interface and `check_internal.h` what the checker's files
share. `check.c` holds the checking context (`Checker`), inference
variables, constant evaluation, module-level constants, enum values, field
defaults and `check_program`; `check_expr.c` the expressions;
`check_stmt.c` scopes, statements and function bodies; `check_match.c`
patterns, `match` and the exhaustiveness analysis; `check_simd.c` vectors,
matrices and complex numbers; `check_contract.c` the expression of
`assert` and pure code (section 4.8); `check_generic.c`
generic uses, inference through constraints and the moves of type
parameters (section 4.9); `check_format.c` literal format strings
(section 4.11); `exact.c` exact arithmetic. `generics.c` (beside
`program.c`) substitutes type arguments, instantiates generic types and
answers conformance questions. `check_program` first evaluates enum values, field defaults
and module-level `const`, `let` and `var` initializers (each lazily, on
first use, with cycle detection), then checks every function body.

A `Checker` is one context: a function body, or one module-level
initializer, field default, enum value or array length. The side tables
are per file (`FileTables`), shared by every context of the file, since
each node belongs to exactly one context. A body's `CheckedBody` points
into them. Bodies using constructs outside the subset implemented so far
(tasks, `ref`, owned containers and more) are reported as not
implemented. Such a construct must not cause a later
false error either, which would turn exit 2 into a wrong verdict (exit 1):
a not-implemented expression has type `TY_ERROR`, which checks silently;
a constant converted to an optional or error union at module level is
reported as not implemented rather than as a type error. Vectors, matrices and complex numbers are
checked in `check_simd.c` (section 4.6). A function imported from C
(section 2.1) is checked as an `unsafe fn`.

### 4.1 Output

For each function body, a `CheckedBody` of side tables indexed by `NodeId`
(the AST is never modified): `node_type` (final types, no variables),
`node_coerce` (implicit conversions), `node_res` (what a name, member, call
or pattern refers to) and `node_const` (the value of every constant
expression), plus the list of locals. Module-level constants get their
values in `CheckResult.decl_const`; enum values go into `Variant.value`.
Lowering relies only on these tables and the AST.

### 4.2 Expected types and inference

Checking is bidirectional: `check_expr(node, expected)` returns the node's
type, where `expected` is the type the context wants or none. Expected types
flow into literals, `.Variant`, `.{...}`, `null`, `if` and `match` arms, array
elements and arguments. In a comparison, the operand that is not a `.Name`
is checked first and gives the other its expected type (5.4).

Untyped constants (2.7) get an inference variable (`TY_VAR`, numbered per
body) with a class: integer or float. Unification binds a variable to a
concrete type when its class allows it (integer: any integer, float or
numeric distinct type; float: any float or float distinct type), merges two
variables (integer with float gives float), and reports
`float-constant-to-integer` when a float-class variable meets an integer
type, except one a local holds (`InferVar.held`): that binds to the
integer type, and each float constant reports the error itself, at the
constant (2.7). The substitution is per body; at the end of the body every unbound
variable defaults (integer to `i64`, float to `f64`), and all side-table
types are resolved through the substitution. This covers "later uses"
(`var sum = 0; sum += x;` with `x: u32`), including the variable of a `for`
over a range of literals (5.13). An untyped module-level `var` or `let`
takes its type from its initializer the same way.

The operand of `as` gets no type from the conversion. An untyped constant
operand does not take its default type either (5.6): `check_cast` converts
its exact value at once (`eval_untyped_cast`), as an integer or as a float,
into the target or, for a distinct target, into its underlying type, and
the result is a typed constant. So `16777217 as f32` rounds to 16777216,
`1.5 as i32` is 1, `18446744073709551615 as u64` is valid, `5 as Meters`
is a `Meters`, and `300 as u8` is `constant-overflow`. The operand keeps
an unused variable, which defaults like any other.

Checks that need the final type of an operand (unary `-` on a signed type,
integer-only operators, the validity of `as`, `kprint` arguments) are
recorded as `Deferred` entries and run after defaulting. So are the
comparisons that may call a method (`DF_COMPARE`, `DF_COMPARE_ORD`: once
the operand type is closed, `need_compare` enqueues the `eq` or `cmp`
instances of every struct or enum inside it) and a conversion to `Error`
from a type that still has variables (`DF_TO_ERROR`, which runs
`error_converts` on the final type), and the zero value of an empty
`[N]{}` whose element type is still a variable (`DF_ZERO_VALUE`).

A tuple literal checks each element against the matching element of the
expected tuple type, and an element whose expected type is an optional,
an error union, a `dyn I` or a slice converts to it (8.2 rule 1), so
`let t: (?i32, dyn Format) = (1, x);` holds a `?i32` and a `dyn Format`.
An array literal without a length (`[]T{ ... }`) is `type-mismatch`: a
slice type has no literal (5.8).

An array literal's length may be `_` (`check_array_lit`): it is the number
of elements, and `[_]T{}` is `cannot-infer-type`. Anywhere else, a type
`[_]T` is `cannot-infer-type` where `resolve` meets it (program.c), so
only the literal, which never resolves its length as a type, accepts it.
The parser builds `[N]{ ... }` as an `N_ARRAY_LIT` whose element type
node is 0. Its element type comes from the expected type
(`array_elem_hint`: the element of an expected array or slice, also
inside `?A` or `A ! E`), against which each element is checked with
`check_expect`. Without one, the elements are typed like the branches of
an `if` (5.12): each is checked without an expected type and the types are
joined by unification, with no conversions, but `type-mismatch`. So
`[_]{ E.A, .B }`, `[_]{ v, .{ ... } }` and `[_]{ o, null }` are errors,
as in an `if`, whatever the order of the elements. Untyped constants stay variables
and default as for `let x = 10;`; with no elements, the element type is a
fresh `VC_ANY` variable, fixed by later uses or reported as
`cannot-infer-type` at the literal.

A payload pattern binding (`Circle(c)`) is not a copy: it is an alias of the
matched value (`LK_PAYLOAD`) whose type is `TY_PAYLOAD` (enum, variant),
the type `E.Variant` names. The place of the binding is the matched place
with a `KP_PAYLOAD` projection; its fields are `KP_FIELD` projections of
that, and the binding is also a whole value (a C struct `T<id>`, the
member `u.v<variant>` of the enum's C struct).

A `match` statement, a `match` expression and a `select` have one
written form (6.6, 5.12, 11.5): `parse_arm_body` reads the body of an arm,
an expression, a jump without its `;`, or a block that may end in an
expression, and the comma after it, which may be left out after a block
body and after the last arm. In a `match` statement and a `select` no arm
gives a value, so the parser stores an expression body, and the
expression a block body ends in, as an `N_EXPR_STMT`: the checks of 6.9
(`invalid-expression-statement` in syntax_check.c, `unused-result` in
`check_stmt`) then apply to it as to any expression statement, and
nothing after the parser tells these arms from statements. In a `match`
expression a block body is an `N_BLOCK` whose `b` is its final
expression. `check_value_block` types it: the final expression is
checked against the arm's expected type and stands for the arm when the
arms are joined (`bodies[i]` in `check_match`), so an untyped constant
there is an untyped constant arm and a `branch-type-mismatch` is
reported at it. Without a final expression the block is `never` when
its end is unreachable and `void` otherwise; `end_unreachable`
(check_stmt.c) decides that by the rules of 6.7 as rules of the written
program, since KIR, which reports `missing-return` from the control-flow
graph, does not exist yet when the arm is typed. `lower_into` lowers a
block body: the value moves into the match's result before the block's
locals and temporaries are destroyed (7.8).

`if let (p = v)` (6.4) checks like one match arm (`if_let_open` and
`if_let_close` in `check_match.c`): the pattern's bindings are in scope in
the first block only, and an unused one is `unused-binding`. It lowers to
the arm's pattern test, falling through to the next `else if` or `else`.
A `for` loop over a sequence of
tuples may bind a tuple pattern, checked like a `let` tuple binding
(`tuple-pattern-arity`) and lowered with the same `bind_destructure`.

Unions (3.9): a literal names exactly one field (`union-literal-fields`)
and is not a constant expression, since `ConstValue` cannot say which
field it sets. Reading a field needs `unsafe`, as does calling an
`unsafe fn`, whose body is an unsafe context; writing one does not. The
places a plain `=` writes (the target and the bases of its field, tuple
and index projections, not its index expressions) are flagged
`NFL_WRITE` before the target is checked; every other access to a union
field, including the target of a compound assignment, is a read and
reports `unsafe-required` outside `unsafe`.

Ranges (5.13) are values too: a range expression is checked by
`check_range_iter`, which takes the static forms (a range, or `.rev()` and
`.step(k)` of one); `r.contains(x)`, `r.len()`, `r.rev()` and `r.step(k)`
work on any range value, and `a.contains(x)` on arrays and slices whose
elements support `==`. A `for` over a range value that is not a static
form advances it in place (a `var`, or a temporary copy); over a `let` it
is `mut-borrow-of-immutable`.

### 4.3 Constants

Untyped constant expressions are evaluated exactly: integers as
arbitrary-precision integers, floats as exact rationals (a literal such as
`0.1` is the rational 1/10). The value is recorded with its variable; after
defaulting, each is checked against its final type: `constant-does-not-fit`
when an integer is out of range or a float rounds to infinity,
`float-constant-to-integer` when a non-integer value meets an integer type.
Rounding a rational to `f32`/`f64` is round-to-nearest-even, done with
integer arithmetic, not with `strtod` of a decimal string. Typed constant
expressions (5.9: anything with a typed `const`, `as`, `sizeof`, `alignof`,
`len()`, or a vector, matrix or complex literal or broadcast) are evaluated in their type, and overflow is
`constant-overflow`. A `let` is never a constant. Typedness is the node
flag `NFL_TYPED`: set on typed `const` uses, `sizeof`, `alignof`, `len()`,
`as`, and vector, matrix and complex literals and broadcasts, which name
their type, and passed up by the evaluator (`Checker.typed_acc` collects it
from the operands). A float operation with finite operands, at least one
typed, whose result is infinite or NaN is `constant-overflow`, and so is
each step of a constant matrix product or complex `*` and `/` (`float_op`),
in a constant or in a function body: `f32x2{ 0, 1 } / f32x2{ 0, 1 }` is an
error, and a NaN lane at run time needs a `let` operand. A float → float `as` of a finite constant, typed or
untyped, that gives infinity is `constant-overflow`; integer → float never
is (5.9).

Exact values are bounded as 2.7 says: an integer by 512 bits of
magnitude (`EXACT_INT_BITS`) and a float's numerator and denominator by
2048 bits (`EXACT_FLOAT_BITS`). A literal or an operation whose exact
result exceeds them is `constant-too-large` (`fold_untyped`,
`exact_within_bounds`), reported once per constant expression: the
operations above a failed operand fail silently
(`Checker.quiet_too_large`). So every untyped operation costs at most a
fixed number of word operations.

Evaluation is a second phase: the checker records constant nodes in
completion order and, once types are final, computes each one's
`ConstValue` from its children. Array lengths and local `const`s are
evaluated as soon as they are checked, since types depend on them.
Constant structs, arrays, tuples and variants (field defaults, zero values)
are `CV_AGGREGATE` values.

### 4.4 Matches

`analyze_match` runs after the body, with final types, and follows 6.6
("Checking exhaustiveness"). Patterns are put in normal form (`MPat`:
wildcard, interval, variant, tuple, opaque literal; `null` and `some`,
`ok` and `err` are the variants of an optional or error union column).
`U(P)` is the procedure of 6.6: each evaluation counts `r + 1` steps for
its `r` rows, every specialized matrix is evaluated (no short-circuit),
and past 1,000,000 steps the match is `match-too-complex`. Rows are cons
lists (`Cell`) shared between a matrix and its specializations, so a
specialized row costs its new sub-patterns. An enum column groups its
rows by variant in one pass (epoch-stamped slots per variant, then a
counting sort); an `@extensible` enum is never complete outside its
module. An integer, `char` (in ranks that skip the surrogates) or `bool`
column is complete when its sorted intervals cover every rank, and is
split into the elementary intervals between the interval bounds, swept
once with the set of intervals that hold the current one. Guarded arms
count only for reachability. Nesting deeper than 10,000 levels is not
implemented. Bound: the steps 6.6 counts, plus a sort per interval
column.

An arm is `unreachable-arm` when one earlier arm without a guard covers
each of its alternatives (6.6's narrowed rule). The alternatives of
earlier unguarded arms are kept in a discrimination trie over their
patterns in preorder: a wildcard edge, tuple and optional/error-union
edges, a hash of variant and literal edges, and, per node, a treap of
interval edges keeping the largest upper bound of each subtree, so that a
query follows only the edges that can cover. A missing value is
`non-exhaustive-match`. Bound: per arm, its size times a logarithm per
interval step for the literal, range and variant tables 6.6 has in mind
(an arm of wildcards can visit many trie paths; the 6.6 step limit does
not bound that).

### 4.5 Checker duties in milestone 2

All of these are implemented: Scopes and `duplicate-local` (parameters belong to the outermost block),
`shadows-import`, mutability (`assign-to-immutable`,
`mut-borrow-of-immutable`, `missing-mut-marker`, `unexpected-mut-marker`),
struct literals (`missing-field`, `private-field`, `private-construction`,
field defaults), operators (`operand-type-mismatch`, `invalid-operand-type`,
`condition-not-bool`), conversions (`invalid-conversion` per the table of
5.6), indexing (`index-not-usize`), `array-literal-length`, `match`
(exhaustiveness, `unreachable-arm`, `unused-binding`,
`binding-in-alternative`, `tuple-pattern-arity`), labels
(`break-outside-loop`, `undefined-label`), `return-mismatch`,
`branch-type-mismatch`, `unused-result`, `assign-to-call-result`,
`unsafe-required` for module-level `var`, union field reads and `unsafe fn`
calls, unions (`union-literal-fields`, `union-field-default`,
`non-plain-union-field`), attributes (section 3.1), constant float
operations whose result is infinite or NaN (`constant-overflow`, 5.9), and `kprint`
(`kprint-argument-count` counting `{}` with `{{`/`}}` as text, and
`kprint-argument-not-format` for arguments that are not plain `Format`
types). `use-before-assign` and `missing-return` are not the checker's: they
run on KIR (5.3).

### 4.6 Vectors, matrices and complex numbers

`check_simd.c` holds the rules of 3.3 and 5.3 for these types, called from
the expression checker at fixed hooks: `simd_binary` (lane-wise operators,
scalar broadcast on either side, the lane-wise comparisons `.==` `.!=`
`.<` `.<=` `.>` `.>=` giving masks `vec[bool, N]` (`BOP_LANE_EQ` ...
`BOP_LANE_GE`, `invalid-operand-type` on anything but vectors; `bop_base`
maps one to its plain comparison), `&&`/`||`/`!` on masks, shifts with a
scalar or vector amount of any integer type, `m * m` and `m * v` with
`matrix-dimension-mismatch`, complex `* /`, and `==`/`!=` of two vectors,
matrices or complex numbers of one type giving `bool`, with no scalar
broadcast; `<` `<=` `>` `>=` on vectors are `invalid-operand-type`, and
`?vec == vec` goes the optional way of 5.4. Vectors, masks included,
satisfy `Eq` (`pred_sat`) and compare as elements of arrays, tuples,
optionals and derived `eq` by `==`;
compound assignment uses the same table and requires the result to be the
target's type), `simd_unary`, `simd_cast_valid` (vector to vector of as
many lanes, lane by lane), `simd_literal` (all lanes or columns, or none;
complex parts named `re`/`im`, recorded as `RES_FIELD` 0/1),
`simd_broadcast` (`T(s)`, the callee marked `RES_TYPE`), `simd_member`
(swizzles of 1 to 4 of the letters `xyzw` on vectors of up to 4 lanes, and
`re`/`im`, recorded as `RES_SWIZZLE`; a swizzle is a place, assignable when
its letters are distinct), lane indexing (a vector's lane, a matrix's
column; `usize` index, bounds-checked, a place when the base is) and the
builtins `all`, `any` and `blend` (`blend` operands of different types are
`operand-type-mismatch`; a shift amount that is not an integer or integer
vector is `invalid-operand-type`, one with another lane count
`operand-type-mismatch`). The constant evaluator applies every operator
lane by lane with the scalar rules (so an overflowing lane is `constant-overflow`), computes
complex products and quotients with the formulas of 3.3 and matrix
products in the order of section 6, and folds literals, broadcasts,
swizzles, parts, lanes `v[i]` and columns `m[c]` (5.9; `m[c][r]` is a lane
of a column). A constant index past the end gives no value: in a body the
node is left to run time, where it traps; where the value is needed now
(a `const`, an array length, a field default, an enum value),
`require_const_value` finds the innermost index whose operands have values
and reports it as `constant-index-out-of-bounds` (5.9).
`-c64{}` has `-0.0` parts (`Exact.negz` keeps the sign of zero through
exact arithmetic).

Generic vector code (8.5) writes `vec[T, N]` with `T` a type parameter
under `Integer` or `Float` and `N` a constant parameter of type `usize`
(`generic_vector` in `program.c`). Such a type is a `VECTOR` whose lane
type is the `TY_PARAM`, and whose count, like an array's, is the
parameter itself when the type has `TYF_PLEN` (`type_vector_plen`, which
gives a plain vector once the count is a constant); substitution,
unification (`vec[T, N]` against `f32x4` binds both), zonking and the
open checks handle it as they handle `[N]T`. In a generic body such a
vector (`simd_generic`) takes `==`, `!=`, the lane-wise comparisons, and
the arithmetic and bitwise operators that its lane parameter's
constraints provide (`lane_supports` asks `param_supports`), with a scalar
`T` or a literal broadcast; masks come out as `vec[bool, N]`
(`type_vector_like`). Shifts, `&&`/`||`, unary operators, literals `vec[T,
N]{...}`, swizzles and `blend` of these vectors, a lane type parameter
under `Number` or `Eq` alone, a count parameter of another type than
`usize`, and an instantiation with a count outside 2 to 64 are not
implemented; `as` between them and counts computed from parameters work
(section 4.13). Instances are concrete, so lowering never sees them.

### 4.7 Optionals, error unions and deferred statements

Milestone 3, first part (chapters 3.10, 5.4, 5.10, 6.6, 6.8 and 9).

- **Conversions.** `coerce_to` converts `T` to `?T` and `T` to `T ! E`, one
  level, and `T` to `?T ! E` through `?T` (`return v;` in a function
  returning `?T ! E`), and records the target type in `node_coerce`. A
  converted constant has no `ConstValue` of the target type, so it stops
  being a constant for its parents (`is_const`): `[4]?i32{ 1, null }` is
  built at run time. `null` takes its optional type from the expected
  type, or from the value type of an expected error union.
- **Comparisons.** `==` and `!=` work on optionals whose element type
  supports them; between `?T` and `T`, in either order, the `T` converts
  (5.4). `x == null` works for any optional. Optional comparisons are never
  constant.
- **`??`** needs an optional on the left (`coalesce-not-optional`); the
  right side is checked against the element type, may be `never`
  (`return`, `fail`, `break`, `continue`, `panic`), or may have the left
  side's own type, which keeps the result optional.
- **Errors.** `try` (`propagate-outside-error-union`, `try-without-error`;
  see the next item), `fail` (`fail-outside-error-union`) and
  `catch` (`catch-not-error-union`; the binding is a local whose node is
  the CATCH node, and `node_res` of that node is the local; the binding's
  name is a BIND_NAME node of its own, where `unused-binding` and
  `duplicate-local` are reported, and likewise for `errdefer (e)`). At
  an unwrap of `try` and at `fail`, error types must match
  (`error_conv_into`, which records `RES_NONE`); a different error type
  is `error-type-mismatch`. Crossings use explicit constructors or ordinary
  function calls. `error_converts` (program.c)
  says which types convert to `Error`: the printable primitives, and
  sendable types that conform to `Format` (section 4.11). `main` may return
  `void ! E` or `i32 ! E` when E converts to `Error` (`invalid-main`).
  A `catch` handler block must not complete: kir_check_body reports
  `catch-handler-completes` (5.3) at the block's closing brace. Where a
  `?T` or `?T ! F` is expected for a left operand `T ! E` (T not an
  optional, the expected type already known), `check_catch` types the
  `catch` and its handler as `?T`, so `catch null` works (9.4), and
  `lower_catch` wraps the success value with `KR_OPT_SOME`.
- **Jumps as branches.** `parse_branch` reads either branch of an `if`
  expression as a jump (`return`, `fail`, `break`, `continue`) or an
  expression; a jump node checks as a statement and has type `never`
  (5.12). After `catch`, an `if` is read as a whole expression, the
  handler (9.4). A `return` or `fail` operand in the first branch ends
  at `else`, which continues no expression.
- **`try e`** (9.3) is the TRY node over the expression e. `check_try`
  raises `try_depth` and checks e; at the end of `check_expr`, a node
  checked inside it whose type is an error union is *unwrapped*
  (`try_unwrap`) unless its position takes the union as it is: the left
  of `catch` and a `match` operand set the one-shot `keep_union` (a
  parenthesis passes it to its operand), an expected error union keeps it
  too, and the operand of `try` itself is always unwrapped
  (`force_unwrap`). The receivers of a MEMBER spine, which `check_member`
  walks without `check_expr`, are unwrapped there. The AST is not
  changed: the unwrapped node gets `NODE_UNWRAP` in `node_flags` and the
  success type in `node_type`, and `CheckedBody.unwraps` (by node,
  `unwrap_at`) records its raw type and, per nested union layer, the
  error conversion. Blocks and function literals suspend `try`
  (`try_suspend`, `try_resume`), since their statements use `try`
  themselves. A `try` with no unwrap, or inside another `try`'s operand,
  is `try-without-error`; errors about one unwrap are reported at its
  last token (`kerr_end`), also a conversion to `Error` decided after
  inference (`DF_TO_ERROR_END`). An unwrap is a value: `place_status` gives
  `PS_NOT_PLACE`. Which nodes are unwrapped is decided on a generic
  function's definition, where a value of a type parameter's type is no
  union and an expected type parameter expects none (OC14): an instance
  unwraps exactly the nodes its definition does, as many layers
  (`generic_body`, which keeps each definition's `CheckedBody` and checks
  one from the build cache once, its diagnostics dropped, before its
  first instance).
- **Optional chains and `!`** (5.5). `a!` is an UNWRAP node, and each
  `?.` or `?[` link of a chain is an UNWRAP with `NF_CHAIN` (`a?` in
  front of the `.` or `[` that follows); the parser wraps a postfix
  expression that has a link in a CHAIN node. `check_unwrap` gives the
  optional's element type (`unwrap-non-optional`, `chain-on-non-optional`,
  `chain-on-error-union`), and `check_chain` an optional of its operand's
  type, never nested, or `void`: flattened when that type is optional as
  known at the chain, so one still to be inferred is wrapped (OC15), and
  an instance flattens as its definition did. `a!` is a place when a is
  (`place_status` walks through it); the value at a link is
  `PS_IMMUTABLE`, as a `let` is, unless it is reached through a
  reference. `immutable_slug` turns the immutability errors of a place
  reached through a link into `chain-not-assignable`, and `chain_target`
  reports a CHAIN that is assigned or lent mutably.
- **Patterns** (6.6). `ok(p)` and `err(p)` match error unions (`node_res`
  `RES_VARIANT` 0 and 1, the sub-pattern in the node's `b`), `null`
  matches an absent optional, and any other pattern against `?T` looks
  through the optional: a name binds the `T` one level down, other
  patterns look through as many levels as they need. The looked-through
  type is the pattern's `node_coerce`. The exhaustiveness analysis treats
  an optional as two constructors (`null`, present) and an error union as
  two (`ok`, `err`).
- **`defer` and `errdefer`** (6.8, 9.6). `errdefer` needs an error-union
  function (`errdefer-outside-error-union`); its binding is a local whose
  node is the ERRDEFER node. Inside a deferred statement (`defer_depth`),
  `return`, `try`, `fail`, and `break` or `continue` to a loop outside it are
  `exit-from-defer` (`defer_loops` is the loop depth where it began).
- `const` bindings of optional or error union types and constants of these
  types at module level are not implemented.

### 4.8 `assert`, pure and hermetic code

Contracts (`requires`, `ensures`, `decreases`, `invariant`), quantifiers,
ghost code and `where` refinements are removed. `check_contract.c` keeps
the expression of `assert` (14.2): it is checked like any other
expression with `Checker.contract` set to `CC_ASSERT`, and the expression
checkers apply the rules there (`purity_call`: calls only to `pure`
functions; no `mut` arguments; nothing that leaves the `assert`, such as
`try`, `return` or `fail`). `enter_contract`/`leave_contract` save and
restore the state. `pure` and `hermetic` functions are checked by the
same purity rules (`impure-call`, `impure-operation`).

### 4.9 Methods, closures and generics (milestone 4, part 1)

- **Methods** (4.3). `fn T.m` is collected into `T`'s `methods` map
  (section 3.1); `lookup_method` finds it, through the generic of an
  instantiated type. `x.m(...)` is `check_value_method`: a method with a
  receiver is checked by `check_method_call`, which passes the receiver by
  its mode (`self` borrowed, `mut self` needing a mutable place,
  `move self` moving it) and records `RES_METHOD`; an associated function
  called on a value is `unknown-member`, as is a method a constrained
  prefix (`fn Pair[A: Format, B].show`) excludes for these arguments
  (`find_method`). `T.f(...)` and `T.f` as a value resolve as paths
  (`resolve_path`). Visibility is checked against the method's module
  (`method_visible`). A method of a generic type repeats the type's
  parameters in its prefix (`resolve_tparams`): another number of them is
  `type-argument-count`; a constant parameter written without its type or
  with another one, or a constant parameter where the type has a type
  parameter, is `type-mismatch`, and the parameter keeps the type's kind
  so the body checks on.
- **Function values and closures** (3.7, 5.11). A function named as a
  value is `KR_FN_VALUE` of its instance, called through a trampoline
  that ignores the environment. A `fn` literal (`check_fn_lit`) takes its
  parameter types, modes and result from the expected function type, or
  from what it writes, with the result inferred from its body when
  unwritten; its body is checked in the enclosing context, and the
  enclosing locals it uses are its captures (`note_capture`,
  `ClosureInfo.captures`). Lowering makes a closure instance
  (`kir_closure_instance`) whose body reaches each capture through an
  environment of `&mut` pointers to the captured places (local 1), so a
  closure borrows and never allocates. Calls of function values are
  `KR_CALL` with a `TY_FN` callee. `ref fn`, `shared fn` and `extern fn`
  came later (sections 5.11 and 2.2); function values in contracts are not
  implemented.
- **Generic declarations.** A generic body is checked once in *generic
  mode* (`Checker.generic`, `subst` NULL): its type parameters are
  `TY_PARAM` types (constant parameters: `P_CONST_PARAM`, bad constants of
  their type). A `TY_PARAM` supports what its constraints provide
  (`param_provides_pred`, `param_method`, `supports`): `+ - * /` under
  `Number`, `%`, bit and wrapping operators under `Integer`, `==` under
  `Eq`, orderings under `Ord`, and the interfaces' methods, `T.f()` for
  associated functions included; anything else is `unknown-member` or
  `invalid-operand-type`. A literal of type `T` must fit every type `T`
  may be (`param_constant_fits`, 8.4). The body gets no `CheckedBody`.
- **Uses and inference** (8.2). A use of a generic function, method or
  type gets fresh inference variables for its parameters (`fresh_args`,
  `fresh_type`, memoized per node) and is recorded as a `GenericUse`.
  Arguments unify structurally with the parameter types (`check_arg`
  strict mode; an array matches a slice parameter), in the rounds of
  8.2 rule 2 (formal/core-t.md §6.5): the other arguments first, where
  an untyped constant (`untyped_const_arg`, by its form) whose parameter
  type is a bare type parameter only makes it a number, in order; then
  the `fn` literals whose parameter types are known, in scans; then the
  untyped constants; then the literals left, in scans, and the last ones
  with their open parameter types as errors. The expected type of
  the call gives at most one equation, in one step, before the arguments
  (`expect_result`, 8.2 rule 1): none for a `dyn I`; the expected type
  itself when the result is a variable; otherwise the expected type with
  `?U` and `U ! E` stripped while the result is not of that form, equated
  when the outermost constructors agree or it is a variable. An equation
  that fails is not undone (the argument or the result's conversion
  reports it), so there is no snapshot of the variables, and the cost is
  the size of the two types. After the equation, the expected type's
  open variables are *tied* (`tie_vars`), which reaches the result's
  variables too, also those equated with a part of what an open expected
  type became (`?β` peeled to `β`, then `β := List[α_T]`: `α_T` is tied,
  Q15). A method call through a receiver ties its type prefix's
  arguments too, which the receiver gives, also when they are open in
  part (Q17). A parameter type whose only open variables are tied is not
  strict (8.2 rule 2, `type_has_untied_var`). A tie is a stamp on the
  representative (`InferVar.tie`, equal to `Checker.tie_gen`); a new call
  starts a new generation (`untie_all`), so each test is O(1) and the
  strict set costs the size of the parameter types. Rule 4 of 8.2 (a variable fixed only through a
  constraint's arguments, `infer_through_bounds`) runs when the use is
  recorded (`use_generic`), which a call does after rule 1's equation and
  the strict set, before its arguments, so an argument that makes the
  trigger known fixes the parameter for the later arguments and the
  function literals (Q16). Its trigger is any known type: the method it
  looks up is a declared one that is not generic, one a type parameter's
  constraint gives (`param_method`), or one of a built-in type
  (`builtin_method_sig`, below), which conformance to a user interface
  also counts (8.3). A number still open from an untyped constant is a variable, not
  a trigger, and the defaults at the end of the body set the binding
  directly, waking nothing, so they fix nothing through rule 4 (8.2,
  2.7). A use whose constrained argument is still a variable watches it: each representative variable holds a circular
  list of watching uses (`Checker.watches`), spliced in O(1) when two
  variables merge, and binding the variable queues its uses, which
  `unify` runs before it returns (`generic_wake`). So the parameter is
  known from the first point its trigger is, for every later decision.
  A decision on a type (8.2, decisions on known types) that meets a
  variable still open, and not of a number class, is `cannot-infer-type`
  at the expression whose type it is (`type_decidable`, which binds the
  variable to `TY_ERROR` so that nothing cascades): the receiver of a
  method call or field access, the operand of `!` and of a chain's
  first link, the left operands of `catch` and `??`, a chain's last
  operation, and the expected type of `null` (through `!`) and of `.V`,
  `.V{ ... }`, `.{ ... }` and `.name(...)` (through `!` and `?`). The
  shape errors (`unwrap-non-optional`, `catch-not-error-union`,
  `type-mismatch`) are for known types, and `missing-expected-type` for
  no expected type at all.
  No type contains itself (8.2). `unify` does no occurs check, which
  would walk the bound type at every binding: a binding of a variable
  to a type that mentions variables is logged (`Checker.binds`, with the
  expression being checked, `Checker.site`, which `check_expr` and
  `coerce_to` set), and a cycle stays in the graph until the end of the
  body. Meanwhile no walk runs around one: `unify_rec` unifies each pair
  of types once per call of `unify` (a table of the pairs met, cleared
  by a generation stamp), so a pair met again, on a cycle or through
  shared parts, costs O(1), and the walks over one type (`zonk`,
  `any_var_rec`, the message defaults, `frozen_read`) mark the
  variables whose bindings they are inside (`var_enter`, `InferVar.busy`)
  and stop at one met again, `zonk` with `TY_ERROR`. Those walks also
  visit each distinct type once per outermost call (`WalkMemo`: a table
  keyed by type id, cleared by a generation stamp when the outermost
  call begins, since no binding changes during a walk): `zonk` and
  `frozen_read` keep each type's result, and `any_var_rec`,
  `default_lits` and `default_var_of`, whose visits are idempotent, the
  types walked. So `(t, t)` nested n deep costs n, not 2^n
  (scale/infer_tuple_doubling). First in
  `checker_finish`, `check_acyclic` searches the graph of the logged
  bindings depth first, each variable and each distinct open type once.
  Only when it finds a cycle does it bisect the log for the first
  binding that closed one, a walk per step (O(m log m), in a rejected
  body only), report `type-mismatch` at that binding's expression, and
  bind the variable closing each cycle to `TY_ERROR`, so the rest of the
  finish sees none. A later message that prints such a type names
  `<error>` (a `type-mismatch` that found `<error>`): `diags_write` leaves out
  every diagnostic whose message contains `<error>` when an error
  without it is reported, deciding on the whole sorted set, so the
  output does not depend on the order diagnostics were made or replayed
  from the cache, and a program whose only errors name `<error>` still
  prints them. Before, a cycle reached `generic_finish` as a type
  zonk had unrolled 200 levels: `type-too-deep` at the instance.
  At the end of the body (`checker_finish`), untyped constants default,
  and `generic_finish` zonks every use: an
  argument still open is `cannot-infer-type`, unsatisfied bounds are
  `constraint-not-satisfied` (skipped for explicit arguments, which
  `resolve_type_args` checked), and the closed arguments go to
  `res.aux` (a `TY_TARGS` list) for lowering.
- **Finite instantiation** (8.4, `generics.c`, `check.c`). The check is
  on instances: the instances found are the nodes of a graph
  (`Program.igraph`, `InstGraph`), an instance of a generic function (a
  `PendingInstance`) or of a generic type (its `Decl`), and an edge says
  that one instance made another, in its body, signature or fields, or by
  a call the language makes in it. `igraph.cur` names the instance whose
  instances are being made: `check_program` sets it while it checks an
  instance, `inst_fill` while it makes an instance's fields, and
  `check_body` clears it for a body that is no instance. So an instance
  check's `enqueue_instance` and every `instantiate` (a memo hit too) add
  an edge from it, and the `drop` of each closed instance of a generic
  type with one gets an edge from the type (the `format` that bhopc
  makes for every such instance gets none: it is the code's, not the
  type's). A *root* is a use: `enqueue_instance` outside an instance
  (a body that is no instance, or a generic body, whose closed uses
  count too), `resolve_type` of a type outside an alias body and outside
  an instance (`inst_root_type` walks the resolved type for its closed
  instances of generic types, so an argument an alias discards is no
  use, and one it keeps is the use's), and the type arguments written
  for a generic function. Nothing is decided before the walk: an
  instance beyond a limit is marked (`inst_mark`) where it is made:
  type arguments deeper than 32 (`IB_TOO_LARGE`), deeper than 64 or
  larger than 4,096 (`IB_DEEP`, `IB_COMPLEX`; `Type.parts` is the size of
  3.10, saturating, kept beside `depth` by `type_intern`, and
  `Compiler.complex_types` counts the types larger than 4,096 interned
  or looked up as `deep_types` does the deep ones), for a type instance
  the type itself included, or beyond the number of instances bhopc
  supports (`IB_MANY`, `INST_MAX_COUNT` functions, `INST_MAX_TYPES`
  types). Such an instance is never checked: a function instance is
  `beyond`, a type instance has `TY_ERROR` fields (`Decl.beyond`), so
  the walk stops on each path at the first instance beyond a limit, and
  terminates. An instance check that meets a type too deep or too large,
  or a lane count or computed count out of range (`IB_LANES`,
  `IB_COUNT`), marks its node and drops its diagnostics.
  `inst_graph_report` then flows each node's bits back along the edges to
  the nodes that made it, but not into a node marked with a limit, and
  reports each bit at each root that reaches it, once per root and slug
  (and not on a line where the same error is reported already).
  `too-many-instances` is reported once, at the first such use outside
  std. The walk is linear in the instances and edges (edges and roots are
  hashed sets, `u64set_add`).
  Open instances are in no walk. An instance of a generic type made
  while its generic's fields are being resolved (a type that names
  itself with other arguments, directly or through an alias) is made
  without fields (`Decl.shallow`) and filled once the generic is
  resolved (`inst_pending`, `instantiate_pending`); in a type alias a
  generic struct or enum not yet resolved is resolved only for its
  parameters (`program_resolve_generic`), so its fields may name the
  alias. An open instance made in the fields of an instance of its own
  generic (`igraph.filling`), as `Chain[(A, A)]`'s field
  `Chain[((A, A), (A, A))]`, is made shallow too, and filled where a type
  names it (`inst_expand`): generic code needs no more, and a growing
  type's open instances would be without end. The build cache keeps the
  uses a unit makes as seeds, a generic type's too (`check_enqueue_use`
  makes it a root again).
- **Instances.** A closed use of a generic function enqueues an
  instance (`enqueue_instance`, deduplicated by `inst_keys`); 8.4 bounds
  their depth and size, and bhopc their number (`INST_MAX_COUNT`). After every ordinary body checks without error,
  `check_program` checks each instance in *instance mode*: the generic's
  body again, with `subst` holding the arguments, in side tables
  that are reused per file (`instance_tables`): when the instance is
  done, `instance_tables_done` copies the entries of the declaration's
  node range into compact arrays and clears that range, so memory grows
  with the size of each instance, not with the size of its file, so every operator, method and constant is that of
  the concrete type (8.5: `<` on `f64` is IEEE 754). Its `CheckedBody`
  carries `args`, `targs` and the substituted result type, and goes to
  `CheckResult.instances`. An instance that needs a type deeper than 64
  or larger than 4,096 (`Compiler.deep_types`, `complex_types`) is
  reported at the uses that lead to it (finite instantiation, above). An instance that reports another
  error is a bhopc limitation (the generic check should have caught it): its diagnostics
  are dropped and it is reported as not implemented. In instance mode a
  literal may take a complex type (the real part; `exact_to_cv`,
  `class_admits`); vectors and matrices never satisfy `Number` (8.5).
- **Predeclared inclusions** (8.5, `includes_of`). `Ord` includes `Eq`,
  `Number` includes `Plain` and `Eq`, and `Integer` and `Float` include
  `Number` and `Ord`, so under any of them a `T` copies (`type_class` asks
  `iface_includes` for `Plain`) and has `==` and `eq`, and under `Integer`
  and `Float` also `<` and `cmp`. `Number` admits the integer, float and
  complex types only.
- **Moves of type parameters** (8.4). A value of a `TY_PARAM` without
  `Plain`, or an interface that includes it, is move-only. In generic mode every use of such a value is
  recorded: `note_move` records each move (a binding's initializer, an
  assigned value, a `move` argument, a `move self` receiver, a `return`),
  `note_value_use` marks the uses that only borrow (a non-`move`
  argument, a receiver, an operand, a `dyn` conversion, a scrutinee, an
  iterable, the base of a projection, an assignment target), and
  `local_refs` lists every name, field and element read with the loop
  and closure depth it is in. `check_moves` reports a move out of a
  borrowed parameter as `move-out-of-borrow`. Any other use that is
  neither a borrow nor a move of a whole local is reported as not
  implemented: a copy of a borrowed parameter, a move out of a field or
  element, and a move of a captured value inside a `fn` literal. A use
  after a move, also in a later loop iteration, is `use-after-move`,
  found by the KIR flow check of the body's trial lowering (sections 5.4,
  5.6).
- **Conformance** (8.3). `satisfies` and `iface_method` (`generics.c`)
  decide whether a type has an interface's methods, with `Self` and the
  interface's arguments substituted, visible from the file and `pure`
  where the interface is; predeclared interfaces follow the 8.5 table
  structurally. Pending constraint checks of declarations (bounds in
  signatures and field types) are queued while declarations resolve and
  checked once all are resolved.
- **Built-in `eq`, `cmp`, `clone`** (8.5). On integers, floats, `char` and
  `bool`, `BM_EQ`, `BM_CMP` and `BM_CLONE`; float `eq` and `cmp` follow the
  IEEE 754 total order (`KRF_TOTAL`, `bhop_total_cmp_*` in the runtime).
  `==` and the orderings of a type with hand-written `pure` `eq` and `cmp`
  call them (`user_comparison`, `RES_METHOD` on the binary node); those
  of a struct or enum whose `eq` (or `cmp`) is derived are structural
  instead when a field reaches a float (below, 5.2).
  Arrays and tuples have `eq` and `cmp` when their elements support `==`
  and `<` (`supports`), and `clone` when they are plain; a comparison of
  arrays, tuples or optionals compares element by element, and an
  element that is a struct or enum calls its `eq` or `cmp`
  (`method_compare` in `lower.c`), with floats inside compared by the
  total order when the comparison is a `cmp` or `eq` call
  (`Lower.total`). A vector, matrix or complex value of floats compared
  that way, or by `==` in a derived `eq` (a function of a generated
  file), is not implemented (`compare`), since the spec does not say
  whether its `eq` is `==` or the total order.
- **`hash`** of the built-in integer, `bool`, `char` and `str` types is
  BunnyHopper in `lib/std/hash/hash.bhop`, declared on std aliases of those
  types (`HashI8` ... `HashStr`) with its `Hasher` (64-bit FNV-1a,
  unkeyed). `builtin_method_owner` (program.c) finds a method of a
  built-in type on `builtin_owner`'s alias, then, for `hash`, on the
  std/hash alias of the type (`Program.hash_owners`, filled from the
  module's names on first use). `Hash` conformance of a nominal type is
  derived or a `pure fn hash(self, h: mut Hasher)` (`pred_method`
  `PI_HASH`, which needs std/hash loaded to name `Hasher`).
- **`encode`** (std.md 9.2, milestone 10) of the built-in numeric,
  `bool`, `char` and `str` types is BunnyHopper in
  `lib/std/encoding/encoding.bhop`, on std aliases (`EncI8` ... `EncStr`)
  found as for `hash` (`Program.encode_owners`); std/encoding also
  declares `Encoder`, `Decoder` and the shape tables, `Record` and
  `Variants` being `shared RecordInfo` and `shared VariantsInfo`.
  `Encode` conformance (`pred_sat` `PI_ENCODE`) holds for those types,
  tuples, arrays, optionals and `List`, `Set`, `Deque` and `Map` of
  conforming types, and a nominal type deriving it or declaring
  `fn encode[E: Encoder](self, e: mut E) void ! EncodeError`, the
  signature that std/encoding's private `EncodeMethod` interface declares
  and `pred_method` reads (`DecodeMethod` likewise for `decode`). Both
  methods are generic, so `Encode` and `Decode` are not dyn-compatible.
  `Encoder` includes `Storable`, so the format parameter takes no loans.
- **`Clone` of composites** (8.5): `?T` is `Clone` when `T` is, tuples
  are, arrays when their element is not owned; `x.clone()` of one is
  lowered element by element (`clone_value`: managed parts retained,
  plain copied, nominal parts by their `clone`), and the checker asks for
  the element `clone` instances after inference (`DF_CLONE`,
  `need_clone`). Cloning an array of owned elements stays not
  implemented.
- **Not implemented yet**: a predeclared method that is neither derived
  nor built in, called by name (`encode`, `decode`:
  `pred_provides`), and an interface named as a value (`resolve_path` on
  `DK_INTERFACE`).

**Built-in methods** (8.3). A built-in type has three kinds of methods,
each from one source that both the checker's calls and conformance read:

- those std/prelude (`Str`, `Bytes`, `Err`, `CStr`) and std/hash declare for
  `str`, `[]u8`, `Error`, `cstr` and the scalars (std 3, spec 9.5): ordinary
  declarations on aliases, found
  by `builtin_method_owner`; `find_method` returns them for a built-in
  type, so `method_matches` judges them as any declared method (`pub`,
  `pure`, the signature), and a `dyn` table holds the declared function;
- those of the predeclared interfaces the type conforms to without a
  declaration (8.5: `eq`, `cmp`, `clone`, `hash`, `format`), from
  `pred_method`;
- those without a declaration: `len`, `contains` and `split_at` of arrays
  and slices (`split_at` of a List too, 5.7), the methods of ranges
  (5.13), of views (3.6), and the bit methods of integers (3.2:
  `count_ones`, `rotate_left`, ...), which a distinct integer type and a
  parameter under `Integer` have too (`builtin_call_sig_of`); each lowers
  to one `KR_UNARY` or `KR_BINARY` with an operator only KIR has
  (`UOP_COUNT_ONES` ... `BOP_ROTATE_RIGHT`), which cgen emits as a gcc
  builtin through bhop_rt.h (`bhop_ones64`, `__builtin_bswap32`, ...), a
  distinct type's value converted to its underlying type and back. Their
  one table is `builtin.c`:
  `builtin_call_sig` gives, for a receiver type and a name, the
  `BuiltinMethod`, the signature (receiver first, in its mode), `pure`,
  and the element type that must have `==` (`contains`). The checker
  checks a call against it (`check_table_method`: arity, each argument
  against its parameter, then the method's own rules: the constant length
  of a named array, `==` of the elements, a mutable range for `next`), and
  `builtin_sig` (generics.c) counts the same entry for conformance, the
  element condition as `Eq`. A lookup is one probe of a map by name
  (`Program.builtin_names`) and a switch on the receiver's kind.

`builtin_method_sig` answers for all three. The view makers (`reshape`,
`reshape_col_major`, `strided`), which take at least two extents, are not in
the table: no fixed signature describes them, and 8.3 does not list them.
Nor is `s.to_array[N]()` of slices and Lists of plain elements (5.7),
generic over its length N: a generic method satisfies no interface method
(8.3), so it has no conformance entry and no `dyn` wrapper.
`check_to_array` takes N written (`resolve_const_targ`: a constant, the
enclosing declaration's constant parameter, or an expression over them)
or from the expected `?[N]T`, and requires `Plain` of the element type.
It lowers to one `KR_BUF` `KB_TO_ARRAY` of the slice (a List's, through
`seq_place`), which cgen emits as one length compare and a
`__builtin_memcpy` into the optional's value.
A slice and a view convert to `dyn I` as a view struct does (3.10 rule 4).

A distinct type has the methods of the predeclared interfaces of the type
it is over, and no other of that type's (3.3). `pred_sat` gives the
conformance: a distinct type satisfies what its underlying type does,
except that one that is refined (with a `where` predicate), or over a
refined one, satisfies none that changes the value without the
predicate being checked again (`changes_value`: `IndexMut`,
`SplitAtMut`, `Iterator`), so it has no `at_mut`, `next` or mutable
`split_at` either (`distinct_iface`). Arrays, slices (mutable ones for
`IndexMut[T]`) and `List[T]` satisfy `Index[T]` and `IndexMut[T]` in
`pred_sat` itself, as the compiler indexes them (5.7) rather than
through an `at` method; so does a distinct type over one.
`distinct_pred_iface` gives the methods: for a name, the predeclared
interface of the type it is over that has the method, with that type's
arguments read from its method of that name (`Contains[u8]` from
`contains(self, x: u8)`, `SplitAt[u8]` from `split_at`'s `[]u8` parts),
if the type satisfies it. `builtin_sig` counts such a method, with `Self`
the distinct type, for conformance to user interfaces and for
`builtin_method_sig`. The call and the `dyn` table use the underlying
type's own method (`method_holder`), since both types have one
representation: `check_method_on` checks `b.len()` as the call on the
type it is over, and a table of `dyn Len` for a `distinct []u8` holds the
slice's entry. A `for` by rule 3 takes `iter` and `next` from
`method_holder` too (`method_in`), so an instance with a distinct type
checks like its generic function.

**Sequence capabilities.** How a type is indexed, sliced, measured and
looped over has one answer, `seq_caps` (generics.c): for an array, a
slice, a `str`, a List or StringBuilder, a range, a nominal type with
`at`, `at_mut` and `len`, a type parameter under `Index[T]`,
`IndexMut[T]` and `Len`, and a distinct type over any of these, refined
or not, it gives a `SeqCaps`. These are pure interfaces (8.5, 14.1):
`pred_method` declares their methods `pure`, so `method_matches`, and
for the built-in `len` `pred_sat`, accept only a `pure` `at`, `at_mut`
or `len`, and `caps_param` only a constraint's `pure` one; the built-in
sequences are pure by construction. Pure code may then index, call
`len()` and loop through them with no check of its own. It gives how `a[i]` is reached (`SQ_ARRAY`,
`SQ_SLICE`, `SQ_STR`, `SQ_LIST`, `SQ_BUILDER`, `SQ_AT` through the
`at` and `at_mut` of the type `as` that declares them, `SQ_PARAM`
through the constraints), its element type, whether it is `IndexMut[T]`
(`index_mut`), `Len`, whether `a[i..j]` slices it, and how `for` loops
over it: rule 1 (`SL_RANGE`), rule 2 (`SL_ELEMS`) or the protocol of
rules 3 and 4 (`SL_PROTOCOL`), with `loop_mut` for a `for (mut x in e)`.
A distinct type takes its underlying type's answer, as 3.3 lists it:
indexing when that is `Index[T]` (not a `str` or a StringBuilder, which
the compiler indexes but which are not `Index[u8]`), slicing to a `[]T`
when that is an array or a slice, the loop of a range, an array or a
slice by rules 1 and 2, so a loop over a distinct range iterates a copy,
and over any other type rules 3 and 4, a distinct type over a List
iterating with a `mut` name only, through the List's slice (an
`at_mut` loop over it gives the same elements in place). A refined one
on the way clears `index_mut` and `loop_mut`: an element is read, `s[0]
= 200` is `assign-to-immutable`, `for (mut x in s)` is `not-iterable`,
and `mut s[..]` is `mut-borrow-of-immutable`. Its users are
`check_index` (the element type, `cannot be indexed` or `cannot be
sliced`), `place_status` (an element is a mutable place only for
`index_mut`), a `mut a[i..j]` argument, `check_for` (rules 1, 2 and 4
from the answer; `for_protocol` takes rule 4 from `loop_mut`, recording
`at_mut` and `len` for lowering, and rule 3's last case, a type with no
`iter` that is not an iterator but has an element and `len`, which it
records as `at` and `len`: `lower_for` emits the loop `iter.by_index(e)`
would run, `len()` once and `at(i)` on each turn through a read-only
reference held for the whole loop, each name bound to its element in
place as rules 2 and 4 bind it, so a generic body over `Index[T] + Len`
binds it as each instance does, a List among them; over a distinct
List it reads the List's slice), rule 4 of 8.2 for an `Index[T]` or
`IndexMut[T]` bound (`infer_through_bounds` takes `T` from the element,
since a List, an array or a slice declares no `at`), `DF_INDEX_AT`,
`pred_sat` for the built-in sequences' `Index[T]` and `IndexMut[T]`, and
lowering
(`lower_place` chooses `user_index_place`, which calls the `at` or
`at_mut` the answer names; `lower_for` loops over a distinct range as a
range). It is internal: `xs.at(i)` on an array, a slice or a List is
still `unknown-member` (5.7 gives them no such methods). The built-in
sequences cost one switch; a nominal type, a method lookup and
memoized conformance questions. Not routed through it yet: method
calls (`b.len()`, `split_at`), which go by `method_holder` and
`builtin_method_sig`; rule 3's `iter` and `next` (`for_protocol`); and
the consuming loops (`std_consumable`), which a distinct type does not
take. A distinct type's lanes, parts and fields are reached through `as`
(`check_member` and `check_index` look at the type itself, not its
underlying type). `eq`, `cmp`, `clone` and `format` keep their own path
(`builtin_pred_method`, `builtin_format`), where `Self` is the distinct
type. A method declared for a distinct type with the name of one of these
is `duplicate-declaration` (`check_distinct_method_names`). The bit
methods of a distinct integer type come from 3.2, not from this rule.

### 4.10 Derived methods

Removed in the core redesign, with derive.c and the structural codecs:
a type's `eq`, `cmp`, `hash`, `clone`, `format`, `encode` and `decode`
are ordinary methods written in source, by hand or by `tools/derive`
(spec 8.5, 8.8). The built-in `clone`, `eq` and `cmp` of plain types
remain (`P_PRED_METHOD`). A closed generic type's `drop` and `format`
instances are enqueued with the type's instance (check.c).

### 4.11 Formatting, interface values and argument packs (milestone 4, part 2)

- **Literal format strings** (std.md 5.2, `check_format.c`). The format
  string of `kprint`, and of a std function whose `str` parameter comes
  before a `..dyn Format` pack (`io.print`, `Formatter.print`), is checked
  when it is a plain string literal: each `{:spec}` must parse as
  `[[fill]align][sign][#][0][width][.precision][type]` (the
  runtime's own `bhop_spec_parse` in `runtime/bhop_spec.h`, which the
  checker includes, so the two cannot disagree), with `#` only before a
  type `x X o b` and `0` only before a nonzero width, and each part must apply
  to its argument's type (`spec_applies`: integers take no precision or
  `e`; floats no `#` or integer types; `bool`, `char`, `str` and `Error`
  only fill, align, width and `?`; arrays, tuples, vectors, matrices,
  complex numbers, optionals and structs or enums with a generated `format`
  apply it to each element, payload or field (the runtime pads a complex number as a whole,
  `bhop_fmt_complex`); a distinct type without its own `format` as
  its underlying type; anything else, a type parameter or a `dyn` value
  takes any specification). Either failure is `invalid-format-spec`;
  instances of generic bodies are not checked. An optional does not
  conform to `Format`, so it is no argument of a pack (`type-mismatch`). In
  `kprint` an unmatched brace is `kprint-argument-count`, as is a count
  that differs from the arguments. The specification checks are queued
  (`Checker.fmt_checks`) and run by `check_format_specs` after the
  deferred checks, when every argument type is final; `io.print` formats a mismatch at run
  time (`{!missing}`, `{!extra}`).
- **`kprint`** takes any plain type that conforms to `Format`
  (`DF_KPRINT`, after inference); a `TY_PARAM` needs `Format` and
  `Plain`. Other arguments are `kprint-argument-not-format`.
- **`Formatter`** is the predeclared `TY_FORMATTER`. `x.format(mut f)` on a
  type whose `format` is built in is `BM_FORMAT`; `f.write(s)` and
  `f.print(fmt, ..args)` are `BM_FMT_WRITE` and `BM_FMT_PRINT`.
  `f.spec()` is `BM_FMT_SPEC`: a call of `formatter_spec` of std/fmt
  (`lib/std/fmt/fmt.bhop`, not `pub`), which builds a `fmt.Spec` from
  `builtin.fmt_spec_part(f, i)` (`BI_FMT_SPEC_PART`, std only;
  `bhop_fmt_spec_part` in the runtime). So that `f.spec()` needs no
  import, `program_load` loads std/fmt into every program
  (`Program.std_fmt`); its names are bound only where it is imported,
  and its function is compiled into every program.
  `pred_method` gives `Format` its method, `fn format(self, f: mut
  Formatter)`, so a hand-written `format` satisfies it.
- **`std/io`** (`lib/std/io/io.bhop`) is BunnyHopper: `pub fn print(fmt: str,
  args: ..dyn Format)` calls `builtin.io_print`, which resolves
  (`BI_IO_PRINT`) only in files of `lib/std` (`file_in_std`). Its
  readers, writers and standard streams are section 7.14.
- **Interface values** (8.6). `dyn I` and `dyn mut I` are `TY_DYN` (the
  interface in `a`, `TYF_MUT`); a `d: mut dyn I` parameter has type `dyn
  mut I`. An interface whose method takes `move self` or uses `Self` other
  than as the receiver is `not-dyn-compatible`. `coerce_to_dyn` converts a
  value whose type satisfies I (not a second-class value, not a
  `Formatter`), or a `dyn J` where J includes I (a `dyn I` never becomes a
  `dyn mut I`), and records the methods the table will hold
  (`need_dyn_methods`, `need_format`): the instance of a generic type's
  method is enqueued, after inference when the type still has variables
  (`DF_DYN_METHODS`). A method called on a `dyn` value is
  `RES_DYN_METHOD`; a `mut self` method needs `dyn mut`.
- **Argument packs** (4.2). A parameter `args: ..dyn I` is the last one
  (`argument-pack-not-last`) and has type `[]dyn I`. A call checks each
  extra argument against `dyn I` (`mut` there is `unexpected-mut-marker`)
  and needs at least the parameters before the pack. A spread `..e` is
  valid only as the last argument for a pack (`invalid-spread`, also for
  more than one spread), where `e` must be a `[]dyn J` with J including I.
- **`for` protocol** (6.4). A `for` over a value that is not a range,
  array or slice calls its `iter(self)` when it has one, then `next(mut
  self) ?T` on the iterator (`for_protocol`): on a nominal type, a type
  parameter, or a `dyn mut` value through its table. The loop's name
  owns an element of a moved or counted type (`lower_for`): the optional
  `next` returned is consumed and its value moved into the name, which is
  destroyed at the end of each turn unless the body moved it on.
- **Errors of user types** (9.5). `error_converts` (program.c) says which
  types convert to `Error`: the printable primitives, and sendable types
  that conform to `Format`, whose formatter the conversion records.
  `Error` itself conforms to `Format` (`pred_sat`, `builtin_format`).
  Like a `dyn` value, an `Error` argument of a literal format string is
  checked only for a valid specification (`spec_applies`), and its
  formatter `bhop_fmt_error` formats the held value with the
  placeholder's specification (`e.format(f)` formats the original error).
  The runtime moves the value into a heap block (`bhop_error_new`) that
  the `Error`s copied from it share and the last one frees (section 5.6).

### 4.12 Decorators and `pure fn` closure types (milestone 5, part 2)

**Decorators** (4.8) are rewritten in the syntax tree by
`program_decorate` (decorate.c), which runs after program_resolve and
before any body is checked, so the checker and the later passes see an
ordinary function. An attribute of a function that is not one of 4.7's
is a decorator. Its form comes from the decorator's resolved signature:
a last parameter of a `fn` type without parameters wraps the body (form
1), any other `fn` type forwards the parameters (form 2). A name that is
not a function, a function without parameters, or a last parameter of
another type is `invalid-decorator`. The body `B` becomes

```
return d(a1, ..., an, fn() R { B });                        // form 1
return d(a1, ..., an, p1, ..., pk, fn(p1: T1, ...) R { B }); // form 2
```

(`d(...);` for a `void` function), innermost decorator first, so the
first one written is called first. The name `d` (its first name, for a
path) is an `N_NAME` marked `NF_OUTER`, which `resolve_path` looks up
among the module's declarations and imports, past the body's locals and
type parameters, so a parameter named like the decorator does not hide
it. The new nodes carry the decorator's span, so that the call's errors are reported at the decorator: a
mismatched closure or argument, an undefined or private name, an impure
decorator of a `pure` function. The literal's result type is a copy of
the root node of the function's result type with that span. In form 2 a
`mut` parameter is forwarded as `mut p`, and the literal's parameters
repeat the names, types and modes; a receiver becomes a literal
parameter named `self`, which `self` in the literal's body then means
(`check_fn_lit` sets `self_local`). A decorator argument that uses a
parameter forwarded mutably or moved is
`forwarded-parameter-in-decorator-argument`. Contracts stay on the
function, outside every decorator, and the literal's `return`, `fail`,
`try` and `defer` are its own. A closure's `move` parameters own their
values (`own_params`), so the body may move them and destroys them when
it returns. Decorators on kernel, ghost, lemma and `unsafe` functions,
on functions with an argument pack, and named by a path of more than two
names are not implemented.

**`pure fn` types** (3.7). `TYF_PURE` marks a `pure fn` type. A `pure`
function used as a value has the pure type (`fn_value`); a function
literal whose expected type is pure is checked as pure code and has the
pure type; `coerce_to` converts `pure fn(A) R` to `fn(A) R` without
recording a conversion, since the representation is the same. In pure
code, calling a function value is an `impure-call` unless its type is
pure (`check_value_call`); calling one in a contract is not implemented.
Function literals may appear in pure code, and are pure code there, so
they have pure types: a literal bound to a local of a `pure fn` may be
called there. A pure literal may read the variables it captures but
not modify them (14.1, 5.11): `pure_capture_write` (check_expr.c) is
called at every write that is otherwise valid (an assignment, a `mut`
argument or `mut self` receiver, `&mut`, `take` and `replace`) and
reports `impure-operation` when the written place's root is a local
from outside the innermost literal. A write through a reference, a
slice or a view does not change the variable and is allowed. So the
body of a decorated `pure` function in form 1, which captures the
function's parameters, cannot modify its `mut` parameters; in form 2
they are the literal's own.

**Signatures of borrowing functions** (7.5). A result that grants
mutable access needs a `mut` receiver or parameter, or a parameter whose
type grants mutable access (`check_mutable_results` in program.c,
`no-mutable-source`). A function value whose result is second-class
converts to a function type only if that type's result is written
second-class: `check_arg` reports `type-mismatch` when the expected
function type's result is an inference variable, which is how a type
parameter appears at a generic call.

### 4.13 Core rules of the milestone 8.5 review

- **Ranges are values** (6.5). A `for` over any range-typed expression,
  or one of a distinct type over a range (3.3),
  a `let` range included, iterates a copy, so the range itself is never
  advanced; the count form (`for (i, v in r)`) works over ranges too
  (`check_for`, `lower_stored_range_for`). A range conforms to
  `Iterator[T]` (`PI_ITERATOR` in generics.c): `r.next()` on a `var`
  range (`BM_RANGE_NEXT`, `range_next_at`) advances it in place, and a
  range used as a `dyn Iterator[T]` or by generic code gets a `next` in
  its table (`KSL_RANGE_NEXT`, cgen's `range_next_ref`, one `kn_` per
  range type). `parallel for` over a stored range is still not
  implemented.
- **Slice bounds** (5.7). `a[i..=j]` computes `j + 1` with a check that
  `j` is below `usize`'s maximum (`inclusive_end`, panic
  `index-out-of-bounds`), and then takes the exclusive form's checks, so
  `j + 1 == i` is empty and `i > j + 1` traps; views take the same path.
- **Constants**. An untyped constant `if` (`if (C) 1 else 2.5`) stays
  untyped (`untyped_cond` in `check_if_expr`) and takes its type at its
  use. A constant whose evaluation depends on a constant that failed is
  not reported again (`uses_failed_const` in `require_const_value`). A
  `const` of an error union type is `const-error-union`, local or
  module-level.
- **Names**. A method that a type does not have is `unknown-member`,
  also on built-in types; an untyped receiver (`1.max(2)`) takes its
  default type, `i64` or `f64`, before the lookup; `self` or `Self`
  outside a method or interface is `self-outside-method` (resolution
  takes `Self` from `ResolveEnv.self_type`, `owner_self_type`).
- **Shorthands look through** `?T` and the success side of `T ! E`
  (5.8): `.Variant`, `.{ ... }` and `.f()` against an expected `?E` or
  `E ! X` name `E`'s members (`shorthand_type`).
- **Byte strings** (2.7): `b"..."` is a constant `[N]u8` of its bytes.
- **`for` over `str`** is `not-iterable`, naming `.chars()` and
  `.bytes()`; a label equal to an enclosing loop's is `duplicate-label`
  (`push_loop`).
- **Float patterns** (6.6). A float literal or range pattern is an opaque
  column of the match trie (`MPat.value_hi` for a range's upper end,
  `same_opaque_pat`): it compares by IEEE (`-0.0` matches `0.0`, hashed
  alike; NaN matches nothing) and never makes a match exhaustive. A
  range pattern whose low end is above its high end, integer, `char` or
  float (also with a NaN end), is `empty-range-pattern`, in a `match` and
  in an `if let` (`analyze_if_let` builds its patterns at the end of the
  body, when their constants are known).
- **Format strings** (std.md 5). A literal format string with a brace
  that has no partner is `invalid-format-spec` at the string
  (`check_format_args` stops at the first one); `{{` and `}}` are literal
  braces. A width or precision above 65535 is `invalid-format-spec` in a
  literal, and `{!invalid}` at run time.
- **Generic distinct types** (`type V[T] = distinct ...`). Resolution
  takes the parameters, `instantiate_type` makes a `TY_DISTINCT`
  instance whose base is the substituted base, and the walkers of
  generic types (substitution, `open_rec`, unification, `zonk`,
  `owner_args`) take `TY_DISTINCT` like the other nominal kinds. A
  `where` predicate is checked per closed instance, in instance tables
  (`check_where` with `k.subst`), whenever the instance is made, and
  lowered only for instances.
- **Indexing through `Index[T]`** (5.7, 8.5). `x[i]` on a user type
  calls its `at`, or `at_mut` when the place is written or lent mutably
  and the type conforms to `IndexMut`; the checker asks for the method
  instance (`need_method`), and inside a generic body a type parameter
  constrained by `Index[T]` or `IndexMut[T]` indexes through the
  constraint (`seq_caps`, `SQ_PARAM`). Lowering (`user_index_place`) passes
  the receiver as a call does (a `mut` reference, a lent reference, or a
  copy with its borrow), with the call's marks and write-backs, and the
  place is the dereference of the result. A place read only by `&e` is
  lowered with `L->sharing` set, so `&xs[i]` borrows shared and two of
  them on one container coexist. Indexing through a type parameter in a
  trial lowering calls the constraint's `at` or `at_mut`
  (`param_index_place`, `param_seq_call`), with the interface method's
  signature and loans, so the borrow checker sees the loan of the
  receiver once, in the generic body (8.2).
- **`as` between generic vectors** (8.5): allowed when the lane counts
  agree (both fixed or both the same `TYF_PLEN` parameter), lane by lane;
  a type parameter constrained by `Integer` or `Float` converts as such a
  number does (`cast_valid`), and each instance checks its own types.
- **Counts computed from constant parameters** (8.2, 8.4; `count.c`). In
  a generic declaration, an array length, a vector lane count or a
  matrix size that uses the parameters, such as `[(N * 2)]u8`, is kept
  as its normal form, a polynomial over the parameters: `check_count`
  checks the expression as a `usize` constant, in the body's checker
  when there is one (`ResolveEnv.eval_count`, so a local `const` stands
  for its initializer) and otherwise in a fresh one with the nodes'
  table entries saved and restored (`check_param_count`), then builds
  the polynomial (`count_node`) with `+`, `-` and `*` multiplied out
  (`CxPoly`, coefficients exact in 128 bits). Its parts that use no
  parameter are evaluated by the checker; any other operation of parts
  that use one, a division, a shift, a cast, is an atom (`CX_OP`) of its
  operands' normal forms. `cx_type` sorts the atoms of each monomial and
  the monomials by a key from structure and names only (`atom_key`, so
  that a normal form is the same in every build and the build cache can
  hash it raw), sums like terms and drops zero ones, and interns the
  result as a `TY_CEXPR` (`CX_SUM`, `CX_MONO`): equal polynomials are
  one type, across declarations and files. A normal form that is one
  parameter is the parameter, and one with no parameter a `CONSTARG`.
  Substitution and `zonk` rebuild a `TY_CEXPR` with new parts and
  normalize it again (`cexpr_fold`, memoized per type), which folds it
  once its parameters are constants. A generic `mat[T, R, C]` is a
  `TYF_PLEN` matrix whose `n` is the `TARGS` of its sizes; only passing
  one around is implemented in a generic body.
- **Errors of instances** (8.4). A lane count outside 2 to 64, a matrix
  size outside 2 to 4 (`lane_errors`) and a computed count that
  overflows its type (`count_errors`) are counted where an
  instantiation makes them, and the use outside generic bodies that made
  it reports them: `resolve_type`, `check_expr`, or, through generic
  bodies, the instance loop, which marks the instance (`bad`) and
  `inst_errors_report` reports once at the origin of each instance that
  has one or uses one that has one (`inst_uses`). A use that reports one
  enqueues no instance for it. After errors elsewhere the instances are
  still checked, for these errors only.

### 4.14 Generics, errors and contracts of the milestone 8.5 review

- **Instances needed after inference.** `need_method`, `need_format`
  and `need_dyn_methods` resolve the type's bound variables first
  (`zonk`): a type such as `Gx[?1]` with `?1` bound to `i64` would
  otherwise look open and get no instance. Indexing a generic type
  through `at` asks for its `at` and `at_mut` instances after inference
  (`DF_INDEX_AT`).
- **Pure code** (14.1). A `pure fn` takes no `mut` or `move` parameter
  of a managed type (`str`, `ref`, `Weak`), and modifies nothing through
  a `ref` (auto-dereferenced assignments, `&mut`, `mut` arguments, `mut
  self` calls through a `ref` or `ref dyn`): `impure-operation`. In a
  contract the same forms, and a `mut self` call through `dyn`, are
  `contract-side-effect`. `scope` and `spawn` are impure; the spawned
  call is checked with purity off, so it is reported once. Function
  literals in contract clauses are checked as pure.
- **Ghost function values**. A ghost function or lemma named as a value
  in code that runs is `ghost-in-runtime-code`; in ghost code and
  contracts it is allowed.
- **`decreases`** measures are checked after inference (`DF_MEASURE`):
  an integer or a tuple of integers, else `type-mismatch`.
- **Error types**. An error union as the error type of an error union
  (`T ! (U ! E)`) is `error-union-error-type`.
- **Std accessors** that std.md marks pure are `pure fn` in the prelude
  (`List.len`, `List.contains`, `Map.len`, `Map.get`, `str.len`,
  `bytes`, `find`, `contains`, `starts_with`). The border table of the
  string search (`borders` in str.bhop) is a private `Borders` value with
  a `drop`, so the search stays pure and linear.

### 4.16 Fixes of the round 8 review

- **Untyped receivers** (5.x, AC7). A method call on a local whose type
  is still only an untyped literal's (`let a = 1.5; a.eq(1.5)`) gives
  the receiver its default type there, as a constant receiver does
  (`var_class` in the receiver rule of check_expr.c).
- **Explicit function values** `f[T]` (7.5). `check_index` first asks
  `explicit_fn_value`: a name or member that resolves to a generic
  function, with written type arguments, is a function value of that
  instance (`fn_value_with`; a non-generic one is
  `type-argument-count`), and lowering takes it as one (`fn_value:` in
  `lower_expr_raw`). Whether the function's result can point at an
  argument's place (`fn_lends_place`) is decided for generic functions
  in `generic_finish`, from the generic form, with the instance's result
  type deciding only whether the result is second-class at all, so
  `ref_of[[]u8]` and `first[i64]` as values are one clean
  `type-mismatch` each, while `dup[i64]` converts.
- **Marks through `try`, `??` and `catch`** (7.6; `held_marks` is replaced
  by the marks of section 5.10). `held_marks` sees
  through an unwrap of `try`, through `e ?? jump` and `e catch jump` (whose right side
  is `never`), so `let m = o.mm.get(1) ?? return;` marks the map; an
  `if let` or `match` scrutinee that is second-class and holds marks is
  evaluated into a local whose marks are pushed for the arms
  (`scrutinee_place`).
- **`old()` of a temporary** (14.2). `old-not-copyable` applies only to
  a place (`old_place`: names, `self`, fields, indexes, dereferences); an
  owned temporary such as `old(xs.clone())` is taken over into an owner
  (`Lower.old_owners`) and destroyed at return.
- **`take` of a type parameter** (7.2) is `no-zero-value` at the
  definition: no zero value is known (`has_zero_value` is false for
  `TY_PARAM`); the message names `replace`.
- **Pure `mut` and `move` managed parameters** (14.1) look through
  distinct types (`type_underlying`), so `mut self` of a distinct `str`
  is `impure-operation`.
- **Float range coverage** (6.6). A float literal or range keeps its
  ends as order keys in `MPat.lo` and `hi` (`float_key`: the bits,
  ordered as IEEE `<=` orders them, `-0.0` as `0.0`), and the
  unreachable-arm trie stores and finds it in the node's interval treap
  like an integer range (`float_pat`), so an arm inside one earlier float
  range is `unreachable-arm`; exhaustiveness is unchanged.
- **Cloning arrays** (8.5). `clone` of an array of owned elements is a
  loop (`clone_value`): each element's clone is stored into a temporary
  that owns nothing until the loop ends, then moved into the result, so
  the code does not grow with the length.
- **Hashing arrays and tuples** (8.5). `x.hash(mut h)` on an array or
  tuple (`BM_HASH`) hashes each element in order (`hash_value`, an
  array in a loop): a primitive through std/hash's method, a struct or
  enum through its own, a `ref` through its target.
- **`Atomic` conformance** (11.9, 8.6). `Atomic[T]` conforms to an
  interface only through the operations its `T` allows (`atomic_op_ok`
  in `sat_body`), so `Atomic[bool]` has no `fetch_add` there either.
- **Function literals in ghost code** (14.5) are checked like any other
  code and removed with it.

### 4.15 Concurrency rules of the milestone 8.5 review

- **Operations** (11.5). An `Op[T]` exists only as the operand of a
  `select` arm (`op-outside-select`, `check_op_use` in check_task.c,
  called from `check_expr` for every call and every name, member or
  index node): a call whose result is an `Op[T]` anywhere but the arm's
  operand (`Checker.select_op`, the operand with parentheses removed),
  and a function or method that makes one named as a value, are errors.
  So an operation is never copied or dropped unperformed: a `join_op`
  takes its task's result exactly once.
- **`select` in a function literal** uses the literal's own result type
  for the cancellation it fails with (11.5): the checker's `ret` is
  already the literal's, and lowering's `select_cancelled` works on the
  literal's body. A literal whose result type is still unknown at the
  `select` is `select-needs-cancel` (write the result type).
- **Task errors that are not `Format`** (11.2). A task's error type need
  not convert to `Error`: the spawn's glue (`lower_spawn_glue`) makes a
  formatter, and the thunk (`emit_spawn`) records the error with the
  scope, only when it does (`error_converts`). Since a function cannot
  know whether a `Scope` parameter is `fail_fast` (11.3), a task spawned
  into a scope that is not a `scope` block of this body must have an
  error type that converts (`fail-fast-error-not-convertible`), as one
  spawned into a `fail_fast` block must.

### 4.17 Fixes of the round 9 review

- **`move` parameters are no sources** (7.5). A `move` parameter is
  owned by the callee like a local. `own_params` sets
  `KirLocal.move_param` for every `move` parameter before deciding
  whether the parameter is tracked. (A `move fn` parameter is
  `fn-escapes` since 4.18.)
- **Generic calls through function values** (7.5). In a body that calls
  a function value whose result type may borrow once instantiated
  (`type_may_borrow`: a type parameter not constrained by `Plain` or
  `Storable`, or a composite or instance holding one; `Send` alone does
  not exclude borrows, since a sendable type may borrow, 3.1) and is
  not second-class as written, the pre-pass sets `Bc.may_borrow`: locals
  of such types become holders. The result holds only what the function
  value holds (`derived` with `only_value`), never the arguments' loans,
  since a value whose declared result is a type parameter makes its
  result from its captures; a `ref fn` or `shared fn` value holds
  nothing (4.18), so `fn call[R](f: ref fn() R) R { return f(); }` is
  accepted.
- **What a source passed by value gives** (7.5, N18). Superseded by
  the loan clauses (5.8, "Calls: the loan clauses"): a `mut` target
  takes only what its clause names, so a `List[u8]` passed beside
  `mut out: List[[]u8]` leaves the list free unless `out`'s clause
  names it. `type_reaches_managed` (memoized in `TypeStore.rm_memo`)
  is now asked only by `block_may_access`.
- **Closure holders and conversion** (7.5, P6/P10). Superseded by 4.18:
  a `fn` value is a leaf of the parts walk, and nothing points at its
  own place, so no slot mode is needed.
- **Per-type walks are memoized** (P3). `TypeStore.walk_memo[TM_*]`
  holds one byte per type (unknown, false, true, in progress) for
  `fn_walk` per mode (`TM_CARRIES_FN`, `TM_WRITABLE_FN`), the `fn`
  placement walks (`TM_HAS_FN`, `TM_FN_BAD`, 4.18), `type_holds`
  (`TM_HOLDS_SCOPE`) and
  `has_zero_value` (`TM_ZERO`, only for types without inference
  variables once cycles are checked); `type_memo` returns the byte. A
  walk that meets a type in progress answers conservatively, and a
  `stack_deep()` guard replaces the old depth caps. A
  DAG of k view structs, each holding the previous one several times,
  is O(k) for every walk (tests/scale/view_dag.py), where it was
  exponential.
- **The literal `null` in a closure store** (N16). `value_holds_borrow`
  exempts a constant operand, which the literal `null` lowers to. The
  `KR_OPT_NULL` case was removed: lowering assigns that rvalue only to
  a clone's result temporary, never to a capture.

### 4.18 Closures, mutable views and the facts kept from the review rounds

The review rounds of the closure rework (CL), mutable value semantics
(MV) and hardening (H, HB) settled the facts below. Those about the
borrow checker, marks, `fn-escapes` and mutable views as values went
with the core redesign (section 5.8).

- **`dyn` conversions** (8.6). A value converted to `dyn mut I` needs a
  mutable place (`coerce_to_dyn`), and `to_dyn` points at the place
  itself. `need_dyn_methods` does its work once per (type, interface,
  unit) (`CheckState.dyn_done`), so conversions are O(1) amortized.
- **`@packed` structs** (4.7). Every field has a plain type
  (`check_packed_fields`, `packed-field-type`). `kir_place_align` and
  `kir_type_align` (kir.c) give the alignment of a place's address, and
  `packed_ref` reports `packed-field-reference` once per node at every
  site that would form a pointer to a misaligned place (`&`, slices,
  `mut` and by-reference arguments, `take`, `replace`, `dyn mut`, `for`
  elements held by reference); the checker mirrors it over the AST
  (`expr_place_align`). `match` and `if let` read a misaligned scrutinee
  through an `aligned_copy` (`scrutinee_place`). C emission copies a
  misaligned operand of a lane-wise helper or an overflow builtin
  through a block-local (`cg_misaligned`).
- **Decorators** (4.8). The literal decorate.c makes of a form-1 body
  carries `NF_DECORATED`, and lowering gives its KIR body `deco_cap`
  (per capture, 1 + the index of the function's parameter it is), which
  the borrow checker uses to check that body by the function's own
  rules (5.8). A form-1 body inside a form-2 decorator captures the
  form-2 literal's parameters and keeps the closure rule. In an instance
  whose declared result is a type parameter, `return e;` of type `void`
  is valid in a `void` function (`check_return`). `file_tables` and
  `instance_tables` grow to the tree's size (`tables_fit`), since
  `program_decorate` adds nodes after a file's tables exist.
- **`void` is a value** (3.2). It can be bound, discarded, stored in
  arrays and tuples, referenced, matched, and given to `new` and
  `share`; it has a zero value and `clone`. Its constant is emitted as
  `((bhop_void){})`, a held `void` is the empty struct `bhop_void`
  (`emit_held_ctype`), and a function's result stays C `void`.
- **Diagnostics instead of exit 2.** A move out of a borrowed
  parameter in a generic body is `move-out-of-borrow` (`check_moves`);
  an instance's own borrow or move error is reported as not implemented
  only when the program has no other error. `type-too-large` is
  reported once, where the type is written (`written_size`,
  `part_too_large`, `check_pending_sizes`, `report_too_large`). Unary
  `*` on anything but a raw pointer is `invalid-operand-type`. A `hash`
  call in a program that does not import std/hash is a `type-mismatch`
  that says so (`hash_without_hasher`), and a call of a derived method
  whose derivation failed reports nothing more (`derive_failed`).
  `std_clone_pure` treats a derived `Clone` of an instance as pure when
  `clone_pure` of the instance holds.
- **Scaling.** Field lookup is a scan of up to `FIELD_SCAN_MAX` fields,
  else a map built on first use (`program_field_find`,
  `Program.field_ix`). `kir_place_project` appends to the base's
  projection list when it ends the array, so a path of n steps lowers
  in O(n) memory. An arena vector that is the chunk's last allocation
  grows in place (`vec_grow_`), so a body's statement vectors waste no
  copies as they grow; arrays that grow large and die with one pass
  are malloc'd and realloc'd (`vec_push_heap`). Each function is
  lowered and checked in an arena of its own (`Compiler.kir_arena`); `kir_body_compact` then copies each
  body's vectors into the compiler's arena at their final sizes and the
  arena is released, and `bhopc check` with no cache and no
  `--dump-kir` keeps no KIR (`Compiler.discard_kir`). What remains per
  function is proportional to the source (tokens, nodes and the
  checker's `FileTables`).
- **Dead frames under `--sanitize`.** The runtime makes
  `detect_stack_use_after_return=1` AddressSanitizer's default
  (`__asan_default_options`, under `BHOP_ASAN`), so a closure or borrow
  reaching a returned frame faults. `max_uar_stack_size_log=23` sizes
  the heap that holds those frames for deep recursion: once a size
  class of it is full, every call scans all of it. Use-after-scope stays off, since
  the generated C declares its locals at function scope; the borrow
  checker rejects every use after a block's end statically, which
  tests/oracle/closure_escape.py checks.

### 4.20 Moves before self-hosting

These land before milestone 11, to prepare for self-hosting.

- **`move e`** (5.14) is a `UOP_MOVE` unary node. The checker checks its
  operand as a place (`check_move_operand`: `move-not-a-place`,
  `move-out-of-borrow` whatever the type, `contract-side-effect` in
  contracts and in ghost code of a variable that is not ghost) and notes
  the use `MU_MOVE`; lowering (`lower_move`) moves a whole local, a
  partial move out of a field or tuple element of an owned local
  (`move_part`), or a plain or managed value without retaining it.
- **Partial moves** (7.2) out of fields and tuple elements of owned
  locals, also of a type parameter's value in a generic body, are
  decided by the trial lowering: the owner is destroyed part by part
  (`finish_parts`, reverse field order, 7.4). Never out of an element,
  a borrow, a `ref`, `o!`, or through a type with `drop`.
- **Payload to enum** (3.10 rule 9): a coercion that moves an owned
  payload (copies a plain one) into its own enum; not at an operator
  operand or at `fail`, nor at a borrowed argument when the payload is
  owned.
- **Moving matches and `if let`** (6.4 to 6.6) are decided in one pass
  by a move frame (`MoveFrame`, check_generic.c): `move_frame_open`
  before the bindings, `move_frame_bind` per binding, `move_note_name`
  and `move_note_part` record each use of a binding or of a part of one,
  outside guards, contracts, ghost code and function literals the frame
  does not contain; `move_frame_close`, after the last arm, takes the
  first use that moves (`MU_MOVE`, or a use whose type moves and that
  its context does not borrow) and sets `NFL_MOVING` when the operand can
  be moved (`movable_operand`; never a name of a borrowing loop). A frame
  is closed once and each use recorded once: linear.
  `match (mut e)` and `if let (p = mut e)` bind mutable borrows, or owned
  mutable values when moving.
- **Held diagnostics.** When the operand cannot be moved, the match
  borrows and lowering reports the move out of its binding as for any
  move out of a place. Lowering runs only when the checker found no
  error in the program, so the frame also files that report as
  `SEV_HELD`: `diag_settle_held`, right after `check_program`, turns held
  reports into errors when other errors stop compilation (dropping one at
  the place and slug of an error already reported), and drops them
  otherwise.
- **Consuming loops** (6.5). Whether a `for` consumes is read from its
  operand, never from its body: a loop over an array or a std `List`,
  `Deque`, `Set`, `SortedSet`, `Map` or `SortedMap` (`std_consumable`)
  whose operand is not a place (`for_operand_place`: `move e` or a
  temporary) consumes it (`for_owned` while its names are bound). Its
  names are owned `LK_VALUE` locals from the start, mutable when written
  `mut`, typed as the owned parts (`T`, or `K` and `V`, a single name
  over a map the `(K, V)` entry). Unless its elements are plain, which it
  reads in place since nothing could tell the difference, the loop is
  `NFL_MOVING` and `for_take` resolves the collection's private
  `loop_take(move self)` (at the body node) and the result's `next` (at
  the loop), clearing `NFL_MAP_LOOP` and `NFL_INDEX_LOOP`. Lowering then
  takes the iterator path of `lower_for`: the operand moves into
  `loop_take` (an array first into the prelude's `ArrayLoop[T, N]`,
  which makes a `List`), and each turn moves `next`'s value into the
  names' locals (`bind_consumed`), destroyed at the end of the turn. A
  name typed `&T` is a reference to the local that owns its part, and
  `own()` moves out through it from that local (`Lower.deref_owner`);
  the borrow checker then rejects a later use of the name. The take
  iterator is a temporary of the `for` statement, so on `break`,
  `return` or an error its `drop` destroys the elements not handed over,
  after the turn's locals, in the collection's own order
  (`ListTake.drop` last first; `MapTake` through the map's `drop`;
  `Deque`, `Set` and the sorted collections through their own).
- **Type classes of recursive types** (3.1): `class_rec` joins the
  classes of every member of a strongly connected component, so an enum
  that reaches `Box[E]` and `List[E]` is owned.

### 4.19 `--dump-types=json`

`bhopc check --dump-types=json` writes to standard output what the
checker fixed in each function body, for the annotation round trip of
the formal track (docs/formal-core.md T.5 a; `tools/formal/annotate.py`
and `tools/formal/roundtrip.py` read it). It is a tool format, not a
stable interface: it changes with the checker. It is not combined with
`--cache`, `--build-log` or `--stop-after`, and the diagnostics and exit
status are those of a plain `bhopc check`.

The output is one JSON object per line. A body starts with a header
record, and the records of its nodes follow:

```text
{"body":N,"fn":D,"file":PATH,"module":M,"kind":"fn"|"generic"|"instance","args":[T...]}
{"b":N,"node":KIND,"s":S,"e":E,"t":T,"c":T,"r":RES,"rd":D,"ta":[T...],"rt":T,
 "f":"udim","raw":T,"conv":[CONV...],"dflt":true,"p":KIND}
{"b":N,"bind":"let"|"var"|"const","s":S,"e":E,"typed":B,"t":T,"init":[S,E]}
{"b":N,"lit":true,"s":S,"e":E,"arrow":B,"ret_typed":B,"t":T,"params":[[S,E,B]...],"block":S}
{"b":N,"use":D,"kind":"fn"|"type","at":KIND,"s":S,"e":E,"res":[S,E],"resk":KIND,
 "written":B,"value":B,"np":K,"args":[T...]}
```

- Spans `s` and `e` are byte offsets into `file`. `KIND` is an AST node
  kind (`CALL`, `CHAIN`, ...).
- A type `T` is in the canonical spelling of the build log (`NM_CANON`, section 9):
  a declared type is `module/path:Name`, without the module for the root
  module and the predeclared and prelude types. Two forms differ from the canonical one: a
  nested optional is `? ?T`, as the source writes it, and an error union
  under a prefix or as another error union's value type is in
  parentheses, `[3](i32 ! E)`, which no source can write (A.3). A
  declaration `D` is `module:key` in the same way. The empty string is no
  type.
- `body`: one per checked body, the standard library's left out: a
  function, a generic definition (`generic`, whose types name its type
  parameters) or an instance (with its type arguments). Bodies are
  numbered in the order checked; `b` refers to the number.
- `node`: every expression and pattern node with a type or a
  resolution. `t` is its final type, `c` the type it converts to (absent
  when none), `r` its resolution (`local x`, `decl`, `method`, `type`,
  `field 2`, ...), with the declaration `rd` and the generic's type
  arguments `ta`, or the type `rt`. `f` lists the decisions recorded as
  flags: `u` unwrap (9.3), `d` a conversion of a reference's target, `i`
  and `m` the index and map forms of `for` (6.5). An unwrapped node has
  `raw`, the type before the unwrap, and `conv`, per layer, `same`. `dflt` marks an untyped constant whose type is
  the default one (`i64`, `f64`), at the root of its constant expression;
  `p` is its parent's kind.
- `bind`: a `let`, `var` or local `const`. `s`/`e` is the pattern,
  `typed` whether a type is written, `t` the binding's type (the
  initializer's for a tuple pattern), `init` the initializer's span.
- `lit`: a function literal; `t` its function type, `params` each
  parameter's span and whether its type is written, `block` the start of
  a block body.
- `use`: a generic use (8.2): a call of a generic function, or a generic
  type named in an expression. `at` is the use's node, `res` the callee,
  `np` the number of type arguments that come from the receiver's type
  (a method of `List[T]` has 1), `args` all of them, and `written`
  whether the source wrote them.

The instance-edge assertion (formal-core T6) is gone with the
instantiation graph it was stated for: 8.4 is now checked on the
instances themselves.

Cost: nothing without the flag (`Compiler.dump` is NULL, and every hook
tests it). With it, one walk over each body's nodes, one pass over the
typed nodes to find defaulted constants.

### 4.21 Loan clauses and `--dump-loans`

Removed in the core redesign, with loans.c, `TY_LOANS` and the fit rule
of function types: a function's result never refers to its arguments
(spec 7.6).

## 5. KIR

`kir.h` defines KIR, a control-flow graph per function body in the style of
Rust's MIR; `kir.c` builds, analyzes and dumps it
(`bhopc check --dump-kir`).

See the [KIR verification design review](../docs/verification/kir-design-review.md)
for proposed changes to the contract between lowering and C emission.

### 5.1 Structure

- **Locals**: `_0` is the return value, `_1.._n` the parameters, then user
  variables (`user`: subject to definite assignment) and temporaries. A
  `mut` parameter is passed by pointer: its local has type `&mut T` and
  every use is a `KP_DEREF` projection.
- **Places**: a local or module-level variable plus projections (field,
  tuple element, index by a local, deref, variant field, optional value,
  the value or the error of an error union (`KP_ERR_VALUE`,
  `KP_ERR_ERROR`), `KP_LANE`: a constant lane of a vector or part of a
  complex number).
- **Operands**: copy or move of a place, a constant, or a function.
- **Statements**: `place = rvalue`, `check_bounds(i, len)`, `kprint`,
  `panic` (with a panic kind, `explicit` unless lowering sets another),
  `trace place[, from]` (records its span in the error return trace of
  the error union at `place`, `_0`: a new trace for `fail`, or for an
  unwrap of `try` the
  continuation of the trace of `from`, the error union it passes on),
  `format` (a built-in formatter applied to a place, section 5.5) and
  `runtime` (a call of a named runtime function). Rvalues: use, binary
  (with `KRF_CHECKED`), unary, cast, aggregate, optional
  some/null/is-some, error union ok/fail/is-err, to-`Error`, len, ref,
  slice, discriminant, call, range, and the `dyn` rvalues of section 5.5.
- **Terminators**: goto, branch, switch, return, unreachable. A return
  flagged `implicit` is the end of the body reached without `return`; an
  unreachable flagged `implicit` is the end of a `catch` handler block.

Every statement and terminator carries the span its panic reports and that
`#line` uses.

### 5.2 Lowering rules

`lower.c` reads only the AST and the `CheckedBody` tables. Every node with
a `node_const` value is emitted as that constant (an aggregate constant
becomes an aggregate rvalue in a temporary); `node_coerce` conversions
(array or `[]mut` to slice) become `slice` rvalues over the whole place.

- **Order** (5.1): operands left to right, each fully evaluated into a
  temporary before the next. In an assignment the place is evaluated first,
  with its index expressions and `check_bounds`, then the value, then the
  store. A compound assignment `a[i] += v` evaluates the place once.
- **`&&` and `||`** become branches; KIR binary `And`/`Or` are only for
  operands already evaluated.
- **`if` and `match` expressions** assign to a temporary in each arm.
- **Comparisons** of tuples and arrays are calls of compare glue
  (`compare_glue`, `KirProgram.compares`): one KIR body per (type,
  operator, total order or IEEE, generated `eq` or not), with `fn` 0,
  taking two `&T` and returning `bool`. A tuple's body compares element
  by element (lexicographic for `<` and the others), each element
  through its own glue when it is composite; an array's body is a loop
  over the elements (`compare_array_loop`). An IEEE `==` or ordering of
  a struct or enum whose derived `eq` or `cmp` it replaces (4.10) is
  glue too (`compare_nominal`): a struct's fields in order, an enum's
  discriminants first (different variants: `==` is false, an ordering
  compares the indexes), then the fields of the variant both hold,
  through `KP_VARIANT_FIELD`. Only types that reach a float get it, so
  the code of every other comparison is unchanged. Bound: the code is linear in
  the number of distinct types compared, not in their expanded size.
- **Loops**: `while (true)` (the literal) has no exit edge except its
  `break`s, so what follows is unreachable unless a `break` reaches it;
  any other condition branches. A `for` over a range iterates without ever
  computing a value past the last one, in a wide counter (`i128` or
  `u128`): test emptiness, compute `first` and `last` (after `.step(k)`,
  `last` is the last value the stride reaches; `.rev()` swaps them), then
  run the body, `if (i == last) break`, `i += stride` (or `-=`), so a range
  ending at the type's maximum works (5.13). `.step(0)` panics. A range
  value is the same computation stored in a `Range[T]` (`lower_range_value`;
  an empty range has `empty` set), and `r.contains(x)` tests that `x` lies
  between `first` and `last` at a multiple of the stride from `first`.
  `rev` and `step` of any other range value compute the same on its
  fields, with the direction read at run time (`range_value_op`; the span
  and `(span / k) * k` in `u128`, where they fit), and `r.len()` is 0 when
  empty, else `span / stride + 1`, checked into `usize`. A
  `for`
  over an array or slice is an index loop; a `mut` element variable is a
  pointer local (`&mut T`) to the element.
- **Calls** to functions returning `never` (and `panic`) are followed by an
  `unreachable` terminator.
- **Optionals and error unions.** `node_coerce` to `?T` is `opt_some`, to
  `T ! E` is `err_ok` (after `opt_some` for `?T ! E`). `==` of optionals
  compares the `has` flags, then the values when both are present
  (`compare_optional`). `a ?? b` branches on is-some and evaluates `b` only
  for `null`. An unwrap of `try` (`lower_unwrap`, from `lower_expr` for a
  `NODE_UNWRAP` node) lowers the node as its error union, with its raw
  type put back in `node_type` meanwhile (`Lower.raw_unwrap` lets
  `lower_place_raw` treat it as the place it is), then, per layer,
  branches on is-err: the error path preserves the error type and stores
  `err_fail` in `_0`,
  records a `trace` at the node's last token (`end_span`), runs the
  deferred statements and returns; the value path projects
  `KP_ERR_VALUE`. The TRY node itself is its operand's value. `a!` and a
  chain link `a?` are places (`unwrap_place`): the place of a, tested
  is-some (`tested_payload`), projected with `KP_OPT_VALUE`, and
  borrowed once into a reference temporary, a *name* of the payload
  (`KRF_NAME`); what follows continues from `*temp`. So each link costs
  one test and one reference, never the path from the root again, and
  the code, the KIR and the checks are linear in the chain's length
  (OC12). The reference is typed `&T` also when the payload is written
  or lent `mut` through it: a name is no borrow, and the borrow checker
  gives it no mutability (Names of payloads, 5.8), so no flag says which payloads
  are changed. A payload a pointer cannot reach aligned
  (`@packed`) is the place itself. A null `a!` panics `unwrap-null` at
  the `!` in place (`KS_CHECK_SOME`, emitted like a bounds check), so no
  edge leaves the expression and the marks live there are not popped
  first: a panic's unwinding reaps them (7.6). A null link jumps to its
  CHAIN's exit (`Lower.chain_exit`), where `lower_chain` stores `null` in
  the chain's result, and otherwise the chain's value is wrapped with
  `opt_some` unless it is optional already. `a!` consumed by value
  (`own`) of a type that is moved moves the whole optional into a
  temporary, as `??` does, and takes the value out of it; one that is
  copied or retained (`lower_unwrap_value`) is read through the
  reference. A chain link `a?` whose payload is consumed, by a `move
  self` method (`lg.at(.Info)?.field(k, v)`, std.md 10), is moved the
  same way; on the null path nothing moved. `fail e` is the same with a
  `trace` that starts a new trace, except that a `fail` of the `catch (e)`
  binding itself (a NAME, maybe in parentheses, resolving to it) passes the
  caught error on and continues its trace (9.8): `lower_catch` copies the
  caught error union into a temporary (`Lower.caught`, by checker local),
  since the operand's place may be assigned in the handler, and the `fail`
  traces from it. Explicit `Error.from` and `context` preserve that trace.
  Constructing a new enum wrapper starts a new trace. `catch` branches likewise; a handler block ends in an
  implicit `unreachable`. Falling off the end of a `void ! E` function
  stores `err_ok`.
- **Patterns against optionals and error unions** test is-some for every
  level a pattern looks through (`lift_pattern`) and project the value;
  `null` tests is-some false; `ok`/`err` test is-err and recurse into the
  value or error projection.
- **Deferred statements** (6.8). Lowering keeps a stack of the active
  `defer` and `errdefer` statements and destructions (`DeferEntry`); a
  block records the stack's height on entry and, on a normal exit, lowers
  the statements it pushed, last first, then pops them. `break` and
  `continue` leave those pushed since their loop began
  (`LoopFrame.defers`); `return`, `fail` and `try` leave all of them, and
  jump through a cleanup ladder (6.8's note, `ladder`): each entry's
  cleanup is lowered once per (target, mode) into a rung block that goes
  on to the rung of the entry below it, and every exit leaving that
  entry towards that target jumps to the same rung. An exit walks down
  only to the first entry that already has its rung. The targets are the
  function's two return blocks (`return_block`: success and error) and
  the loops' exits and heads. Destructions go through drop flags, so one
  rung serves exits where an owner holds a value and exits where it was
  moved out. A normal exit runs only `defer`s; `fail` and the error path
  of an unwrap run `errdefer`s too, binding the error from `_0`; `return u` of
  an error union runs each `errdefer` only if `_0` holds an error. A
  block value (`if`/`match` arms, `unsafe` expressions) is evaluated into
  a temporary before its deferred statements run. Bound: the rungs are at
  most the entries times the targets each one's exits reach (the returns
  and the enclosing loops), so cleanup code is linear in the body, not
  exits times entries.
- **`match`** works on the scrutinee's place: a place expression (a
  local, a field, an element) is not copied, its index expressions are
  evaluated into temporaries and bounds-checked once; any other value is
  evaluated once into a temporary. The arms are tested in order on that
  place: a variant by its discriminant (a C-style enum by its value),
  literals with `==`, ranges with two comparisons, tuples element by
  element, then the guard. Payload bindings refer to the matched place;
  other bindings copy their value, which reads the same as the borrow of
  6.6 since every milestone 2 type is plain and a valid program cannot
  change a borrowed value. Milestone 5 turns these copies into references
  (`ref` rvalues of the place) and milestone 6 adds moves out of the place
  for `match (move s)`, without changing the tests. The block after the
  last arm is `unreachable`.
- **Vectors, matrices, complex numbers**: operators stay single KIR
  binary, unary and cast rvalues on whole values (C emission makes the
  lane loops); masks combine with `&&`/`||` without branching. A
  lane-wise comparison becomes its plain comparison (`bop_base`) with the
  mask as result type; `==` of vectors has `bool` as result type. Literals and
  broadcasts are aggregates (a matrix broadcast builds one column first);
  a one-letter swizzle or part is a `KP_LANE` place; a longer swizzle is an
  aggregate of lane copies, and assigning to one evaluates the base place,
  then the value (for `op=`, the current lanes combined with it) into a
  temporary, then stores each lane. `all`, `any` and `blend` are single
  `KR_LANES` rvalues (`KirLaneOp`), which C emission makes into lane
  loops. Constants of these types are single KIR constants.
- **Places inside `@packed` structs** may be misaligned for their type,
  and C code must not dereference a misaligned `T *` (section 6). Every
  reference to such a place is an error (`packed-field-reference`, 4.7,
  section 4.18), so lowering never forms one; the only address of
  a misaligned place it still takes is a read-only aligned copy for the
  comparison glue (`aligned_copy`). C emission copies a misaligned
  operand or destination of a lane helper or an overflow builtin, which
  take pointers (`cg_misaligned`, section 4.18).
- **`old` operands** are owned copies (14.2): a plain value is copied
  (`KRF_ALIAS`), a managed one (`str`, `ref`, `shared`, `Weak`) is
  retained into an owner of its own (`KRF_RETAIN`, `Lower.old_owners`),
  dropped by `drop_olds` after the `ensures` clauses on every exit
  (`return_block` on success and error, `finish_body`). The checker
  rejects an operand that would need an implicit copy of an owned value
  or of a type parameter that is not `Plain` (`old-not-copyable`).
- **Contracts** (debug builds, 14.2-14.5). Each check is a branch to a
  block that panics (`fail_unless`) with the clause, `assert` or `as` as
  its span. On entry: the `requires` clauses in order, then the `old`
  operands into their locals. At every return that may succeed, after the
  deferred statements (`do_return`; not after `fail` or the error path of
  an unwrap): if `_0` holds an error nothing, else `result` gets `_0`'s value
  and the `ensures` clauses are checked; falling off the end of a `void` or
  `void ! E` function does the same. The clauses are lowered once per
  function (14.2's note), in the success return block that every such
  return jumps to after its cleanup (`return_block`). A `while` checks its invariants at
  the head block, before the condition, which `continue` also reaches; a
  `for` checks them after binding the loop variables. Clauses marked as
  using ghost code, and `decreases`, are not lowered; nor are ghost
  bindings. A quantifier is a loop over its range (`lower_range`) that
  stops at the first element that decides it. `e as T` into a refined type
  converts to the underlying type, then calls the type's `where` function
  and panics `refinement-failed` at the `as` when it returns false
  (`refine_check`). The function is lowered once per refined type
  (14.4's note; `where_instance`, cached in `KirProgram.where_by_decl`)
  from the predicate's checked body, taking `self` by reference and
  returning `bool`.
- **Function literals** (`lower_closure`) are lowered into bodies of
  their own while the enclosing body is lowered. They share the
  enclosing body's tables indexed by checker local (`lmap`, `caught`,
  `payload`, `captured`, `capture`): a literal's own locals are disjoint
  from the others, and the entries of its captures are restored when its
  body is done. Bound: the tables are allocated once per checked body,
  not once per literal.
- **Unions**: a literal is `KR_AGGREGATE` with the field index in `op` and
  one operand; C emission zeroes the whole union (its first C member is a
  byte array `z` that spans it, so `{ 0 }` clears every byte) and then
  stores the field.

### 5.3 Analyses on KIR

`kir_check_body` runs on every body:

- **Definite assignment** (4.1): a forward analysis over user locals. A
  block's entry state is the union over its predecessors of the locals
  some path leaves unassigned (`un`) and of those some path moved out of
  (`mv`), starting from nothing for blocks not yet reached, so
  unreachable code (after `return`, or after a `while (true)` with no
  `break`) never reports. A use is a copy or move, a reference, a `mut`
  argument (a reference), or an assignment to a projection of the local
  (whole variables only: `p.x = 1` needs `p` assigned). The earliest
  unassigned use of each local is reported once. Both sets keep only the
  user locals live at the block's entry (a backward liveness over user
  locals, counting every read of one as a use): a local that is not live
  is assigned before its next use on every path, so it counts as
  assigned. In a body without errors both sets are empty. The sets and
  the liveness are persistent tries (`idset.h`), so blocks whose sets
  are equal or nearly so share them; within a block the state is one
  flag word per local with a list of those touched, and joining it into
  a successor looks only at those. Its cost is the statements times the
  locals live at once, not blocks times locals.
- **Missing return** (4.2): a reachable implicit return in a function with
  a result is `missing-return`, at the body's closing brace (a `void ! E`
  function returns success there instead).
- **Catch handlers** (9.4): a reachable implicit `unreachable` (the end of a
  `catch` handler block) is `catch-handler-completes`.

After the checks, every body kept has its moves forwarded
(`kir_forward_moves`): lowering puts each value it makes in a temporary
and moves it on (`_6 = Call(new); _8 = move _6`), and a temporary with
drop glue lives in its frame record, in memory, so each move is a copy
that reloads what was just stored. A temporary used only by such a move,
whose assignment is the last statement before it but drop-flag stores,
is assigned to the move's target instead and the move goes; the target
may be the result, `_0`, so that `return Ok(x)` builds the result in
place. Likewise `_t = Ok(move _a)`, after `_a`'s assignment: that one
stores into `_t`'s value (`_t.ok`) and the Ok becomes `Ok()`, which sets
only the header, so that a large value, a record a derived `decode`
returns, is built where it ends up; a later move of `_t` takes the
value's store along. The
temporary loses its flag, so it takes no place in the frame record; its
drops stay, by the old flag, which is clear wherever one reads it, so
that the drop glue a build makes does not depend on whether its KIR came
from the cache (9.10). A chain folds in one pass. It looks at each statement
twice and keeps three words per local. In json_bench it made typed
records decode 10% faster.

### 5.4 Function instances and monomorphization

A KIR body implements a function *instance* (`InstId`, `KirInstance` in
`kir.h`): a function with the type arguments of one instantiation.
`KirBody.inst`, the `KO_FN` operand of a call, `KirProgram.main` and the C
name `kf_<InstId>` all name instances, which `kir_instance` makes on first
use. In milestone 2 no function has type parameters, so each function has
exactly one instance, without type arguments.

Instances with type arguments are keyed by a hash of `(fn, targs)`
(`KirProgram.inst_by_hash`, chained by `inst_next`). Each checked generic
instance (section 4.9) has its own `CheckedBody`, checked against the
concrete types, so lowering needs no substitution inside a body: it lowers
`CheckResult.instances` like ordinary bodies, as
`kir_instance(fn, targs)`. A call or function value whose `node_res` holds
type arguments (`aux`) names the callee's instance with them and takes its
parameter modes from the substituted signature (`generic_sig`). Field
defaults of an instantiated struct are read from its generic's fields
(`origin`).

**Trial lowering of generic bodies.** A generic body is checked at its
declaration (8.4), also when nothing instantiates it, and the checks that
run on KIR (`use-after-move` of values of concrete types, the borrow
checker) need its KIR. `check_body` keeps each generic function's own
`CheckedBody`, checked with its type parameters
(`CheckResult.generics`), and `lower_program` lowers each once more
before the instances, into a `KirProgram` of its own that is never
emitted, and runs `kir_check_body` and `kir_check_borrows` on it. A type
parameter is owned there (`type_class`), so its values move as 8.4 says.
A call of a method that the parameter's constraints provide has no
callee to lower: `trial_param_call` lowers it with the interface's
signature, passing the receiver and the arguments in their modes. What
only an instantiation fixes, and the KIR checks do not read, is opaque
in the trial (`Compiler.generic_trial`): a constant whose value an
instance decides (`sizeof(T)`, `alignof(T)`, a constant parameter `N`,
`T.MIN`, `T.MAX`, and what is computed from them, which the checker
marks `NODE_CONST` without a value) is a
call of no function that returns a fresh value of its type
(`instance_value`, `trial_opaque`); and the conversion of a value of a
type that mentions a type parameter to `dyn I` is lowered as in any
body, so it lends the same place, with a placeholder for the table
(`vtable`). A construct the trial still cannot lower, such as a function
the checker reached through the type parameters that no constraint
provides, is counted without printing while
`Compiler.quiet_unimplemented` is set; the trial is then dropped with
its diagnostics, and the first such construct (`Compiler.trial_miss`) is
reported not implemented ("checking a generic body containing this
construct"), so that the run fails (exit 2) rather than leave the body
unchecked. Errors of a trial are the program's errors. An instance whose
KIR checks find errors is not implemented ("a borrow error that only
this instantiation has", or a move error), unless its generic body's
trial already reported errors.

### 5.5 Interface values and formatters

A `dyn I` value is a pointer to the value and a table (8.6). Lowering
makes the tables and formatters as it needs them, in `KirProgram`
(`vtable`, `formatter` in `lower.c`), keyed by type:

- **Tables** (`KirVtable`, its `KirSlot`s in `slots`). The table of type T
  for interface I holds one slot per interface I includes directly, in
  the order I lists them (`KSL_TABLE`, T's table for that interface), then
  one per method of I's own, in declaration order: T's method instance
  (`KSL_METHOD`), or for `Format` T's formatter (`KSL_FORMAT`). A type
  without a declaration conforms to a user interface through its
  built-in methods too (`builtin_method_sig`, 8.3, section 4.9), and its
  table holds them: a declared one (std 3) is its function, a `format` is
  its formatter, a range's `next` is `KSL_RANGE_NEXT`, and the others are
  the instance for T of a generic function written in BunnyHopper that calls
  the method (`builtin_method_fn`), so their code is the call's: for
  `eq`, `cmp`, `clone` and `hash`, std/prelude's `dyn_builtin_eq`, `_cmp`
  and `_clone` and std/hash's `dyn_builtin_hash`, instantiated with T;
  for each method of builtin.c's table, a wrapper generated from the
  table into std/prelude as a file `<builtin>` (`builtin_wrappers_text`,
  added by `program_resolve`): `interface DynBuiltin_len[R] { pure fn
  len(self) R; }` and `pure fn dyn_builtin_len[T: DynBuiltin_len[R],
  R](x: T) R { return x.len(); }`, instantiated with T, the method's
  argument types and its result type. The checker enqueues that instance
  at the conversion (`need_builtin_method`). So a
  `dyn I` converts to a `dyn J` for an included J by following table
  slots (`dyn_upcast_path`), and a method is found by a path to the table
  that holds it and its slot (`dyn_method_slot`). Paths are `KirVtNode`s
  (`kvp_` helpers in lower.c, read by cgen and kept by incr_kir): a node
  is one step and a link to the rest of the path, shared between the
  paths that end alike, so a dispatch at include depth n costs one new
  node per site rather than n. Which interfaces an interface includes,
  and through which declarer, is memoized once per interface
  (`IfaceInfo`, `Program.iface_memo`, an iterative walk in generics.c);
  an include cycle is `interface-include-cycle` at each interface on it
  (`check_include_cycles`, program.c; 8.1).
- **Formatters** (`KirFormatter`): T's `format` method instance, or a
  built-in one from its elements' formatters (arrays, vectors, matrices,
  tuples), or a leaf (integers, floats, `bool`, `char`, `str`, `Error`,
  complex numbers, `Ordering`). A distinct type without `format` shares
  its underlying type's. A `&T` or `ref T` formats its target; an
  optional or a tuple whose second-class parts are read-only `&T`s, or
  themselves convert, such as `Map.get`'s `?&V` or an iterator's
  `(&K, &V)`, converts to `dyn Format` as a view struct does
  (`second_class_to_dyn`).
- **Conversion**: `KR_DYN` of a place, after copying the value into a
  temporary (the conversion borrows it, 5.1); a `mut` argument to a `mut
  dyn` parameter takes the argument's place itself; `KR_DYN_UPCAST` for a
  `dyn J`. A call through a table is `KR_DYN_CALL` (the receiver, then
  the arguments in the method's modes).
- **`Box[dyn I]`** (3.4) is checked as the instance of `Box` it names,
  but represented as a `shared dyn I` of one handle (`box_dyn_repr`:
  cgen's `repr`, the layout, and its drop glue, which releases it). A
  `Box[T]` converts by moving the value out (`into_inner`, which the
  checker instantiates) into a new counted object (`KM_NEW`, `KM_REF_DYN`);
  a `Box[dyn J]` upcasts as a `shared dyn J` does. `*b`, and the receiver
  of a method of I called on b, is the `dyn I` (a `dyn mut I` when b is
  mutable) retyped from the handle (`box_dyn_place`, `KM_RETYPE`).
- **Panics at the caller.** A std function declared `@track_caller`
  (`DA_TRACK_CALLER`, an attribute only std may write) has each direct
  call record its site first (`emit_caller_site`, `bhop_caller_site`, a
  thread-local site), unless the caller is `@track_caller` itself, which
  passes its own caller's on. `builtin.caller_panic("kind", msg)` is a
  `KS_PANIC` with `aux` 1, `bhop_panic_caller`, reported at that site:
  Slab's stale keys, Deque's indexes and encoding's duplicate names
  (std.md "reported at the call").
- **Packs**: the extra arguments, each converted to `dyn I`, go into an
  array temporary of the caller (one element at least), passed as a
  `KR_SLICE`; a spread passes its slice on, or upcasts each element into
  a new one (`KR_DYN_SLICE`).
- **Formatting calls** are `KS_RUNTIME` statements: `io.print`'s
  `builtin.io_print` is `bhop_io_print` (`io.eprint`'s `builtin.io_eprint`
  is `bhop_io_eprint`), `Formatter.write` and `print` are
  `bhop_fmt_write` and `bhop_fmt_print`, and a `kprint` with a
  specification or an argument that the runtime does not print itself is
  `bhop_kprint_fmt` with a pack of its arguments (other `kprint`s stay
  `KS_KPRINT`). `x.format(mut f)` built in is `KS_FORMAT`.
- **Errors**: `KR_TO_ERROR` of a type the runtime does not print carries
  its formatter (`aux`), and so does `KirProgram.main_error_fmt` for an
  error type of `main`.

### 5.6 Ownership and the prelude's containers (milestone 5, part 1)

**Classes.** `type_class` (types.c) sorts types as 3.1 does: plain,
owned (a type with a `drop` method somewhere in it, a `builtin.Buf`, or
`Error`) and second-class. A `drop` method is valid only as exactly `fn
T.drop(mut self)` on a struct that is not a view struct or an enum that is
not C-style (`Decl.drop`). Owned values are moved; so are second-class
values that grant mutable access, which need no destruction.

**Owners and drop flags.** An owner (`KirLocal.owner`) is a user
variable, a `move` parameter, or a temporary holding a fresh value
(`to_temp`, `owning_temp`). An owner of a type that needs destruction has
a drop flag, a bool local that is true while it holds a value: `kir_push`
sets it on a whole assignment and clears it on a move (a `KO_MOVE`
operand). `own()` turns a use that consumes a value (a binding, an
aggregate, a result, a `move` argument, `fail`) into a move out of a whole
local, and reports `move-out-of-borrow` for a field, an element, a
borrowed parameter or a pattern binding. Destructions are scheduled on the
same stack as `defer` and `errdefer` (`DeferEntry.drop`), so they run at
every exit in one reverse order (7.4); temporaries are destroyed at the
end of their statement (5.1), an initializer's before the binding's scope
begins, and `move` parameters after the body's locals. Assigning to an
owned place destroys the old value after the right side is evaluated.
`match (move e)` (6.6) moves the operand and lets a binding own the part
it binds, when the type has no `drop` of its own. `take` and `replace`
(7.2) are built in.

**Use after move.** Definite assignment in `kir.c` treats a move as
de-initialization: using a moved local, also on only some paths or in a
later loop iteration, is `use-after-move`, and the moved value is not
destroyed (its flag is clear). A generic body is checked once, before
instantiation, by the same check on its trial lowering (section 5.4),
where a value of a type parameter without `Plain` is owned, so it is
moved by a consuming use and may not be used afterwards, and a path that
ends in a `never` call reaches no later use. A body whose trial is dropped
is reported not implemented (section 5.4).

**Drop glue.** `KS_DROP` destroys a place with drop glue
(`KirProgram.drops`, one `KirDropGlue` per type, made on first use by
`drop_glue`): the type's own `drop` instance first, then its parts in
reverse order (struct fields, the active enum payload, array elements,
tuple elements, an optional's value when present, the active member of an
error union). cgen writes each as `kdrop_N(T *p)`, and a `kdropv_N(void *)`
wrapper for the runtime.

**Union construction.** A C compound literal zero-fills every member it
does not name, so building a tagged value with one would clear its whole
inactive storage: 88 bytes for each `.Null` of std/json's `Value`. So cgen
stores members one by one: an enum's active payload (one compound literal
of the variant's payload struct, evaluated before the store, so it may
read the destination) and then its `tag`; an error union's value or error
(unless void), `err` and `trace = 0`; a null optional's `has = false`
alone. Plain types are no exception: `bitcast` and raw reads see
unspecified bits in inactive storage (spec 13.1). A boxed destination
keeps aggregate initialization, since its place cannot be emitted twice
without allocating another box. Typed operations read only the
active member: derived `eq`, `cmp`, `hash`, `clone`, `format` and codecs
match on the tag, drop and scanning glue use only the active payload, and
cgen emits no bytewise comparison or hashing of a whole value. Unsafe
raw-memory dumps must not assume inactive storage is initialized.

**std-only builtins.** Inside `lib/std/` only, `builtin.<name>` also
names `Buf[T]` (`TY_BUF`, an owned raw pointer to Ts, which its holder
frees in its `drop`) and the operations `buf_null`,
`buf_realloc`, `buf_free`, `buf_read` (moves an element out), `buf_write`
(moves one in over whatever the slot held), `buf_drop` (destroys one in
place), `buf_needs_drop` (a constant of the instance: whether an element
has a drop, so that a loop of `buf_drop`s over plain elements is skipped
whole), `buf_is_null` (whether a buffer is the null one, a pointer
comparison; `Map` keeps no length beside its buffer), `buf_move` (moves a run bitwise), `buf_write_array`,
`buf_clone_from` (clones a slice's elements in: one `bhop_buf_copy` when
an element is plain and declares no `clone`, else each element's clone,
as `x.clone()` calls it, in a loop), `buf_slice` and `buf_slice_mut`,
`str_bytes`, `fmt_str`
(formats into a new `str`) and `fmt_append(mut l, fmt, args)` (formats,
then appends to the `List[u8]` l with one copy, growing it as
`List.grow` does). They lower to `KR_BUF` rvalues (`KirBufOp`) and
runtime statements; the runtime side is `bhop_buf_*`, `bhop_format_str`
and `bhop_format_append`, which takes pointers to l's fields `buf`,
`size` and `cap`: lowering reads a List's fields by position.

**UTF-8 construction.** `builtin.from_utf8` resolves to the prelude's
`Str.from_utf8`: one validating implementation, returning `str ! Utf8Error`.
`builtin.from_utf8_unchecked` is a public, pure, call-only intrinsic for an
owning copy of already valid UTF-8; its checker requires `unsafe` without a
std exception. It lowers to the existing `KB_STR_FROM_BYTES` copy operation.
The old `builtin.str_from_bytes` name is removed, not retained as an unchecked
safe alias. The prelude validates before its explicit unsafe copy, while
StringBuilder's unsafe calls rely on its valid-text invariant.

`str.from_utf8_owned(move List[u8])` validates before the std-only unsafe
`builtin.str_take_bytes(mut bytes)`. The latter lowers to `KB_STR_TAKE_BYTES`
with mutable pointers to the list's `buf`, `size` and `cap`. Runtime adoption
clears all three fields, so normal list destruction is harmless. Nonempty
input allocates only a shared owner recording the original payload allocation;
empty input frees reserved capacity and returns the static empty string.
Invalid input never reaches adoption and ordinary error cleanup frees the list.

**The prelude.** `lib/std/prelude/` (`list.bhop`, `map.bhop`,
`string_builder.bhop`, and from milestone 10 `set.bhop`, `deque.bhop` and
`box.bhop`) is loaded into every program
(`Program.std_prelude`), and the universe holds `List`, `Map`,
`StringBuilder`, `Set`, `Deque` and `Box` (`list_decl`, `map_decl`,
`sb_decl`, `set_decl`, `deque_decl`, `box_decl`), so they need no
import; `type_name` prints them unqualified. Declarations private to the
prelude stay visible inside instances made from other modules
(`FILE_ANY`, `vis_file`), since a type argument's conformance was checked
where it was used (8.3). The files of `lib/std` also see the private
methods and associated functions of the prelude and of each other's
modules (`private_method_visible`), so that std modules share helpers
without making them API (section 7.14). The rule is the bootstrap's
only, not the language's, and the self-hosted compiler does not have it:
of the spare-capacity API only `List.capacity` is public (std.md 4.1),
and a way to write the spare capacity in place is not specified yet. bhopc itself knows these things about the
containers (`std_seq_elem`, `std_container`):

- A `List[T]` converts to `[]T`, and as a `mut` argument to `[]mut T`; a
  `StringBuilder` converts to `[]u8`, read-only. Both index and slice as
  their slices, and `for` iterates a list by index. Lowering takes the
  slice from the fields `buf` and `size` (`seq_place`). A write through
  such a `[]mut T` temporary is a write of the container's place: cgen
  finds the `KB_SLICE` that made it (`seq_origin`) and checks the write
  in the object holding the container, with what the written place
  holds (7.6, 7.7, 7.9), so `o.tags[1] = t` and `o.tags[1].sub = s`
  trap `finalized-write` as a write of `o.tags` would. A `[]mut T` of
  the elements lent as a whole (a `mut` argument, a slice expression,
  `seq_place_how` with `lend`) is a `KB_SLICE` with `KRF_MUT`, which cgen
  checks where it is made as a mutable borrow of the container's place
  (`emit_stmt_access`), so `f(mut o.tags)` and `o.tags[0..2]` trap as a
  store would; an index or a `for` takes one element at a time and is
  checked at its write.
- `List.from(a)` calls the private `from_array` (an array, moved in) or
  `from_slice` (anything that converts to a slice, cloned; needs
  `Clone`); `List.from` as a function value is not implemented.
- The index of `insert`, `remove` and `swap_remove` is checked at the call,
  so that a panic names the caller's line.
- Format specifications apply to a list's elements and a map's keys and
  values, and to a builder as to a `str` (check_format.c).
- `split_at` (5.7) is a built-in method of arrays, slices and lists, and
  `to_array[N]()` (5.7) of slices and lists (section 4.9).

`Map` is a hash table that keeps insertion order (from milestone 10).
A map is one pointer, `table: Buf[MapTable[K, V]]`, so that a value
holding one stays small (std/json's `Value` is currently 40 bytes): null for a map
that has no table yet (`new`, the zero value, and so `take`), else a
buffer of exactly one `MapTable`. The first insertion makes the table,
and `with_hasher` makes it at once unless its hasher is the default
one; it then lives as long as the map. In the table,
`entries: List[?(K, V)]` holds the entries in insertion order, with
`null` for a removed entry (a tombstone). While `slots` is empty,
`small_hashes: [11]u64` stores the hashes in the table itself.
`find_hashed` scans those hashes and checks key equality on a match.
When the map builds its index, it copies the inline hashes into
`hashes: List[u64]`, which keeps hashes dense for probing and rebuilding.
Indexed maps use `slots: List[usize]` as an open-addressing index, a power
of two in size and at most three quarters full. A slot holds an entry's
index plus one (0 is empty),
probed linearly from
the key's hash multiplied by a 64-bit odd constant and folded, since
FNV-1a's low bits mix poorly. Keys are hashed with the table's `hasher`, a
copy of the `Hasher` given to `with_hasher` (std/hash's default for
`new`). A removal leaves a tombstone, and once tombstones make up half the
entries the list is compacted and the index rebuilt, so every operation
takes amortized constant expected time and iteration skips at most as
many tombstones as live entries. The stored hashes keep the index
consistent when a key's `hash` or `eq` is a logic error: the map then
finds wrong entries but stays memory-safe and terminates (std.md 3).
`Map.drop` destroys the table, whose entry list destroys the entries
last first. cgen knows the layout (`fin_std` 4: a `Map` whose only field
is a `Buf`): trace, finalization, shared-trace, finalization-mark and
free glue reach the one `MapTable` through the pointer when it is not
null, and the entries through the table's lists as for any list; the
finalization glue of a map runs no `drop`, as a list's does not. The
builtin `buf_is_null` tells the null table apart.

Private Map construction helpers include `insert_new`, which inserts an absent
key and returns its entry index, and `replace_value_at`, which replaces the
value at that index. No structural change may occur between these calls.
The native JSON tree reader instead uses `insert_unique` after its exact
source-name index has established uniqueness, inserting the completed child
without a placeholder or a second duplicate lookup. Errors destroy the owned
partial Map. These are std-internal helpers under the existing bootstrap
visibility exception (section 5.6), not a public or language-portable entry API.

`StringBuilder` holds a `List[u8]`; consuming `finish` adopts its bytes
through `str_take_bytes`, without a payload copy or repeated UTF-8 validation
(section 5.9). Borrowing `format` still makes an independent string copy.

The other collections of milestone 10 are built on `List`, so that the cycle
collector, finalization and free glue, which know a `List`'s buffer
(cgen's `fin_std`), trace their elements with no code of their own:

- `Set[T]` is a `Map[T, void]`, with the same order, results and
  destruction order.
- pkg/collections (ordinary package types, `import "pkg/collections"`):
  `SortedMap[K, V]` is a B-tree in an arena, `nodes: List[Node[K, V]]`
  with a free list, each node holding up to 11 entries in a
  `List[(K, V)]`, its children's indexes, and its parent's
  (btree.bhop). Insertion splits full nodes upward, removal swaps an
  inner entry with its predecessor and refills underfull nodes by
  rotation or merge, and iterators and `range` walk by a `Cursor` of
  (node, position) and an end, through parent links, so each step is
  amortized constant and every lookup O(log n). `SortedSet[T]` is a
  `SortedMap[T, void]`. `drop` destroys the entries from the last one to
  the first (spec 7.4). `PriorityQueue[T]` is a binary max-heap in a
  `List[T]` in the layout std.md gives, with `sift_up` and `sift_down`
  swapping elements bitwise (the private `List.swap_at`).
- `Deque[T]` is two lists back to back: `front` holds the elements before
  the middle reversed, `back` the rest in order. Popping from an empty end
  moves half of the other list over, so each operation takes amortized
  constant time. Its `drop` destroys `back` last first and then `front`
  from its first element, so the deque is destroyed from the back to the
  front (spec 7.4). `d[i]` is checked against the length at the indexing
  expression (`deque_index_check`, as for `List.insert`), and `at` and
  `at_mut` make it `IndexMut[T]`, so `for (mut x in d)` works by rule 4
  of spec 6.5.
- `Box[T]` is a list of exactly one element, allocated for one.
  `into_inner` sets the length to 0 before it reads the value out, so the
  list's `drop` frees the buffer only. A type may hold a box of itself as
  it may hold a list of itself.

Format specifications apply to the elements of a `Set` and a `Deque` and
to a `Box`'s value (`std_container`, check_format.c).

`ParseError` is predeclared with `Ordering` (`prelude_text`), and
`parse_int` and `parse_float` are functions of the prelude (`parse.bhop`)
that the universe holds. `parse_int` accumulates in `T` itself with
wrapping operations, downwards for a negative value so that a signed
type's minimum is reached, and tells overflow from the wrapped result;
an overflow is reported only once every byte is known to be a digit, as
`Invalid` wins. Its base is checked at a direct call
(`parse_base_check`), so that the `invalid-argument` panic names the
caller's line; through a function value, the body's own check panics
with `explicit`. `parse_float` checks the syntax in BunnyHopper and leaves
the value to `bhop_parse_decimal` (C's `strtod`, which glibc rounds
correctly in the current rounding direction). For a type narrower than
`f64` it rounds to odd: the value toward zero, with the lowest bit set
when the two directed roundings differ, which the conversion to `T` then
rounds once, correctly.

**Errors.** `Error` is managed (spec 9.5): it refers to an immutable,
counted heap copy, and copying it copies the reference
(`bhop_error_retain`). `KR_TO_ERROR` moves any value but an `Error` into a
heap block made by `bhop_error_new`, together with its formatter, its drop
glue (`op`, a `kdropv_N`) and its type's identity, `cn_error_tid` (the
low half of the type's stable hash, section 9.8, past the runtime's
reserved 0 and 1), which `is` and `downcast` compare; the last `Error`'s
glue `bhop_error_drop` destroys the value and frees the block. `fail` and
the conversions at an unwrap move the error into the result.

The other members are std/prelude's `error.bhop`, declared on the alias
`Err` (`builtin_owner`): `context`, `cause` and `downcast` are
intrinsics on the runtime (section 7), `trace` is BunnyHopper walking the
trace ring through two private intrinsics, and `Error.from`'s
`builtin.pending()` body is lowered as the conversion of `fail`. An
`Error` carries the trace of the error union it came from: the
`KS_TRACE` of a `T ! Error` also copies the union's `trace` into the
`Error`. `lower_fail` passes on the caught error (9.8) also through
calls of `context` and `Error.from` around its name.

**Errors held out of line** (spec 9.1, docs/error-representation.md). An
error union whose `E` is not plain, not `Error`, and larger than a `str`
(24 bytes, `TYPE_ERR_INLINE_MAX`) holds `E *error` instead of `E`
(`type_error_boxed`, memoized), so its size does not grow with `E`'s and
the success path copies only the tag, the trace and the value. A plain
error stays inline: plain unions copy as bits. The box is laid out as the
runtime's `Error` block (section 7), so a conversion to `Error` takes it
over. The block of a sendable `E` is immutable while shared, counted
atomically, and crosses tasks as `Error` does:

- `fail` builds it with `bhop_errbox_new` (one allocation, error path only),
  storing `E`'s `kdropv_N`, `kfreev_N`, `kret_N` (for a managed `E`) and
  its type identity; `KR_ERR_FAIL`'s `op` names the drop glue.
- The union's glue checks the tag, then retains (`bhop_errbox_retain`),
  releases (`bhop_errbox_drop`) or reaps (`bhop_errbox_reap`) the block;
  shared tracing visits the value behind it.
- Lowering moves the error out of a union (`take_error`) at `catch (e)`,
  `match` with `err(e)`, and `try`. cgen reads the value through the
  pointer, then `bhop_errbox_take` frees a block of count 1 without
  dropping, or retains the value it copied and releases the block.
- `try` to the same `E` passes the pointer on (`box_passed`): no copy, no
  allocation. Converting to `Error` takes the block over
  (`bhop_errbox_error`): the header already holds what `Error` needs.
- A mutable borrow of the error (`match (mut u)`) goes through
  `bhop_errbox_unique`, which copies a shared block first (copy on write),
  so copies of a union stay independent values.
- An `E` that is not sendable (it holds a `ref`) has a block of its own,
  never shared: the union's retain glue copies it (`bhop_errbox_clone`,
  error path only), so the block is a part of the union as an inline value
  is. Its trace, finalization and mark glue go through the pointer, so the
  collector's trial deletion counts each reference in it once, and its
  free glue releases the value without its `drop`s (`bhop_errbox_free`),
  where `bhop_errbox_reap` would run them when not reaping (phase 2 of 7.9
  runs free glue with `bhop_reaping` clear). A shared block, by contrast,
  holds nothing to trace and is finalized with its block.

### 5.7 References and N-dimensional views (milestone 5, part 2)

**References.** `&T` and `&mut T` are `TY_BORROW`, made by `KR_REF` and
used through `KP_DEREF`. A `mut` parameter is passed by pointer
(`KirLocal.by_pointer`), and so is a `mut` element of a `for` loop
(`LK_ELEM_REF`). A borrowed parameter that a second-class result may
borrow (7.5) is passed by pointer too, read-only (`by_ref`,
`param_by_ref` in lower.c): the receiver unless it is a slice (whose
result borrows what the slice refers to, so that `src.bytes().trim()`
does not borrow a temporary), or a parameter of an owned or
managed type, so that the result points into the caller's place and not
into a copy. Function values and `dyn` tables pass such a parameter by
value, and their thunks take its address (cgen.c). An owned value passed
to a borrowed parameter is a shallow copy marked `KRF_BORROW`
(`borrow_arg`), which the borrow checker treats as a borrow. The `Map`
methods that return references (`get`, `get_mut`, `get_or_insert`,
`keys`, `values`, `iter`) are written in BunnyHopper in `map.bhop`.

`a.eq(b)` and `a.cmp(b)` of a built-in type through a reference
(`r: &f64`) dereference both operands before the built-in comparison,
so they use the total order of 8.5 as on the value itself.

An assignment whose right side is read from a part of a place, as in
`a[0] = a[1]` on a `List`, copies that value into a temporary before the
store, so the read-only borrow that reaches it ends before the left
place is written (5.1, 7.3).

**Views** (3.6, 5.7). A view `[,]T` (`TY_VIEW`, its rank in `n`) is a
pointer, then the extents and the strides of its dimensions, in
elements. check_view.c checks the calls that make views (`reshape`,
`reshape_col_major`, `strided`), their methods, and indexing with one
position per dimension, a block of ranges, or a line with one range.
They lower to `KR_VIEW` rvalues (`KirViewOp`): an element is the view's
pointer at the offset `KV_OFFSET` computes (`KP_INDEX` of a view), a
block is a view, and a line is a slice. cgen keeps the pointer, and the
runtime's `bhop_view_*` functions compute extents, strides and offsets and
trap (runtime/README.md). A nested array converts to a view of all of it
(`KV_OF_ARRAY`). `split_at` of slices and `split_rows` and `split_cols`
of rank-2 views make two parts marked `KRF_PART`, which the borrow
checker lets be live together.

**Temporaries and storage.** A local's scope ends with a
`KS_STORAGE_DEAD` (`DeferEntry.dead`, emitted with the other exits of
its block), after which a borrow of it is `borrow-outlives-source`. An
element read through a `List`'s index takes a read-only slice
(`Lower.reading`), so that reading a list does not borrow it mutably,
and so does a `for` loop over a `List` without a `mut` name.
A `for` loop over an array indexes it through a reference held for the
whole loop, mutable when the loop has a `mut` name, and a payload
binding of a `match` refers to the payload through a reference to the
matched place: both are borrows the checker sees. A `fn` closure that
modifies a capture grants mutable access, so it is moved, not copied
(3.1): the temporary holding it, and locals it is copied into, are
marked `KirLocal.mut_closure`, and `own()` moves them.

### 5.8 Moves and the overlap rule

The core redesign replaced the borrow checker (borrow.c, loans, method
footprints, marks) with the rules of spec chapter 7: values are passed by
value, a parameter is a read, `mut` or `move` operand, and the operands
of one call must not overlap where one of them may be changed (7.3).
Three passes share the work.

**Moves (kir.c).** `kir_check_body` runs a forward analysis of the
initialized and moved state of each local and part on KIR, and reports
`use-before-assign`, `use-after-move` (each use, once per line) and
`missing-return`. A `move` out of a place that cannot be moved out of (an
element, a part of a read parameter or of a block parameter not declared
`move`) is `move-out-of-place`, found by the checker (check_expr.c
`check_move_operand`, check_stmt.c `for_temp_part` for an owned part of a
temporary that has a `drop`). The checker holds those errors
(`SEV_HELD`) through lowering, so lowering's own move errors are reported
in the same run; `diag_settle_held` and `diag_settle_held_late` promote
the held ones that lowering did not repeat.

**Kinds across modules** (3.1). `type_hidden_kind` (generics.c) says
whether the code of a file treats a type as owned though its fields make
it plain or counted: a `pub` struct or union of another module with a
private field that does not list `Plain` (`hides_fields`, which the
conformance to `Plain` and `Send` asks too), and every type that
contains one, through fields, payloads, elements, tuple elements, an
optional, an error union or a distinct type, not through a handle. The
predeclared types are exempt. Lowering (`hidden_kind`: `tracked`,
`managed`) and the memory checker (`mc_class`) ask it for the body's
file; an instance asks nothing, since its generic definition moved the
values of a type parameter already.

**The overlap rule (memcheck.c).** `memcheck_body` walks the AST of each
checked body once, at the start of its lowering (`lower_body`), following the model of
compiler/BunnyHopper/Spec/Memory/Core.lean (`CallOk`). Each operand of a
call (`MOp`) is a path (`MPlace`: a root local or module-level variable,
then field, tuple and "some element" steps; `*b` of a box or handle and an
unwrap add none; a slice or view of a place stands for its elements) with
a mode, `MD_READ`, `MD_MUT` or `MD_MOVE`. Two operands conflict when one
path is a prefix of the other and one of them is `mut` or `move`.

- *Resolution* (7.3, `resolve`): each conflict needs a side that is
  copied, chosen in order: a read operand of a plain or counted value
  (copyable), then a `mut` operand of one, the later of two. An operand
  that cannot be copied leaves the conflict to be reported as
  `overlapping-arguments` at the later operand. A copied `mut` operand
  never overlaps a later `mut` operand passed by reference.
- *Moves*: a written `move e` ends its place (`MD_MOVE`); an argument
  for a `move` parameter written without `move` of a plain or counted
  value is a read operand that is copied (`plaincopy`). An operand after
  a move of the same binding is `use-after-move`, left to kir.c
  (`own_conflict`); a `move` operand after an operand that overlaps it is
  `overlapping-arguments` (`move_conflict`).
- *Literals, blocks, arms, loops* (7.4, 7.5): the places a function
  literal or a block given to a call names, and those an arm or loop body
  names, are operands of the call or statement that are never copied
  (regions: `region_push`/`region_pop`), so the operand they conflict
  with is copied, or the conflict is reported at the capture (at the
  decorator for a decorated body).
- *Nested calls and assignments* (the stack K, `check_nested`): a nested
  call's `mut` and `move` operands, and an assignment's right side, never
  overlap an operand fixed before them by an enclosing call. Assignments
  evaluate the right side first, then fix the left place (6.2).
- *Statement operands* (7.4, `bind_open`, `bind_close`): the operand of
  `match`, `if let` and `for` is an operand of the arms or body; when it
  conflicts with them and holds a plain or counted value, or is a
  module-level variable, it is copied when the statement begins
  (`MC_SNAP`), and a `mut` one is copied back when the statement ends
  (`MC_SNAP_BACK`).

Generic bodies report once, on the definition (`report` when there are no
type arguments); instances only decide copies. The decisions are kept as
flags on nodes (`memcheck_flags`): `MC_COPY` (a copied argument or
receiver), `MC_GLOBAL` (a module-level `var` given to a read or `mut`
parameter), `MC_SNAP`, `MC_SNAP_BACK` and `MC_KEEP` (a counted move-copy
that an earlier by-reference operand overlaps, so not a last-use move).

**Lowering the decisions (lower.c).** `mem_arg` copies a read operand
when it is fixed (a counted one into a retained temporary) and a `mut`
operand into a temporary passed by reference, its place located with the
index values fixed in temporaries (`reloc_mode` 1) and located again with
them after the call (`reloc_mode` 2), where `mem_call_done` copies it back
in argument order; a `mut` receiver is copied the same way. Module-level
variables are copied when the call is made, after every argument is
evaluated (`mem_call_made`). `snapshot` makes the `MC_SNAP` copy at the
start of the statement; for `MC_SNAP_BACK` it pushes a cleanup entry
(`DeferEntry.back`, with the place computed then) that assigns the copy
back, so it runs on every exit, by the cleanup ladders, like a drop.

By-reference parameters stay `TY_BORROW` and `KR_REF` internally: a
`mut` argument is a `KR_REF KRF_MUT` to the place or to its copy, a
receiver a `&T`. They are not source types. Read parameters are still
passed as shallow copies (`KRF_BORROW` for owned values, `KRF_ARG` for
plain ones), not by reference; by 7.3 nothing can change the operand
during the call, so the values seen are the spec's.

**Bodies with checker errors.** When the checker reports errors, main.c
still runs memcheck and lowering on the bodies that have none
(`lower_clean_bodies`: non-generic functions with no error diagnostic in
their span and no `TY_ERROR` node), quietly into a discarded KirProgram,
so `overlapping-arguments`, `use-after-move` and the other lowering
errors are reported alongside the type errors. A body that reaches
something not implemented contributes nothing, and a diagnostic that
repeats an existing error (file, line and slug) is dropped. With the
build cache, `incr_kir_quiet` lowers those bodies instead.

**Lending to tasks** (11.2). A `spawn` in a `scope` may give the task
places of the enclosing function by reference. memcheck keeps a frame per
`scope` (`LFrame`: the handle, the span, the lent operands); after a
spawned call's resolution, `lend_register` records its by-reference
operands (not moved, not copied, not copyable read operands, not rooted
inside the scope), a `fn` operand as `mut`; a `mut` lend inside a loop
within the scope is an error. Every later use of a place in the scope is
checked against them (`lent_check`, from `occur`): any use of a place
lent `mut`, and a write or move of one lent for reading, is
`overlapping-arguments`. Lowering decides what goes by reference
(`spawn_can_lend`: a frame scope's handle, not moved and not a literal's)
and what by value (`spawn_by_value`); a local declared inside the scope
is `task-lend-inside-scope`, a place that outlives no scope the task
belongs to (a module `var` given to `mut`, a place in a scope that cannot
lend) `task-lend-escapes` (`spawn_check_arg`, `spawn_lend_error`). cgen's
task thunk drops the copies it owns (`emit_spawn`).

### 5.9 Counted values: `str` and `shared T`

`ref T`, `ref dyn I`, `ref fn`, `new`, `Weak`, `SharedWeak`, `freeze`,
per-task heaps, the cycle collector and the access marks of 7.6 are
removed (REDESIGN-STATUS K1).

**`shared T` (7.7).** `TY_SHARED`: a pointer to an object with a 32-byte
header holding an atomic count, made by `bhop_share_new` and destroyed by
its last release. A copy retains, a drop releases. A `shared fn` literal's
environment is such an object. `unshare(s)` moves the value out of the
last handle (`bhop_unshare_last`), or clones it and releases
(`bhop_unshare_free`). A stopped task's reclamation releases no handle
its frames hold (`bhop_ref_reap` does nothing): the objects leak, and no
`drop` of them runs (spec 9.10 step 4).
`BHOP_REPORT_LEAKS=1` prints the counted objects alive at exit.

**Strings.** `str` is `{ ptr, len, buf }` (section 3.4). `buf` is null
for a literal; a string made at run time (`bhop_str_from_bytes`,
`StringBuilder.finish`, `fmt.str`) owns a `bhop_strbuf` with an atomic
count and an optional separately owned byte allocation. Copied strings keep
bytes inline after the owner; adopted lists retain their original allocation.
The last release frees that separate allocation, if present, then the owner.
Both forms use the same retain/release and slicing operations, so `s[i..j]` shares (`KB_STR_PART`, `bhop_str_part`, which
panics with `not-char-boundary` after the range checks; `..=` tests
`j + 1`). `s[i]` is a `u8`, and `s.bytes()` is `KB_STR_BYTES`, a `[]u8`
that borrows the `str`. An `Error` holding a `str` releases it
(`bhop_error_drop`). The methods of `str` and `[]u8` are BunnyHopper in
`lib/std/prelude/str.bhop`, declared on the std aliases `Str` and `Bytes`,
which only std may give methods; `builtin_owner` maps the built-in types
to those aliases for method lookup and `str.from_utf8`. The methods of
`cstr` (`len`, `to_str`) are `unsafe fn`s on `CStr` in
`lib/std/prelude/cstring.bhop`, which reads the bytes through the pointer
and validates them with `raw_slice` and `str.from_utf8`; `cstr.from_ptr`
is a built-in (`BI_CSTR_FROM_PTR`, which `resolve_path` gives for that
name on `cstr`), a cast of the pointer. `CString` there holds a
`builtin.Buf[u8]` of the bytes and a NUL: the runtime allocates buffers
with `malloc`, so `into_raw` gives C the buffer and leaves the null
buffer behind for `drop`. Searching is
linear: Knuth-Morris-Pratt for separators of more than 16 bytes, direct
comparison for shorter ones. `to_lower` and `to_upper` call
`builtin.case_map`, the runtime's binary search over the tables that
`runtime/gen_case.py` generates from Python's Unicode database (17.0)
into `runtime/bhop_case.h`: disjoint runs of characters sharing one
offset, and the multi-character mappings. A slice receiver is passed as the slice
(section 5.7), so `"a,b".bytes().trim()` borrows the literal. A std
function may take a built-in type's name (`fmt.str`); within std/fmt the
type is `builtin.str`. A type path names the built-in `clone`, `eq` and
`cmp` of a type (`Square.clone(r)`, `P_PRED_METHOD`), and the predeclared
`Utf8Error` and `AllocError` derive `Eq` and `Format` like other types.

**`once let` (4.6).** The checker checks the type (`once-let-type`:
sendable and not owned; `second-class-storage`) and the initializer as a
body of its own (`check_once_let`), whose `decl_bad` notes an impure
initializer: pure code reading such a variable is `impure-operation`,
and an initializer reading another `once let` checks that one first,
each once. Lowering makes the initializer a function returning the value,
and puts a `KS_ONCE` before each read of the global; cgen emits it as a
call of `kgo_D`, whose fast path is one acquire load and whose slow path
is `bhop_once_begin`/`bhop_once_end`, which panics `once-cycle` on a read
by the task computing it or one nested in a scope its initializer entered
(section 7.9). When the value's type holds `shared`
references, the slow path also calls `bhop_once_reach` with the value and
its shared-trace glue (`ksh_N`, which visits only `shared` references,
also in the values a `Channel` or `Mutex` holds, through
`bhop_chan_shtrace` and `bhop_mutex_shtrace`): the leak report (test
contract 2.5) leaves out the frozen groups those values reach.
`bhop_type.shtrace` is the same glue for an object type.
`bhop_once_reach` also makes the frozen groups the value reaches, other
than through what a Channel or Mutex holds (`bhop_visitor.fixed`),
immortal (`bhop_group.immortal`): they are never destroyed, so retaining
and releasing them skips the atomic count. Static schemas such as
`encoding.Record`s, retained once per record decoded, then cost a load
and a branch.

### 5.10 Closure environments and blocks

A `fn` closure's environment is a tuple in the frame that makes the
literal, and the closure value points to it; every capture refers to the
captured place. A `fn` type is parameter-only (3.6, 3.7), so the
environment never outlives its frame. A `shared fn` literal copies its
environment into a counted object; one with no captures is a static
value (`KR_FN_VALUE` with one operand). A named function given where no
type is expected is a `shared fn` (check_stmt.c `named_fn_value`).

**Blocks** (5.15). A block type (`TYF_BLOCK`, types.c `type_block`) is a
`fn` returning `bool` (false: stopped), printed `do(...)`, and must be the
last parameter (`block-parameter-not-last`). A block argument's
parameter is a name with an optional mode, `x`, `mut x` or `move x`
(syntax_check.c; a type is `invalid-function-literal-parameter`), and
`check_block_body` requires the mode the block type gives the parameter
in its position, `mut` also for a read parameter whose type grants
mutable access (`type_grants_mut`), else `block-parameter-mode`; with
another number of parameters (`type-mismatch` at `do`) the pairs by
position are still checked, and a `for` loop's names are not. A block
argument (check_expr.c `check_call_to`, check_stmt.c `check_block_body`)
is a closure whose environment starts with an exit code: 0 running,
`BLK_BREAK`, `BLK_RETURN` (through the environment's reference to the
caller's result) and `BLK_JUMP` + 2 * loop for labelled jumps out (lower.c
`lower_block_value`, `blk_leave`, `blk_dispatch`). The caller dispatches
on the code after the call; cgen panics `block-stopped` on a call of a
stopped block. A block converted to another type, used in a function
literal, passed to `spawn` or called in a `parallel for` is
`parameter-only-type`.

**Parameter-only types in written types** (3.6). `resolve_type` walks a
written type with `po_walk` (program.c), which reports each misplaced
parameter-only part at its own node, one inside another included
(`?fn([][]u8)` at `fn(...)` and at the inner `[]u8`), following the
written form where it shows the type's parts and reporting what an alias
holds where it is used. The type itself is left to its position (a
field, a local, a result: `po_check`), so the walk returns the type when
it is parameter-only itself and `TY_ERROR` otherwise; a written type
argument is walked where `resolve_targs` resolves it.

**`for` over a declared type** (6.5 rule 3). A `for` over a declared type
or a `dyn I` calls its `each`, `each_mut` or `each_move` with the body as
a block (`NODE_BLOCK_LOOP`, lower.c `lower_for_each`), tuple bindings
included; `break`, `continue` and `return` in the body leave through the
block's exit code. Arrays, slices and ranges are lowered as index loops;
consuming loops over `List` and arrays keep `loop_take` (check_stmt.c
`for_take`, section 4.20). Any other operand is `not-iterable`.

## 6. C emission

`cgen.c` writes one C11 file for the whole program, or with the build
cache one per module (section 9.9). It makes the code
as records of pieces, one record per unit of code generation (`cgen.h`,
section 9.8); without the cache, one record holds the whole program.

- **Types**: primitives map to `<stdint.h>` types (`char` is `uint32_t`,
  `i128` is `__int128`); distinct types and C-style enums are their
  underlying types; every aggregate is a typedef `T<id>`. Arrays are wrapped
  in a struct so they are values. Typedefs are declared, then defined
  members first in an order computed with an explicit stack (a member
  already lower on the stack is pushed again, so that it is defined
  before every type above it), each followed
  by `_Static_assert` against `type_layout`. A type behind a pointer (the
  element of a slice, the target of a borrow) is only declared before its
  user's definition, which is enough for C.
- **Names** are stable hashes of what they name (`cname.c`, section
  9.8), never numbers of the run: aggregates `T<h>`, functions
  `kf_<h>`, module-level variables `kg_<h>`, glue, tables and
  formatters after their types; a C function is called through its
  wrapper `bhopc_c<h>` (section 2.1), and locals are `_<n>`. A
  comment gives the BunnyHopper name. A function's C name ends in its
  BunnyHopper name (`kf_<h>_work`), and its symbol is the BunnyHopper one
  (section 6.1).
- **Checks** are explicit code, never undefined behavior: `+ - *` use
  `__builtin_*_overflow`; wrapping operators and bit operations compute in
  an unsigned type at least as wide as `unsigned int`; division and
  remainder test zero and `MIN / -1`; shifts test the amount; float to
  integer tests NaN, truncates, and compares against exact powers of two;
  narrowing integer conversions compare against the target's bounds;
  integer to `char` excludes surrogates. Each failing check calls
  `bhop_panic(kind, message, file, line, col)`. No pointer to a misaligned
  place is ever formed (section 5.2, `@packed`); fields of packed structs
  are read and written by name, which C compiles as unaligned accesses.
- **`#line`** directives map the C back to `.bhop` lines (section 6.1).
- **Vectors, matrices, complex numbers** are structs holding an array
  `a` (a matrix an array of column structs), so element access is `.a[i]`.
  Operators become loops over the lanes (`bhop_i`, and `bhop_j` over a
  matrix's columns), in helper functions (`kl_<n>`, below), each lane computed and checked as the scalar operator
  is, so an overflow traps at the first failing lane with the operator's
  location; a scalar operand is broadcast. A comparison whose result is
  a mask compares lane by lane; `==`/`!=` with a `bool` result, of
  vectors, matrices and complex numbers, is whether every element is equal (`-0.0 == 0.0`, NaN
  unequal). `m * m` and `m * v` compute each element as the sum over k of
  `a[k][i] * b[j][k]`, accumulated from k = 0 with every product and sum
  rounded to the element type (`bhop_rnd_f32` and friends) into a temporary,
  so the destination may alias an operand. Complex `*` and `/` use the
  formulas of 3.3 (Smith's algorithm for `/`), with every step rounded to
  the part type. Lanes of `f16`/`bf16` go through `double` as scalars do.
  `kprint` prints vectors and matrices as `[a, b]` (a matrix as its
  columns) and complex numbers with `bhop_kbuf_complex` (`1.0+2.0i`,
  `1.0-0.0i`).
- **`main`**: the runtime defines the C `main`; the generated code defines
  `int32_t bhop_main(void)`, which calls the BunnyHopper `main` and returns its
  `i32` result, or 0 (contract 2). For a `main` returning an error union,
  it calls `bhop_main_error` with the error converted to `Error` when there
  is one (9.11).
  When main's error type has a formatter (section 5.5), it calls
  `bhop_main_error_fmt(&r.error, kfmt_<id>, r.trace)` instead.
- **Optionals and error unions** are structs `{ bool has; T value; }` and
  `{ bool err; uint32_t trace; union { T value; E error; }; }`; `Error` is
  `bhop_error`. `KR_TO_ERROR` calls
  `bhop_error_new(&copy, sizeof copy, align, kfmt_<id>, drop, free, tid)`,
  which copies the value to the heap; `kprint` of an `Error` uses
  `bhop_kbuf_arg`, and `trace` is
  `place.trace = bhop_trace_push(file, line, col, from.trace or 0)`.
- **Interface values** (section 5.5) are `bhop_dyn` (`{ void *data; const
  bhop_slot *vt; }`), and a `Formatter` is `bhop_fmt`. Table `<id>` is
  `static const bhop_slot kv_<id>[]`, declared before every function and
  defined after them: a `KSL_TABLE` slot is `{ .vt = kv_<id> }`, a method
  slot the thunk `kd_<slot>(void *self, params...)`, which calls the
  method's instance with `*(T *)self` (or `(T *)self` when it takes its
  receiver by pointer), and a `Format` slot the formatter. Formatter
  `<id>` is `static void kfmt_<id>(void *self, bhop_fmt *f)`: the `format`
  instance, the runtime's `bhop_fmt_<leaf>` for leaves, or `[a, b]` and
  `(a, b)` around the element formatters. A call through a table casts
  the slot's `fn` to `R (*)(void *, args...)` and passes `data` first. A
  `KR_DYN_SLICE` copies the elements into `__builtin_alloca` memory. A
  `KS_RUNTIME` call passes a slice operand as its pointer and length.

- **Constants**: scalars are C constant expressions; a `CV_AGGREGATE`
  (array, tuple, struct, enum variant, or the zero value when it has no
  members) is a plain brace list in a module-level variable's static
  initializer. Inside a body, aggregates, strings and `f16`/`bf16`
  constants are hoisted (`hoisted_const`): each such operand becomes a
  `static const T bhop_c<operand>` at the top of the function, and uses
  name it (gcc's register allocation was quadratic in the compound
  literals passed as arguments in one function).

Supported now: every KIR statement, terminator and rvalue that lowering
produces for the subset of milestones 2 to 4, except comparisons of
composite values (lowering makes those compare glue) and the types
listed in section 11; anything else is reported as not implemented (exit
2). The whole milestone 2, 3 and 4 suites pass, with and without
`--sanitize`, with gcc and clang, and the arithmetic oracle agrees on every
case.

- **Compile cost of the output** (docs/compile-cost-study.md, the
  cost rules). The C compilers' cost grows faster than
  linearly in the size of one function in several places, so the output
  avoids each:
  - Lane-wise operators, `all`, `any` and `blend` (`lane_stmt`) are calls
    of static helper functions `kl_<n>(T *dest, const A *operands...,
    file, line, col)`, deduplicated by their text, so a function holds
    no lane loops of its own (gcc's loop analysis is quadratic in the
    loops of one function). The helper panics with the location it is
    passed.
  - A drop is `if (flag) flag = 0, kdrop(&place);`, with no block.
  - A function with more than `LONG_FUNCTION` (4000) KIR statements and
    blocks is too long to optimize: every one of its variables has its
    address taken (`(void)&_n;`), which keeps them out of gcc's register
    liveness (variables times blocks even at `-O0`), and it is marked
    `BHOP_UNOPT`, which is `__attribute__((optimize("O0")))` under gcc.
    The driver asks the C compiler once, with a run of its preprocessor
    (`cc_unopt_one`), whether it is gcc; any other compiler gets the
    whole file at `-O0` (clang's `optnone` still runs the greedy
    register allocator). With gcc the rest of the file stays at `-O1`:
    a file at `-O0` takes about twice the time and memory of one at
    `-O1`, so a whole file switching when one function crosses the
    bound would double its cost in one step. Its owners live in its
    frame record (section 7.6), one variable, with no cleanup: inlined
    cleanups, with the test of every flag and the copy of the values,
    which pay off only in optimized code, would make the C quadratic
    (gcc's alias walk and scalar replacement over the owners), and every
    owner a variable of its own costs gcc's stack slot assignment
    (`expand vars`, variables times variables), which a record of the
    owners' addresses kept, since each owner stayed a variable. A body
    of more than `FRAME_INLINE_MAX` (32) owners in an optimized function
    gets a record too: an inlined cleanup keeps every owner live to
    every exit, and gcc's variable tracking (`-g`) is variables times
    blocks, so deep nests of owners grew about 3 times per doubling.
  - No statement opens a block in a long function's body but lane loops
    and a few rare forms: gcc walks a function's labels at the end of
    every block. A `select` passes its operations as a compound literal
    (`(bhop_op *[]){ ... }`), and taking an operation's result
    (`bhop_task_op_result`, which switches on the operation's outcome)
    is a call of a static helper `ko_<hash>`, made once per distinct
    text as lane helpers are.
  - The driver passes `-fno-stack-protector` and turns off gcc's access
    warnings (section 8), whose analyses are quadratic in a function.
  - **Frame size.** gcc gives each variable declared in a function's
    outermost block a stack slot of its own, and shares slots only
    between variables of disjoint C blocks (clang shares by liveness
    either way). With every variable at the top, a frame was the sum of
    all temporaries, and a `match` cost the stack of all its arms on every
    call: mini's `Interp.eval` took 5.5 KB with gcc, against 0.7 KB with
    clang. Below `LONG_FUNCTION`, `plan_scopes` declares a variable in a
    C block around the blocks of KIR that name it (its extent, in the
    order written) when that keeps its value. That holds when the value is
    live on entry to no block of the extent that a path from outside the
    extent enters, and not on entry to the first block, whose label stays
    outside the brace. The blocks are written in reverse postorder from
    the entry, so the blocks of an arm are together; unreachable blocks
    are left out. A value that may point (a second-class type) can point
    into any local whose address a statement mentioning it takes, or
    whose place it borrows. Such a target is declared over the extents of
    all the values that may point in that group of statements, and stays
    at the top when one of them fails the test. An owner moves with its
    flag. An owner's frame cell (section 7.6) holds a cleanup, and clang
    rejects a jump into the scope of one, so a cell goes only in a C
    block entered at its first label. A cell's extent also covers every
    block where its flag may be set, named there or not: a panic there
    unwinds through the cleanup, which must be in scope. A return writes the flag clears of
    the cells in scope there. Scalars and values under 16 bytes stay at
    the top, in registers. A body that makes raw pointers, calls C or
    starts tasks keeps every variable at the top: the test cannot follow
    what a raw pointer points into. The stack check's estimate counts the
    deepest nest of blocks, not their sum. The planning costs the text
    plus, per value, the blocks of its extent where it is live, and gcc
    walks the labels at the end of each C block; LONG_FUNCTION bounds
    both, as it bounds the C compilers' own costs above. `Interp.eval`
    took 1.3 KB with gcc and 0.66 KB with clang, 280 bytes of that the
    copies of its three by-value parameters, before large arguments went
    by pointer (below).
  - **Large arguments.** A borrowed parameter of at least 17 bytes
    (`BYPTR_MIN`: C passes a larger struct in memory, copied by the
    caller) that is not passed by reference already (`by_ref`, section
    5.4) is a `const T *bhop_pN` in C (`param_byptr`, `SIG_BYPTR`), while
    its KIR local still holds the value: the body says `#define _N
    (*bhop_pN)`, or, when it writes, moves or owns the parameter, copies
    it into `_N` first (`byptr_copied`). The choice depends on the
    declaration and the type's layout only, so callers in other units
    agree (section 9.8; a layout is in the deep interface). A direct call
    passes `BHOP_ARG(place)`, the address of the argument's stable copy
    (section 5.2), which keeps spec 7.3's meaning: a plain argument is
    the value read at the call. When that copy cannot differ from its
    place during the call, the call passes the place itself and the copy
    is not written (`plan_forwards`): the temporary is assigned once by a
    plain copy of a local, a field path in one, or a path through a
    shared reference (`&T`, whose target nothing writes while it lives),
    and read once, by the call, in the same block; no statement between
    writes, moves, lends or ends the local, and the body never lends it
    mutably, captures, slices or views it, so the callee cannot reach it
    to write it. The callee keeps no pointer to an argument past the call
    (a result points at a parameter only when it is passed by reference),
    so `BHOP_ARG` hides the address from the scans of taken addresses
    (`plan_scopes`, frame cells), which would otherwise keep the copies
    at the top of the frame. An element of a read-only slice, `s[i]`, is
    forwarded too (spec 7.3, 7.9; `fwd_source`): of a slice parameter, or
    of a slice temporary made once from a local (`slice_of`, a `KR_SLICE`
    or the `KB_SLICE` of a List) that the body never lends mutably
    (`mutlent`), when no statement between the copy and the call touches
    the slice, the index or that local, or copies an owned part of the
    local (a `mut` operand's copy-in, `fwd_copies_owned`). `dyn` tables keep passing by value: their
    adapters (`kd_`) and an `@export` entry point pass the address of
    their own copy, and `extern`/C functions keep the C ABI. `Interp.eval`
    now takes 960 bytes with gcc.
  - **Function values.** A call through a `fn` value passes every
    borrowed parameter by pointer, whatever its size or the value's
    clauses (`fnv_mode`), so that values of function types whose clauses
    differ, which a fit converts between (spec 7.5), share one
    convention and need no adapter: the caller lends its place
    (`KR_REF` `KRF_LEND`, as for `by_ref`) for a parameter a
    `@borrows` item of the value's type names, or that holds an
    `Atomic` (`lower_fn_type_by_ref`), since the result may point into
    it, and passes `BHOP_ARG` of its stable copy for the others
    (`SIG_BYPTR`). A literal's body takes the former as `by_ref` locals
    and the latter as `const T *bhop_pN`, like a large argument
    (`body_byptr`, from the closure instance's `fty`, which the KIR
    cache keeps); a named function's trampoline (`kt_`) passes on the
    former and reads the latter for a function that takes it by value;
    a spawn's thunk passes the address of its copy. `move` and `void`
    parameters go by value, `mut` ones by pointer.
  - **Large results.** A BunnyHopper function whose result is at least 17
    bytes (`ret_byptr`; `BYPTR_MIN`, decided like a large argument from
    the declaration and the layout) is `void f(R *bhop_out, P...)` in C:
    the out pointer comes first, before the parameters (a method's
    `self` among them), and the body says `#define _0 (*bhop_out)` and
    returns with `return;`. C returns such a struct in memory anyway,
    through a hidden pointer, but the callee built `_0` a field at a time
    in its own frame and `return _0` copied it in 8- or 16-byte chunks,
    so the caller's first read of `.value`, which straddles two of them,
    stalled store forwarding on every call; now the fields are written
    where the caller reads them. A direct call passes `BHOP_ARG(dest)`
    (the callee keeps no pointer to it past the call) when the
    destination is a whole local, not a parameter the caller reaches
    (passed by pointer, or a closure's environment), that no operand of
    the call reads, also through a forwarded copy, and to which no
    reference the call may use reaches: no statement taking its address
    (a reference, slice, view or `dyn` of it) reaches the call on a path
    that does not end its storage. A reference first taken after the call
    in reverse postorder cannot reach it unless the call's block lies in
    the span of a retreating edge (`plan_take_order`, linear in the body);
    else a search back over at most 64 blocks decides (`ref_reaches`).
    Without the first test, a function of thousands of straight-line
    blocks gave every call a temporary, and gcc's time on it grew faster
    than linearly. Otherwise it passes a temporary, `{ R bhop_o; f(&bhop_o,
    ...); dest = bhop_o; }`. A caller's own `_0` passed on is its own
    `bhop_out`. When `_0` needs a frame cleanup (section 7.6), the cell
    points at `(*bhop_out)` (`bhop_r0` still tracks it), and a frame record
    holds `bhop_out` itself, freed by the record's cleanup when `bhop_r0`
    is set; the caller's flag for its destination is set only after the
    call returns, so a stop frees the value once. `dyn` tables decide it
    per slot from the result type alone (`ret_big`): the call through the
    table passes the out pointer first and the thunk (`kd_`) passes it on
    to the method, or stores the method's result there. Function values
    (`kt_`), closures, a spawn's thunk, `@export` entry points and
    `bhop_main` keep results by value: an adapter declares a result,
    calls `f(&r, ...)` and returns it. An intrinsic's `return _0;`
    becomes `return;`. In `json_bench records typed decode`, the
    store-forwarding stalls fell from 124 to 55 million and the time from
    2.97 to 2.85 ms an operation.
  - The program file starts with `#pragma GCC optimize
    ("no-thread-jumps")` for gcc (clang ignores it): jump threading
    copies blocks along the paths through the drop flags, so n nested
    scopes that each own a value moved on one branch cost about n^2 in
    gcc's out-of-SSA pass below `LONG_FUNCTION`.
  Bound: emission is linear in the KIR; with these, gcc and clang
  compile the scaling tests in time and memory linear in their size.
- **Size of the output.** Every KIR operation becomes its own C statement
  with its own temporary, so a very long expression (a chain of 100,000
  `+`) is one huge C function, which bhopc emits in a fraction of a second
  but which `cc -O1` may take minutes to compile. Real programs do not
  look like this; if the self-hosted compiler's build suffers, the fix is
  to emit operands that are plain locals without the intermediate copy
  into a temporary.

### 6.1 Symbols, lines and `--opt=debug`

What test-contract 1 ("Debugging and profiling") asks of a build.

- **Symbols.** Each declaration of a function of the program is
  followed by a symbol mark (`emit_sym`, dbgmap.h): DM_MARK, `=`, its C
  identifier, its symbol in quotes, DM_MARK_END. The C names the function
  by its identifier everywhere, and the symbol is given in the assembly,
  not by an asm label: a label is a fixed assembler name, after which gcc
  writes the suffixes of its clones (`.isra.0`, `.part.0`,
  `.constprop.0`, the `.cold` part), and a quoted label then makes
  `"std/json.Decoder.mark".isra.0`, which gas rejects; that broke every
  build at `-O2`. So `dm_convert` takes the marks out of the C into a
  table of identifier to symbol, which the C of every translation unit
  that declares the function carries, and `dm_rewrite_asm` renames each
  token of the assembly that starts with an identifier of the table to
  its symbol, the token's rest (a clone's suffix) kept, quoted when the
  assembler needs it (`"std/json.Decoder.mark.isra.0"`): labels, calls,
  `.type`, `.size`, `.globl`, data and DWARF references alike. Only
  tokens outside strings that start with `k` are looked up in a hash
  table. An x86 immediate operand keeps its leading `$` when the symbol
  is renamed. In `.debug_str` a string that is an identifier of the table,
  the function's `DW_AT_name`, becomes its symbol too, so that a
  debugger's backtrace and a symbolizer or profiler's inlined frames
  name it in BunnyHopper (gcc writes the names of functions to `.debug_str`,
  whose offsets are labels; an inline `DW_FORM_string` keeps the C
  name, since gcc counts DIE offsets itself). The rename is one more
  scan of each line of the assembly in the pass that already reads it
  (memchr for `k` and `"`): tools/bench/json_bench's 67 MB of assembly
  took 12 ms more to rewrite, 264 ms for 251, in a build of 6.6 s of
  CPU. Without the assembly (`DM_PLAIN`, `DM_COMMENTS`) the
  mark is written as an asm label, `BHOP_SYM("main.work")`, or
  `BHOP_SYMQ` for a name with bytes that the assembler takes only quoted
  (`[`, `,`, `#`, `/`): clang quotes the label itself, gcc needs the
  quotes in it. The direct C path serves LTO builds and the fallback for
  compilers without assembly rewriting. GCC disables cloning and cold
  partitioning for quoted declarations on this path. On ELF, GCC LTO
  keeps generated C identifiers through linking so GCC can use them in
  section and clone names. BunnyHopper restores names in GCC's early DWARF
  string section before assembling LTO objects. After linking it
  restores the ELF symbol names with GCC's `nm` and `objcopy`, keeping
  clone suffixes. Cached builds store each translation unit's symbol
  map with its generated text hash so that a later link can reuse it.
  Nothing in the generated C or the runtime calls a function by its symbol. A symbol holds no space
  (`sym_finish` leaves them out: `main.pair[i64,str]`,
  `std/fs.Walk!std/io.IoError#free_void`), so tools that split on
  spaces read it whole. `fn_sym_into` and `inst_sym_into` spell a symbol: the
  module (`cn_module_sym`: the import path, the root's `root_sym`, which
  main.c takes from the target's stem or directory and marks `#root`
  when an import path could spell it, `std/builtin` for predeclared
  declarations, punctuation `%XX`-escaped), the owner type with its
  arguments, the name, the function's own type arguments
  (`cn_type_sym`, BunnyHopper's spelling with modules); a literal
  `<fn>.fn#<n>`, a derived codec `<module>.#decode[T]`, compare and
  default instances `<type>#<op>`, `<decl>.<field>#default`. A
  spelling that could stand for two instances (a constant expression,
  a type cut short) takes `#<hash of the instance>`; a name over 256
  bytes is its first 240, `#` and a hash of the whole. Helpers take
  their function's symbol and a role (`.cleanup#<local>`, `.cleanup`
  for a record's), shared ones what they do and a hash
  (`vec[f32x4].add#<h>`, `<type>#drop`, `<type>#format`); the hash keeps
  every symbol unique, since a program's instances have distinct
  identities. Static functions of the program are `used`, so that one
  inlined at every call keeps its code and its symbol; not a kernel
  function's (`kernel_inst`), which has a copy per chain of closure
  arguments, each inlining the chain below it: keeping them all cost
  gcc four times the build of tests/scale kernel_closures. With the
  cache, functions are `hidden` (`BHOP_DECL`), so that a call of a quoted
  symbol is direct: gas rejects `"name"@PLT`.
- **C names.** A function's C name is `kf_<h>_<name>`: the hash for
  uniqueness and stability, then up to 40 bytes of the BunnyHopper name
  (`cn_ident_part`), which is what a debugger shows when the rename does
  not reach a name (an inline `DW_FORM_string`, the direct path).
  Helpers likewise (`kl_<h>_add`, `kn_<h>_next`); glue keeps `kdrop_<h>`,
  which frame_addressed recognizes.
- **Lines.** A `#line` names the next C line, and the lines after it
  count up from there. So the function's entry `#line` (`body_place`:
  the declaration's line, or the literal's) comes before its signature,
  with the brace on the signature's line; the variables and the stack
  check take the first statement's line, so that a debugger stopping at
  the function past its prologue stops at the first statement; and
  `put_pinned` joins the C lines after a `#line` into one physical line
  up to the next directive (a statement written as several C lines, a
  label, a scope's closing brace, where its cleanups run, all stay at
  that line), naming the line again (`#line N`, without the file) after
  any other directive. Joining rather than a `#line` per C line, since
  each `#line` is a line map to gcc: one per line cost a quarter more
  memory on kernel_closures. Code generated for a declaration (`<derived>` files: derived
  methods, codecs) is at the line of its type's declaration
  (`g->anchor_*`). Code between functions (glue, tables, helpers) is
  set to `#line 1 "<generated>"` (cg_write_tu), not left at the last line
  of the function before it.
- **Columns** (dbgmap.h, dbgmap.c). gcc and clang write the columns of
  the C, which are not `.bhop` ones, and take no column from a directive.
  So the driver rewrites the compiler's assembly. `emit_line` writes
  `#col N` after the `#line` (the span's column, 0 for code anchored to
  a declaration), which `put_pinned` turns into a mark in the text
  (`DM_MARK` N `DM_MARK_END`) and which joins C lines with `DM_JOIN`,
  not a space; the records hold that text. When the C file is written
  (`dm_convert`, main.c `compile_marked`), each `#line N` names an ID in
  place of N: 2^24 plus the number of the C line it names, so that
  every C line after the first `#line` has an ID of its own, and the
  joined lines are C lines again, since an ID keeps their `.bhop` line
  (which keeps C columns short; no `#line` is added, so gcc makes no
  more line maps).
  The map records each ID's `.bhop` line and, per C column where a mark
  was, the `.bhop` column from there on. IDs are above any line of a
  real file and make the compiler write the line attributes in 4-byte
  forms, which a `.bhop` line then fits. The C is compiled with `-S`
  (gcc with `-dA`, which comments the attributes of `.debug_info` and
  `.debug_abbrev`; clang comments them always), and `dm_rewrite_asm`
  rewrites the assembly in one pass: each `.loc` with an ID gets its
  line and the column of its C column; `DW_AT_decl_line` and
  `DW_AT_call_line` their line, `DW_AT_decl_column` and
  `DW_AT_call_column` the column at that line's C column (0 when it does
  not fit the attribute's form); gcc's `DW_FORM_implicit_const` values
  in `.debug_abbrev` likewise, a column one the DIEs of the abbreviation
  agree on (gcc writes `.debug_info` first), else 0; clang's `.file`
  MD5s are dropped, which the assembler takes for all files or none.
  `$CC -c` assembles the result. Lookups are an index by ID and a binary
  search of the line's columns; the pass streams, and the map costs 8
  bytes a C line and 8 a mark. A call's statement has the call
  expression's span, so its call instruction, and an inlined call's
  `DW_AT_call_column`, give where the call expression starts.
  **Fallback.** An ID the map does not know, a line attribute in a
  LEB128 form, an implicit line value with no map, section directives
  the pass does not follow (`.previous`, `.subsection`; it follows
  `.section` and `.pushsection` and `.popsection`, with which the stack
  checks place their slow paths, section 7.2), IDs past
  the C compiler's largest line, or a failing assembly: the translation
  unit is then compiled through its assembly again from `DM_NAMES` C,
  `.bhop` lines and no columns (`-gno-column-info`), which the contract
  allows, and the pass renames its symbols only, which cannot fail
  (`compile_asm` with `lines` clear). A compiler other than gcc or clang
  (a preprocessor probe, `cc_kind`, once a run), or a failing `-S`: the
  unit is compiled directly from `DM_PLAIN` C, symbols as asm labels,
  which assembles at any optimization level of gcc that makes no clones
  (`-O1` and below) and with clang at any. So at `--opt=2` and `--opt=3`
  this last fallback fails with gcc where a clone is made; it is reached
  only after the assembly path failed twice, which is a bug of its own. A line is never wrong: the
  pass either maps every ID or its output is not used. `--emit-c` writes `DM_COMMENTS`: the
  `DM_PLAIN` C with each mark as a comment, `/* main.bhop:10:17-10:31 */`
  (with the span's end, which `#col` carries with `--emit-c` only,
  `Compiler.emit_spans`).
- **Cost.** Debug information is kept in every build by choice: it is
  what lets a debugger, profiler or crash report speak BunnyHopper. Measured
  on scratch builds (2026-10-31, CPU time, gcc): against `-g0`, the full
  information costs 41-49% more on tools/bench/json_bench and a 4000
  function kernel_closures, 21% on samples/lisp, at `--opt=1` and
  `--opt=2` alike; 4-6 points of that are the `.bhop` columns (`-dA`
  and the line rewrite), the rest gcc's DWARF and assembling it. The
  executable is 3-4 times larger. `-g1` (no variables) would save most
  of it and is not used.
- **Frame pointers.** Generated code and the runtime are compiled with
  `-fno-omit-frame-pointer -mno-omit-leaf-frame-pointer` in every build,
  the archive too (Makefile `RTFLAGS`). `bhop_stack_call` keeps the chain
  across the switch to the main task's stack: it saves the caller's
  frame pointer and makes its own frame on the old stack before it
  moves the stack pointer, so the first frame on the new stack links
  back to it.
- **`--opt=debug`** compiles at `-O0` and names variables: the function's
  whole text is written as usual, with `_<n>`, then `debug_names`
  renames each `_<n>` of a named local, and `bhop_p<n>` of a parameter
  passed by pointer that the body only reads (its pointer is the
  variable then), to the BunnyHopper name. A clash with any identifier of
  the function's text, a C keyword or type, the runtime's `kee`/`_`
  spellings or an earlier local of the same C scope takes `_2`, `_3`,
  ...; bindings and parameters are named before the compiler's own
  named locals (a contract's `result`). `#pragma push_macro` and
  `#undef` around the function set aside a header's macro of the same
  name. Owners stay variables: frame cells always (no frame record,
  whose fields are not variables), each pointing at its owner.
- **Scopes for the debugger.** A debugger looks a name up in the
  innermost DWARF lexical block around the pc, so a binding whose name
  another local of the function shares (shadowing, the same name in two
  arms) is declared in a C block of its own (`debug_scopes`), and both
  keep the BunnyHopper name. The block spans the binding's uses in the text,
  to the `/*bhop_dead N*/` that `KS_STORAGE_DEAD` leaves at its scope's
  end, snapped out to statement boundaries, where the text is at brace
  depth 0; blocks that overlap are widened to nest. An owner's cell goes
  in its block, and since C has no jump into the scope of a `cleanup`
  variable, an owner's block takes no `goto` from outside. A binding
  whose block would hold a use of another local of its name (not one in
  a block nested in it), as when the block layout interleaves two
  scopes, or whose owner block a goto would enter, stays at function
  scope and is named apart. `plan_scopes` (the C compiler's scopes) is
  off with `--opt=debug`. The default build is unchanged by all of
  this: no variable, block or comment is added or renamed. The option
  is in every cache key (`env_key`, `code_env`).

### 6.2 Reachable code

A build writes C only for the code the program can reach, not for every
function of every module it imports (test-contract 7.3 rule 4 allows
this): a program that calls one function of std/json does not compile
the rest of it, and the C compiler, not bhopc, is what a build's time
goes to. Every body is still checked and lowered, since diagnostics do
not depend on reachability.

**Roots.** Code runs without a call in the program in two ways: the
runtime calls `bhop_main`, and C may call an `@export` function's entry.
These two make their record a root (`CgRecord.root`). Everything else is
reached through a name that reached code writes, so it needs no root of
its own:

- a function value names its trampoline `kt_`, which calls the function;
  a closure is named by the code that makes it, a spawned task's entry
  by its spawn thunk, a kernel function by the `parallel for` that
  calls it;
- a conversion to `dyn` names its table `kv_`, which names each method
  (through its thunk `kd_`), and so the methods called only through a
  table are reached;
- a type's glue (drop, clone, trace, free, formatting, hashing,
  comparison) and its `kti_` are named by the code that needs them: a
  value's implied drop names its drop glue, which calls the type's
  `drop` method, and a `{}` placeholder names the formatter, which calls
  `format`;
- a module-level variable is defined when code names it; a `once let`
  accessor calls its initializer, which is what reaches it;
- a C function is called through its wrapper `bhopc_c<h>`, which the
  calling record's facts name (section 2.1).

bhopc has no test or contract entry points of its own, and the runtime
calls nothing of the program by name besides `bhop_main`; what it calls
through a pointer (a task's entry, a table's slot, `kti_` glue) is
written by reached code that stores the pointer.

**Without the cache** (`cgen_program`) one record holds the program, and
reachability is exact at the level of pieces: cgen starts from
`bhop_main` and the `@export` bodies, and every piece is made when code
being made names it (`add_piece` puts a piece to define on the worklist
`todo`). A module-level variable's value is noted beforehand
(`note_global`) and the variable defined when it is named. The facts of
the record, and the C wrappers they name (`cgen_c_used`), are those of
the reached code. Each piece is made once, so the pass is linear in the
code it writes.

**With the cache** reachability works on code units and the records of
section 9.8, over the whole program including modules left unchecked;
section 9.14 says how.

## 7. Runtime

`runtime/` at the repository root (bootstrap plan 2.6). The
[runtime guide](../runtime/README.md) introduces its components, and
[bhop_rt.h](../runtime/bhop_rt.h) declares the compiler-facing C interface.
This section gives the implementation decisions.

- **Process entry.** `bhop_rt.c` defines the C `main`, which calls the
  generated `bhop_main` and exits with its result through `bhop_exit`
  (flushing standard output and standard error). Moving the entry into the
  runtime leaves room for what later milestones set up before `main`
  (the task scheduler, the stack-overflow handler); it keeps `argc` and
  `argv` for `os.args` (section 7.14).
- **Panics.** `bhop_panic(kind, msg, file, line, col)` flushes standard
  output, writes `panic[<kind>]: <message>` and `  at <file>:<line>:<col>`
  to standard error in one write, and exits with status 101 (contract 2),
  without running anything else (`_Exit`). `bhop_panic_index` and
  `bhop_panic_slice` format the bounds messages. No stack trace yet (it is
  optional in the contract).
- **`kprint`.** Either piecewise (`bhop_kbuf_*`, the compiler splits the
  format string) or whole (`bhop_kprint(fmt, len, args, n)`, the runtime
  reads `{}`, `{{` and `}}`). Each call writes its output with one write,
  after flushing standard output. Integers print in decimal (128-bit
  included), `bool` as `true`/`false`, `char` as UTF-8.
- **Floats** print the shortest decimal that reads back as the same value
  of the type (`f16`, `bf16`, `f32`, `f64`), the nearest such if several
  (ties: even), laid out as Python's `repr`: fixed notation when the
  decimal exponent is in [-4, 16), else `d.ddde±XX`; `inf`, `-inf`, `nan`
  for every NaN, `-0.0`. The digits come from trying 1 to 17 significant
  digits with `%.*e` (which rounds the exact binary value) and reading back
  with `strtod`/`strtof`, also trying the neighbouring decimal when the
  nearest one misses (at powers of two the interval is lopsided). `f16` and
  `bf16` have no `strtof`, so a candidate is compared exactly with the
  rounding interval, whose ends are doubles. Verified against Python's
  `repr` (f64) and an exact integer shortest-decimal search (all four
  types): every `f16` and `bf16` value, 12 million random and boundary
  `f32`/`f64` values.
- **`f16` and `bf16`** are stored as bits in the structs `bhop_f16` and
  `bhop_bf16`, so C arithmetic on them does not compile. Generated code
  converts to `double` (exact), computes, and rounds back once with
  `bhop_f64_to_f16`/`bhop_f64_to_bf16` (correct for `+ - * /` and `sqrt`,
  since double has more than 2p+2 bits). Integers convert to `f16` through
  `double` (exact or overflowing anyway) and to `bf16` with
  `bhop_u64_to_bf16`, `bhop_i128_to_bf16` and so on, which round to odd first
  so that rounding never happens twice.
- **Stack exhaustion** terminates the process (11.1). Standalone,
  unsanitized Darwin ARM64 executables built with Clang and glibc Linux
  executables with a verified probing backend use native guard pages and
  compiler probing for large frames. On Linux the runtime reports a detected
  guard fault on an alternate signal stack, then aborts. Other builds use the
  software frame check and report a fatal `stack-overflow` diagnostic (exit 101).
- **Formatting** (std.md 5). `io.print`, `Formatter.print` and `kprint`
  with specifications or user types format through one routine
  (`bhop_fmt_print`): it reads the format string, parses each
  specification at run time (`bhop_spec_parse`, in `bhop_spec.h`, which the checker
  includes and calls too), and calls each argument's `Format` slot with a `bhop_fmt` whose
  `spec` is the placeholder's, restoring the outer specification
  afterwards, so composite values apply it to every element. A part that
  does not apply to the value's type is ignored, and a specification that
  does not parse prints `{!invalid}`. The leaves pad by characters
  (Unicode scalars), and `?` quotes and escapes `str` and `char` at any
  depth. `io.print` writes the whole result to standard output with one
  `fwrite` (standard output stays buffered, so its order against `kprint`
  holds because `kprint` flushes it first).
- **Errors.** `Error` is `bhop_error`, a `bhop_karg` (a tag and a value of a
  printable primitive type, or a heap copy of any other value with its
  formatter, `BHOP_KA_DYN`), with the id of its trace's last location.
  Compiled code always makes the heap copy (`bhop_error_new`); the
  primitive kinds remain for the runtime's own errors. The copy's block
  starts with a header holding the value's drop glue, its type's
  identity and a reference count; the last `bhop_error_drop` runs the
  glue and frees the block (section 5.6). `bhop_error_context(e, msg)`
  makes a block of identity 1 holding the message and a copy of `e`,
  printed as `msg: e`, with `e`'s trace; `bhop_error_cause` gives that
  copy, and `bhop_error_is` and `bhop_error_downcast` look under such
  layers to the original error, which they compare by identity.
  `bhop_error_trace_step` reads one location of a trace for
  `e.trace()`. Error return traces (9.8) live in a ring of 1024
  locations, shared by the tasks under its lock, each linked to the
  location before it in its trace; every error union holds the id of its trace's last
  location (`trace`, 0 for none). `bhop_trace_push` records a location
  after `prev` and returns its id: `fail` passes 0, an unwrap of `try` and `catch (e) fail e`
  the `trace` of the error union they pass on. The trace belongs to the
  error (9.8): an error that is stored while other errors are raised and
  handled keeps its own trace. `bhop_main_error(e, trace)` follows
  the links back from `trace`, prints `error: <value>` and one `  at
  file:line:col` line per location, oldest first, at most 64, in one write
  after flushing standard output, and exits with status 1 (contract 2). A
  location whose ring slot has since been reused (ids are checked) ends the
  walk, so a trace kept while more than 1024 later locations were recorded
  loses its oldest part. Recording never allocates. A trace is recorded in
  every build, since `bhopc build` is a debug build.
- **`.step(0)`** panics with kind `invalid-argument` (5.13), the kind
  registered for invalid arguments of built-in methods; `KS_PANIC` carries
  the kind, and `bhop_panic_str` prints it. Failed contracts, assertions
  and refinements use the same path, with kinds `contract-failed`,
  `assert-failed` and `refinement-failed` (section 5.2).
- **Objects and strings** (section 5.9). `bhop_ref_new`, `bhop_ref_retain`
  and `bhop_ref_release` keep plain strong and weak counts in a header
  before the value; a count past 2^32 - 1 traps. Release destroys through
  the `step` glue on a per-thread stack of frames (section 5.9), and past
  C depth 256 through a per-thread pending stack.
  `bhop_weak_get` gives a new strong reference or null. A `str` made at
  run time holds a `bhop_strbuf` with an atomic count; literals have none.
  `bhop_case_map` searches the generated tables of `bhop_case.h`.
- **Marks, freezing and collection** (section 5.10). `bhop_mark_push` and
  `bhop_mark_pop` link a stack-allocated mark into the object's ring of
  marks, mutable ones first, and keep two summary bits in its flags (the
  ring's ends); pop is O(1), and a push or access tests only the marks
  that may conflict: a read only the mutable ones (OC25). `bhop_freeze` and `bhop_collect` use explicit
  stacks, never C recursion, and the trace glue of each object type.
  `bhop_once_begin` and `bhop_once_end` compute a `once let` once.
- **Building.** bhopc compiles `runtime/bhop_rt.c` from source with every
  program, with the program's flags, so `--sanitize` covers it. `make -C
  bootstrap` also builds `build/runtime/libbhop_rt.a` with the warning flags,
  so that a warning in the runtime fails the build.

The sections below are milestone 8: part 1 checks every rule of
chapters 11 and 12 and lowers to the runtime's calls; part 2 is the task
runtime that implements them, and the code generation of `parallel for`
and of kernel specializations.

### 7.1 The declarations

The types of chapter 11 are BunnyHopper declarations in std, so the checker
treats them as ordinary generic types and methods:

- `std/prelude/task.bhop`: `Task[R]` is owned and controller-local, not
  `Send`; its `rt` field names the runtime task record. `Scope` is
  controller-local and parameter-only, so it is never stored or handed to a
  worker. Runtime operations have `builtin.pending()` bodies (section 7.2),
  including destruction of task handles. Public Channel, Mutex and Atomic
  types are no longer declared.
- Historical `std/sync`: `LoadOrder`, `StoreOrder`, `Order` and `Op[T]`, the operation a `select` arm
  waits on (`recv_op`, `send_op`, `join_op`, `time.after`), a `view struct`
  holding its kind, its object (the channel or the task), the slot of a
  send's value and, once it completed, its result (section 7.6).
- `std/time`: `Duration` (a distinct `i64` of nanoseconds), `Instant`,
  `now`, `sleep`, `after`. The clock and the wait are `builtin.clock_ns`
  and `builtin.sleep_ns`, which exist (`bhop_clock_ns`, `bhop_sleep_ns`).
- `pkg/par`: `reduce`, a `pub kernel fn` written in BunnyHopper (section
  7.10).

`program_collect` records the prelude's declarations in
`Program.task_decl`, `scope_decl`, `channel_decl`, `mutex_decl`,
`atomic_decl`, `panic_decl`, `channel_error`, `lock_error`, and std/time's
`duration_decl` and `instant_decl`. The universe holds the prelude names,
so programs use them without an import.

`Atomic[T]` takes an integer, float, `bool` or raw pointer, or a type parameter whose
bounds include `Integer` or `Float` (11.9): `resolve_type_args` reports
`invalid-atomic-type` where the type is written, also inside an
expression (`Atomic[char].new('a')`). The prelude's own `T` and its
methods' are exempt. Raw pointer types (3.8) are `TY_PTR` (`*T`, and
`*const T` with `TYF_CONST`): plain, kernel-compatible, laid out as one
pointer, so signatures, fields and `Atomic[*T]` check. Their values are
chapter 13: `set_type` reports any expression of a raw pointer type as
not implemented, and code generation reports the type itself, so a
program that holds one exits 2 under `bhopc build`.

### 7.2 The task runtime

> Historical implementation notes: the M:N scheduler described in this section was removed. Tasks now run on native threads; see [the runtime guide](../runtime/README.md).


Tasks run on `BHOP_WORKERS` worker threads (docs/scheduler-plan.md,
increment 2): `bhop_task_spawn` gives a task a stack of its own (see
"Stacks" below) and queues it on a worker, which switches to its stack
and back. The main task is the process's main thread, whose record
`rt_main` is made on first use, and a pinned task (11.2) gets a thread
of its own, which runs nothing else; neither is a worker's. A record
(`bhop_task`, `bhop_rt.c`) holds the thunk and the copied argument block,
the result slot and its drop glue, the scope it was spawned into
(`home`) and the innermost scope its code is in (`cur`), its stack
(`fib`), its park state, a condition variable and mutex for a park that
blocks its thread, the list of waiters on its completion, the mutexes it
holds, the `once let`s it is computing, its registrations on objects it
waits for, and a reference count. The handle and the task's run each hold
one reference. The last to finish frees it. Freed
records are kept for later spawns, as stacks are (see "Stacks" below),
each with 128 bytes after it that hold the argument block and the
result slot when they fit (`task_alloc`, `task_part`), so a spawn from
a task usually allocates nothing: glibc's arenas are per thread, and
with three blocks per task, each freed on whichever worker ran or
joined it, the spawner's arena lock and the allocator took 45% of a
batch of empty tasks' time at two workers. Under AddressSanitizer
records are freed, so that a use of a freed one is caught.

**Workers.** The first spawn starts the workers: `BHOP_WORKERS` when
it is a decimal integer from 1 to 256, else the number of online
processors up to 64 (`rt_workers_count`). The same workers run the
chunks of `parallel for` loops, between tasks (section 7.10).
Each has a run queue under a lock of its own and a slot for one task
(`next`, as Go's `runnext` and Tokio's LIFO slot): a task spawned or
woken by a task goes in its worker's slot, and the task it displaces to
the end of that worker's queue; one woken or spawned off the workers
(by the main task, a pinned one, the timer thread or a foreign thread)
goes on each worker's queue in turn. A worker runs its slot first, so
a task spawned and then joined, or woken by the task it waits on, runs
next on the same core with what its waker left in the cache; after
four tasks in a row from the slot while its queue waits
(`RT_NEXT_RUNS`), the queue's first runs, so two tasks that wake each
other share the worker with the queue. Then it takes the oldest task
of another worker's queue, one at a time. Finding nothing, up to two
workers look again for 50 µs (`RT_SPIN_NS`) before they sleep on the
place's condition variable, and a task queued while one looks wakes no
sleeper, which spares the spawn or wake a system call; the last to stop
looking wakes one if any queue or slot then holds a task. Counting only
the queues there measured no better, within noise on the spawn, pingpong
and balance benchmarks, and would leave a task put in a busy worker's
slot while another looked until its worker's task blocked or was
preempted, up to 10 ms. A looking worker
looks at the queues after every `pause` and reads the clock every 16:
a `pause` takes 32 ns on one core type of the machine measured and
16 ns on the other, so a count of them was neither a time nor a short
enough interval between looks. It looks at the other workers' slots
every 16 looks, and takes the task in one only after seeing it there
for 4 µs (`RT_NEXT_GRACE_NS`), since its worker usually runs it sooner,
as soon as the task that spawned or woke it blocks. It watches one slot
at a time; when that slot empties or changes it watches the next that
holds a task, so a slot that changes at every look, a pair waking each
other, hides no later one that stays. The last look before a sleep
tries every slot and takes from one at once. The loads of the slots are
sequentially consistent, against the exchange that fills a slot and the
loads of the spinning and sleeping counts after it, so a worker going
to sleep and a task put in a slot cannot miss each other on AArch64
either. The slot and what thieves read lie in
a cache line of their own, apart from the queue's lock and from what
only the worker's thread touches. A steal takes one task, not half a
queue, and the victims are visited in order from the thief's
neighbour: measured with `tools/bench/balance_bench.py`, taking half
made a tree of short tasks slower (the halves moved on, away from the
tasks that spawned them, and were taken back), and uneven flat work
reached 91% of the ideal at 16 workers against 94% for perfectly even
work, so neither random victims nor a lock-free deque had anything to
win. While tasks wait for
descriptors and no worker waits in the poll, a worker that finds nothing
skips the spin and sleeps in the poll instead (see "I/O readiness"
below). The workers and queues
belong to one `rt_place`, the unit docs/placement-notes.md will have
several of. A worker (`rt_worker`) is a slot with its queue, held by one
thread (`rt_mthread`) at a time; a thread that blocks in C loses it to
another (below). A task switches only to its thread's scheduler loop,
which runs on the thread's own stack, never directly to another task.

**Blocking C calls** (11.10). The wrapper of every imported C function
(`emit_c_body`) marks the call: `bhop_c_enter` adds one to the thread's
`bhop_cm.gen`, a thread-local variable, before the call, and
`bhop_c_leave` adds one after it and reads `bhop_cm.taken`, so `gen` is
odd while the thread runs C. On x86-64 that is two increments and a
load, `%fs`-relative, with no fence; elsewhere the store and the load
after the call are sequentially consistent. A monitor thread
(`rt_monitor_main`, started with the workers) looks at each worker's
thread; one seen in the same call (the same odd `gen`) for 20 µs
(`RT_HANDOFF_NS`, as Go's sysmon) while any queue holds a task loses
its slot: the monitor sets `taken` to 1, makes every thread pass a
full barrier with `membarrier` (`MEMBARRIER_CMD_PRIVATE_EXPEDITED`), reads
`gen` again, and, if it has not moved, settles `taken` from 1 to 2 by
compare-exchange, then gives the slot to a spare thread, or starts one
(`rt_handoff`). The barrier is the fence the thread's side does not
make: a return that came before it has made its `gen` visible, and the
monitor withdraws, and one that comes after reads `taken` as nonzero
and settles it in `bhop_c_lost`, from 1 back to 0 (the slot kept) or, by
finding it 2, as lost. Where `membarrier` is missing on x86-64 Linux
there is no hand-off and no monitor. A thread back from C without a slot
takes a free slot if there is one (a hand-off that found no thread
leaves one), or switches its task out as for a yield, which queues it
on a worker, and waits as a spare (`spare_wait`). Threads started beyond
the workers are at most 256 per place (`RT_EXTRA_MAX`); at the cap a
thread in C keeps its slot. Spare threads are kept, not ended.

A task with C frames under it (`exports`) does not move: a thread that
lost its slot goes on running it without one, as the main task runs,
until the frames return, and a later C call's return or park then
gives the thread up. A park under C frames (`park_thread`) is a call
into C for this purpose, so a worker's queue is handed off from under a
task that blocks in a callback, and the task resumes on its thread
(11.1). An exported function called from a task's C call leaves the
call into C for the callback's time (`bhop_export_enter` returns 2, and
`bhop_export_leave` enters it again), so the monitor watches only C.
The runtime marks its own calls that may block their thread for long:
the reads and writes of the standard streams, made after the stream
looked ready (see "I/O readiness" below) but able to block still, the
writes and flushes, which wait for `out_lock`, and a full pipe; its
fast calls and its own park and wake are not marked. std/fs and std/os
reach the system through `extern fn` declarations, so their calls are
marked as any C call is. Runtime functions that std calls that way and that may park
(`bhop_fd_read`, `bhop_fd_write`, `bhop_wait_fds`, `bhop_child_wait`) leave
the call into C before they park and enter it again before they return
(`c_unmark`, `c_remark`), on whichever thread the task then runs, so a
worker whose task waits for a descriptor runs other tasks without
looking to the monitor as if it were in C; before, `bhop_child_wait`
parked inside the mark and its thread could lose its slot while it went
on scheduling. On x86-64 the wrapper's marks are `%fs`-relative, so
they reach the thread the task returns on; where the C compiler may keep
the address of `bhop_cm` across the call (AArch64), this relies on its
recomputing it, which is unverified. A call that blocks cannot be cancelled while it runs (11.10);
std has no call that blocks for long on purpose yet (name resolution
comes with sockets), so none runs on a helper thread.

C's `errno` follows the task: a switch keeps it in a local variable of
the task's stack (`rt_switch_out`) and puts it back on the thread the
task resumes on, through a function that is not inlined, since glibc
declares `__errno_location` const and the C compiler may keep its value
across the switch. So the value a C call left is the one the task's
next read finds, whether the task moved after the call to find a slot,
or at a function entry asked to yield before the read; std reads it
through a C shim (`bhop_errno`) right after the call, as before.

The monitor sleeps 20 µs (`RT_MON_MIN`) while a worker is in C and
tasks wait; otherwise, after 50 quiet rounds, it doubles its sleep up to
1 ms (`RT_MON_MAX`), and while every worker sleeps it waits until one
wakes. A task queued on a worker whose thread is in C wakes it early
(`rt_push`), so a hand-off takes about the threshold. Its timer slack is
1 µs: Linux lets a timed wait run 50 µs late by default.

**Preemption** (11.1, docs/scheduler-plan.md, increment 5). A worker's
thread counts its runs: `worker_run` makes `rt_mthread.run` odd before
it switches to a task and even when the task switches back, and stores
the task's spawn site beside it. The same look of the monitor
(`monitor_runs`) times each worker's run from the look that first saw
it; one that has lasted the time slice, 10 ms (`RT_SLICE_NS`), while
tasks wait in a queue, and whose thread is neither in C (an odd `gen`,
which the hand-off serves) nor running the iterations of a `parallel
for` (`rt_mthread.par`), is asked to yield: the monitor writes
`BHOP_PREEMPT_LIMIT` (2^62, above every stack) into the thread's
`bhop_slimit`, whose address the thread recorded when it started. The
next stack check on that thread fails, and `bhop_stack_slow` tells the
request from an overflow by comparing the frame with the limit in the
task's block, which a request never changes: when the frame is above
it, the request puts the block's limit back in the slot and, if the
task may move (on a worker, with no C frames under it, not reaping)
and a queue holds a task (`rt_queued`), switches out as for
`runtime.yield()`; otherwise it returns and the task goes on. Nothing
else changes the task's state, so a request is harmless whenever it
lands: one that reaches the thread just after the switch to another
task asks that task, which may not have run long, to yield early, and
one that a switch overwrites (`rt_ts_set` rewrites the slot) is lost;
the monitor writes the request again at each look while the run lasts,
so a run is asked again within a look (at most 1 ms) and a spurious
request costs a yield at worst. The slot's stores are relaxed atomics,
as the monitor's is; the check's load is the plain asm load. A task
with its own thread (the main task, a pinned one, a foreign thread's)
holds no worker, so the monitor never sees it and it is never asked: it
delays no other task. A task with C frames under it is asked like any
other but goes on, since it cannot move; the stack checks of C code
do not exist, and a `parallel for` kernel has none either. A `select`
with a default arm (11.5) that finds no ready arm looks at the slot
(`rt_preempt_asked`) and yields the same way, so a loop that polls
channels and calls nothing still gives its worker up when asked. No
stop or cancellation is looked for at a function entry, where the
cleanups' variables of the frame are not yet set: a stopped task stops
when it next blocks (9.10 allows this).

The slow path must return now, where before it only panicked, and a
call that returns would cost every function: the C compiler would save
the caller-saved registers around it and count the function larger
when it weighs inlining (variant measured: json_bench's encoding cells
took 23% to 68% longer). And a slow path that returns joins the fast
one, so the C compiler no longer knows after a check that the frame is
above the limit, and keeps the check of every callee inlined after it,
which it dropped before. On x86-64 without AVX the whole check is
therefore one `asm` statement (`BHOP_STACK_CHECK`), which names no
register but its two operands and no memory, and whose text is the
same at every check of one estimate: the frame address (an operand, so
that the statement comes after the frame is set up), less the slot
`bhop_slimit`, compared with the estimate (nothing for a small frame,
see below), and a branch to a slow path in `.text.bhop_unlikely`, which
the default linker scripts place with the cold code. (Not in
`.text.unlikely`: gcc's exception tables take a function's cold part to
start at a label it puts there at the function's start, and stubs
emitted after that label shift the cold part's landing pads, so a panic
or a stop skipped their cleanups at `-O2` and `-O3`.) gcc and
clang merge equal pure computations, so the checks of the functions
inlined into one merge with its own, and a loop's is hoisted: two
checks of one frame with one estimate are one, even with a call between
them, since the frame has not moved. Its result goes to an empty
`volatile` statement, without which the statement would be dropped as
unused. The slow path calls `bhop_stack_tramp`, which saves every
caller-saved register and the low halves of the vector registers, which
code without AVX uses alone, and calls `bhop_stack_pc`; then it jumps
back to the check. The address of the check follows the call, relative
to itself, behind a two-byte jump. The stub has no unwind information,
so the trampoline's describes the caller's frame at the check itself:
its return address is the check's (plus one, since an unwinder looks up
the byte before a return address), its stack pointer the one above the
red zone the stub stepped over. A stop or a panic at that point unwinds
the function as from its check; the real return address stays on the
stack, for shadow stacks. `bhop_stack_pc` finds either the
monitor's request in the slot, which it answers as above and returns,
and the check runs again against the restored limit, or an overflow.
The statement carries no location: the overflow's report looks the
check's address up in the executable's line table, where bhopc put the
line and column of the function's first statement (section 6.1). The
table is read from the file, `/proc/self/exe` or what
`dl_iterate_phdr` names, mapped for one pass over its line programs
(DWARF 2 to 5, which gcc and clang write; the load bias from
`dl_iterate_phdr`, for position-independent executables), only when an
overflow happens: linear in the table's size, nothing kept. bhopc
always builds with `-g`, so only a stripped executable has no table; its
report says `at <unknown>:0:0`. The statement needs no memory clobber: a
yield is not observable (11.1), as an operating system's preemption of
a thread is not, and per-task state is reached through asm loads whose
values are the task's on any thread. The form is used with gcc 14 and
clang 15 on, with which it was measured; older compilers, AVX code and
other targets keep the check in C and call `bhop_stack_slow`, with the
location as operands, as a function, and on AArch64 through a
trampoline of its own (written and assembled, untested), as before.

**Small frames check only the frame address.** The estimate of a
frame of up to 4 KiB (`SMALL_FRAME`: its variables and 256 bytes) is 0,
and its check is that the frame address is above the limit; a larger
estimate is rounded up to 4 KiB, and one past 2 GiB, which no x86-64
compare holds, is checked in C (`BHOP_STACK_CHECK_LARGE`). So nearly
every check has one text and merges with the others. The argument is
the leaf's below: a frame whose address passed its check reaches at
most 4 KiB, plus what the C compiler adds, into the 64 KiB reserve; any
BunnyHopper function it calls checks a frame address below the limit and
fails, and what may run on top without a check, a leaf (1 KiB and the
compiler's additions), C code of the runtime or a panic, has the rest of
the reserve, as before. Before, every estimate was rounded up to 1 KiB
and had to fit above the limit.

**Leaf functions have no check.** A function whose C calls nothing but
the C compiler's builtins (not `alloca`) and the runtime's panics, with
no frame record and a frame estimate of at most 1 KiB (`LEAF_FRAME`,
before rounding), has no stack check, as Go's small leaf functions have
none (`NOSPLIT`, frames up to 128 bytes, under a guaranteed 928-byte
guard). bhopc decides from the body's text, once per function, with
one pass over it as for the addresses it takes (`text_calls`); a name
or a parenthesized expression followed by `(` that it does not know
counts as a call, so a cast only keeps a check. The builtins run inline
or in the C library and never call back into BunnyHopper. The argument:
a leaf runs on a frame just below a checked one, or below C code that
the reserve under the limit already covers; its own frame is its
variables (at most 768 bytes counted) and what the C compiler adds,
spills, saved registers and the 256 bytes the estimate allows, a few
KiB at worst even at `-O0`; and a panic it makes runs in the reserve as
the `stack-overflow` panic does. The reserve, `BHOP_STACK_RESERVE`, is
64 KiB (512 KiB under the sanitizers, whose frames are larger). Since a
leaf calls no BunnyHopper function, a run of unchecked frames is one frame
long, and every recursion passes a check. A leaf is not a safe point,
which spec 11.1 leaves to the compiler; a loop that calls only leaves
does not yield. With the checks merged it still pays, if less (section
7.13): it leaves out 182 of json_bench's 896 checks and 1.9% of its text.

**The report of a task that keeps its worker** (11.10). A run that
reaches no safe point for 100 ms while tasks wait is reported, once in
the task's life (the flag follows the task across switches), with one
line on standard error, written by the monitor with one `write`:

```
bhop runtime: a task spawned at FILE:LINE:COL has kept worker N for MS ms without a safe point while other tasks wait (spec 11.1)
```

`BHOP_HOG_MS` sets the threshold in milliseconds (0 turns the report
off); the test runner's `BHOP_TEST_ENV=1` turns it off, since
expected output must not depend on the machine's speed. The site is
where the task was spawned, not where it is running: the monitor does
not interrupt the thread to read its position. The main task and
pinned tasks hold no worker and are not reported.

**The switch.** `bhop_fiber_switch(save, to, arg)`, a few instructions of
assembly, pushes the callee-saved registers and the floating-point
control state (x86-64: `rbx`, `rbp`, `r12`-`r15`, MXCSR and the x87
control word; AArch64: `x19`-`x30`, `d8`-`d15`, FPCR), stores the stack
pointer through `save`, loads `to` and pops the same. Everything else
is caller-saved, so the C compiler has spilled it at the call. A new
stack starts with such a frame whose return address is
`bhop_fiber_start`, which calls `rt_fiber_main(task)`; its call frame
information marks the return address undefined, so an unwind or a
backtrace ends there, as at a thread's start. The switch is written for
x86-64 and AArch64 (the latter untested); elsewhere a task runs on a
thread of its own, as before. No `ucontext`: `swapcontext` makes a
system call per switch for the signal mask.

**Park and wake.** A task waits only in `bhop_park(until)`, and any
thread wakes it with `bhop_unpark(task)`. A state word (`pstate`:
running, parking, parked on a worker, parked on its thread, notified)
makes a wake that comes first take
effect: a wake of a task that runs or is parking leaves it notified,
and its next park returns at once, so the caller re-checks its condition
and parks again; a wake of a parked task queues it, or signals the
thread it blocks. A task on a worker marks itself parking and switches
out; the scheduler, off the task's stack, marks it parked, or runs it
again if it was notified meanwhile, so no wake is lost and none runs a
task still on its stack. A task that owns its thread (the main task, a
pinned one, a foreign thread's) or has C frames under it (`exports`
nonzero: an exported function's caller is C, whose frames may hold the
thread's identity or thread-locals, so the task must not move) parks
by blocking its thread on its condition variable, after looking for
the wake for a few microseconds (`park_thread`). The kind of park is part
of the state word, never a separate field: two wakers holding different
objects' locks may wake one task at once, and the task may wake and
park the other way between a waker's read of the state and its
compare-and-swap, which then fails instead of queueing a task that
blocks its thread or signalling a thread that does not wait. A park with a limit
puts the task in one heap of timers (`rt_timers`), ordered by limit, and
a timer thread, started by the first such park, sleeps until the
earliest and wakes it; the task leaves the heap when its park returns.
`time.sleep`, `time.after`, scope deadlines and `select` timeouts all
reach it through `rt_wait`'s limit.

**I/O readiness** (docs/scheduler-plan.md 2, increment 4).
`bhop_wait_fd(fd, events, until)` (and `bhop_wait_fds` for up to four)
suspends a task until a descriptor is ready to read or write, or a
process has ended (`BHOP_FD_PROC`, kqueue only), over one epoll instance
on Linux and one kqueue on macOS (written, untested). It returns 0, or
`-ETIMEDOUT`, `-ECANCELED` when the task's code is cancelled, at once
included (it then registers nothing), or another `-errno`. Each wait
registers its descriptors one-shot (`EPOLLONESHOT`, `EV_ONESHOT`) and
removes them when it ends, by an event, its limit or a cancellation,
so nothing stays registered between waits and a descriptor closed later
leaves nothing behind. A registration names a record (`rt_prec`) by its
index and a generation, which the end of the wait advances under the
poll's lock; records are never freed, so an event that comes after its
wait ended finds a newer generation and wakes no one. The poller marks
a record ready and unparks its task under that lock, so the task it
wakes is still waiting; a wake that comes after the task woke for
another reason makes its next park return early, which every park's
caller loops for. A descriptor that another wait has registered
(`EEXIST`) is registered again through a duplicate (`F_DUPFD_CLOEXEC`),
removed before it is closed, since epoll keeps a registration while the
file is open; kqueue keeps one event per descriptor and filter, so
there every wait registers a duplicate, which closing removes. A
descriptor epoll refuses (`EPERM`: a regular file or a directory) is
ready at once. The wait itself is `rt_wait` in a loop that looks at
the records, the task's cancellation and its limit, so a deadline is
the park's limit, which the timer thread enforces, and a cancellation
unparks the task as it does any waiter (the walk of section 7.4); a
task stopped while it waits removes its registrations with its other
ones (`rt_stop`). A thread-bound task (the main task, a pinned one,
one with C frames under it) waits the same way, its thread blocked on
its condition variable, which the poller's unpark signals; such a park
does not spin first, since the wake comes from outside, often from a
process the spin would keep off the processor.

Who polls: a worker that finds no task looks at the poll without
waiting; one that would sleep while waits are registered and nobody
polls takes the poller's role (a compare-exchange) and waits in
`epoll_wait` instead of on the condition variable, without the spin
that otherwise comes first. A task queued meanwhile wakes a sleeper on
the condition variable if there is one, else kicks the poller (an
eventfd, or `EVFILT_USER`); a poller that finds tasks queues them on
its own worker without waking others, unless it woke more than one. So
that waits end while every worker is busy, a worker looks without
waiting every 61 rounds of its scheduler loop (`RT_POLL_TICKS`), and
the monitor looks when nobody has for 1 ms (`RT_POLL_STALE`). Without
fibers a thread of its own polls. std uses the waits for the pipes it
creates, which it makes non-blocking on its side (`bhop_fd_read`,
`bhop_fd_write`), for the standard streams, which keep the mode other
processes share (a read: a `poll(2)` first, then the wait, then the call
as it is, a C call the monitor hands off if another reader took the
data; a write: `RWF_NOWAIT`, or no more than fits, section 7.14),
and for children (section 7.14). Regular files have no readiness: their
reads and writes stay C calls, handed off when they block; io_uring is
left for later.

**Stacks** (11.1, 11.10). The current native-thread runtime uses the process
main thread for the main task, with a 128 MiB target on 64-bit platforms
subject to OS limits. The Darwin linker flag and runtime cap use the same
constant. The rest of this section describes the former fiber scheduler.

In that scheduler, a stack was one reservation of its maximum,
which the kernel commits page by page as the task touches it, so a
stack costs the memory its deepest call used, not its maximum. The
maximum is the `stack` option (at least 64 KiB, rounded up to pages), or
by default 64 MiB for a spawned task and 1 GiB for the main task
(`BHOP_STACK_DEFAULT`, `BHOP_STACK_MAIN`; 1 MiB and 64 MiB on 32-bit
targets). Below it lies a reserve under `bhop_stack_limit` (64 KiB,
512 KiB under a sanitizer) in which a `stack-overflow` panic runs:
every generated function but a small leaf compares its frame, estimated
from its variables, with the task's limit on entry (`BHOP_STACK_CHECK`),
a load, a subtraction and a branch, so a frame larger than the guard
page is caught too. The same check carries the request to yield (see "Preemption"
above). C code runs on the task's stack with no check of its own; a C
function that overruns the reserve faults on the guard page.

A spawned task's stack is one `mmap` of its maximum (`MAP_NORESERVE`),
whose lowest page is made `PROT_NONE` as its guard, with the task's
`rt_fiber` record at its top (`fiber_new`). When the task ends, its
worker frees the stack on its own stack: one of the default size is
kept for the next spawn, any other is unmapped. Free stacks of the
default size, like task records (above), are kept in two tiers
(`rt_depot`): up to 32 on each worker, touched only by the thread that
holds its slot, and outside C, from which alone the monitor takes a
slot (`rt_here`), and up to 1024 in the place's depot, under its lock,
between which they move 16 at a time; a thread without a slot uses the
depot. So a spawn on one worker of tasks that end on others takes a
lock once every 16 tasks, where one cache under one lock took two
acquisitions per task, which at 16 workers spent a fifth of a tree of
short tasks' time. A task starts with its limit at the bottom of the
stack's top 8 KiB (`RT_CACHE_KEEP`, `fiber_limit`), the window a free
stack keeps, not at the stack's own: the first frame below the window
fails its check, and the slow path (`stack_deepen`) moves the limit to
the stack's own and marks the stack deep, as it does when the task
called C, which has no checks (`worker_run` sees the thread's
`bhop_cm.gen` move). A deep stack
gives its pages below the window back with `madvise(MADV_DONTNEED)`
before it is kept; a shallow one, most tasks, is kept as it is, with no
system call, where the `madvise` of every stack cost about 0.35 µs per
spawn. A shallow stack may still keep a few pages below the window:
only BunnyHopper frames are checked against it, so runtime C (a spawn, a
park, formatting) and leaves called by a frame near its bottom run
below it, within the reserve under the limit, `BHOP_STACK_RESERVE`, and
those pages stay. That is a page or two at most in practice, bounded by
64 KiB, on each of up to 1024 + 32 × workers cached stacks; a task that
recursed deeply or panicked keeps none. Each stack is two of the process's mappings, so many
thousands of tasks meet Linux's `vm.max_map_count` (65530 by default);
a reservation that fails ends the program with a message naming it
(`stack_failed`). Under AddressSanitizer stacks are not cached: frames
left by an unwind or a `longjmp` may leave their redzones poisoned, so
each is unpoisoned and unmapped. A task with a `stack` option of its
own, or a pinned task's thread (a pthread with that stack size), is
mapped for it. The main task does not run on the operating system's main-thread stack,
whose size is `RLIMIT_STACK`'s: `rt_run_main` maps `BHOP_STACK_MAIN`
bytes (`MAP_NORESERVE`, a `PROT_NONE` guard page below), sets the
limit, and calls `bhop_main` on it through `bhop_stack_call`, a few
instructions of assembly (x86-64 and AArch64) that switch the stack
pointer and keep the caller's in the frame pointer, which its call frame
information names as the CFA, so unwinding and backtraces cross back to
`main`; the main task never leaves its stack. Under AddressSanitizer
this switch and every task switch are announced with
`__sanitizer_start_switch_fiber` and `__sanitizer_finish_switch_fiber`
(a task that ends passes no save, so its fake stack goes with it), and
an exit from the main task's stack (`bhop_exit`, `rt_stack_root`)
registers the stack's live part as a root region, since LeakSanitizer
scans only a thread's own stack. LeakSanitizer does not scan a task's
stack while the task is switched out either, so a task parked at exit
would hide what its frames own: the only tasks parked for good, the
stopped tasks kept under AddressSanitizer (`BHOP_KEEP_STOPPED`, section
7.6), park by blocking their worker thread, on whose stack they remain.
Under ThreadSanitizer each stack is a TSan fiber
(`__tsan_create_fiber`, `__tsan_switch_to_fiber`), and the worker's
scheduler loop is the thread's own; a switch synchronizes, as the
hand-over through the run queue's lock does. Where the switch is not supported or the
mapping fails, `bhop_main` runs on the OS stack, its limit capped at
8 MiB (`BHOP_STACK_OS_MAX`). Under ThreadSanitizer the driver turns off
the function entry and exit hooks (`--param=tsan-instrument-func-entry-exit=0`):
TSan keeps call stacks in an unchecked shadow stack of 65536 entries,
which a deeper recursion overruns. A worker's thread, whose scheduler
loop runs the chunks of a `parallel for` it helps with (section 7.10),
has a stack of 1 MiB (`BHOP_STACK_PAR`) above the reserve: kernel code
does not recurse.

Every object that tasks share has a lock of its own (`rt_lk`, a
32-bit word): a scope, a task's record, a channel, a mutex, a condvar,
a semaphore, a `once let` (whose generated definition is all zero, so
the word and its waiter list are part of `bhop_once`), a child process,
a `parallel for` job (section 7.10).
The word is 0 free, 1 held and 2 held with sleepers; `lk_lock` is one
compare-and-swap when the lock is free, spins briefly, then sleeps on
a futex (on systems without one, untested, it yields the processor),
and `lk_unlock` is one exchange, plus a wake when someone sleeps. A lock
is held for a few steps and never across a park. Scopes are locked first, an
enclosing one before one nested in it (section 7.3); then the objects,
of which only a `select` holds more than one, in the order of their
addresses (section 7.6), or a job's; then the scheduler's locks (a
task's `pmx`, the timers', a run queue's, `idle_mx`, the poll's) and the
leaf locks (`rt_exit_mx`, `rt_leak_lk`, the place's list of jobs,
`jobs_lk`), with `out_lock` last. What only a task's
own thread touches needs no lock: its current scope, its held mutexes
and `once let`s, its own list of registrations, its descriptor wait.
Counts that nobody waits on are atomic: a record's references, the
threads still running (`rt_running`, which the main task waits to reach
zero on `rt_exit_mx`), the pinned tasks and their limit.

A task blocks only in `rt_wait`, which releases the lock of the object
it waits on and parks until a wake or the earliest deadline that
concerns it; a `select` releases every lock it holds the same way.
`bhop_park` must stay a general suspend-until-woken: it knows nothing of
what the task waits for, and any thread, a BunnyHopper task or not, wakes
the task by locking the object, changing its condition and unparking
the waiters it finds on the object's `bhop_wlist` (`bhop_unpark`, which
uses no per-task state of the caller). A device driver's completion
callback (`cuLaunchHostFunc`, a Metal completed handler, a Vulkan fence
thread) is such a thread, so a `parallel for ... on (dev)` can wait as a
blocking operation without changes to the scheduler
(docs/gpu-kernels-study.md 7.4). Blocking must never be built into
channels, locks and timers alone, and every later scheduler change must
keep this property. Every object a task can wait for keeps a queue of
waiters (`bhop_wlist`, oldest first), and a change to the object wakes
those of them it concerns: a channel completes one counterpart, a mutex
or a semaphore passes to its oldest waiter, a `once let` wakes its own
readers, a task's completion its joiners, a close or the end of a
`once let` everyone waiting on that object. The waker holds the
object's lock while it wakes, which keeps the registrations it reads,
and their tasks, from going. The waiter re-checks its condition, its
cancellation and its deadlines under the object's lock each time it
wakes. Nothing spins or polls. A registration (`bhop_wait`) lives on the
waiting task's stack and is linked both into the object's queue, with
the object's lock (`lk`), and into the task's own list (`regs`), so a
task that is stopped while it waits unlinks every registration before
its stack goes (section 7.6). A waker may unlink a registration from the
object's queue itself (a condvar's notification, a mutex's or a
semaphore's hand-over, which also sets the registration's `grant`); the
task's own list is the task's alone.
Descriptors are the exception: their readiness comes from the kernel,
through the poll (above).

`KRF_SPAWN` calls carry the call's operands, already moved or copied by
the spawning task (section 7.3), then the `stack` option and the scope's
handle; code generation packs the operands into an argument block and
emits a thunk per spawned callee that unpacks them, calls the function and
stores its result (or, given a `bhop_panic_info`, stores the `Panic`).
The result of the spawn is the `Task[R]` whose `rt` field is the record.
`builtin.pending()`, the body of the prelude's, std/sync's and std/time's
runtime operations, makes code generation write the operation itself
(`emit_intrinsic`, a call of its `bhop_task_*`, `bhop_chan_*`,
`bhop_mutex_*`, `bhop_op_*` or `bhop_clock_ns` function).

**Per-task state.** What belongs to the running task lives in one block
(`rt_tstate`), which the task's record holds (`bhop_task.ts`): the heap
of `ref` objects (`bhop_heap`, the list the cycle collector walks), the
destruction buffers and the reclamation's worklists (section 7.6), the
counts given to C (`bhop_raw`), the `parallel for` job the thread runs
and its trap, and the site of the last `join`. It starts with what
generated code reaches (`bhop_tstate`, `bhop_rt.h`): the stack limit,
`bhop_cleanup_depth`, `bhop_reaping`, the frame records `bhop_frecs` and
`bhop_wstore`. The thread-local variables these were keep their names,
as macros. Each
thread's slot `bhop_cur` points at its task's block, and is read only by
`bhop_ts`, never as a C thread-local expression: since tasks move between
threads, the address of a thread-local variable that the C compiler
keeps across a call, as gcc does on AArch64 and Clang on Darwin, may be
another thread's, while the slot's value, the running task's block, is
the same on whichever thread the task runs. On ELF, the asm load names
`bhop_slot_epoch` as an input, a variable
that the C compiler must assume any call writes (and `rt_ts_set`, which
changes the slot, says it writes), so a read is never kept across a
call; it is not `volatile`, so a read merges with an earlier one in
code that calls nothing, as reads of a variable do. It is one
instruction on x86-64 (`%fs`-relative, local-exec, since programs are
executables) and three on AArch64 (untested), plus the address of
`bhop_slot_epoch` there. Elsewhere, including macOS, `bhop_ts` is an
out-of-line function, even for runtime callers, so that each call
resolves the slot on the thread the task now runs on. A compiler memory
barrier prevents pure-call inference from keeping a result across calls.
The stack check every function makes reads the limit with
`bhop_ts_limit`, one load of a second slot, `bhop_slimit`, which the
worker rewrites at every switch to a task, as Go keeps the limit in its
`g`; the runtime changes the limit in the block and the slot together
(`rt_limit_set`). On ELF, it is one `asm inline` statement naming
`bhop_slot_epoch`, like `bhop_ts`, which the C compiler counts as one
instruction when it weighs inlining (section 7.13); on x86-64 the load
is part of the check's own statement, which names nothing, since checks
merged across a call check the same frame ("Preemption" above).
Elsewhere, `bhop_ts_limit` is an out-of-line relaxed atomic load of the
thread's slot, not the task block's limit: the monitor writes its
preemption request only to the slot, leaving the block's real stack
limit intact.
A worker's scheduler loop running the chunks of a `parallel for`,
which are no task's, has a block of its thread's (`rt_mthread.pts`,
section 7.10); a thread C started has none outside a call of an exported
function (`bhop_export_enter` binds a new task's). The `select` random
sequence stays per thread: nothing between its read and its write lets
a task move. A task's heap is destroyed when the task finishes
(`bhop_task_finish`), as a collection of everything left on it would
(7.9). Objects never cross tasks unfrozen: only frozen groups, whose
counts are atomic (`bhop_group.count`), and weak control blocks, whose
`obj` and last release change under `weak_lock`, are reached from several
threads.

The program exits (`bhop_exit`) once every spawned task has finished or
parked for good (`rt_running`), so a task left running by a scope that never ends
cannot be cut short.

A call of an exported function (section 2.2) enters through
`bhop_export_enter`. On a thread the runtime manages (the C `main` makes
the main task's record before `bhop_main`, so `rt_self` tells them apart)
it counts the call in the task's `exports`. On a foreign thread, one C
started (13.5, 11.1), it attaches the thread as a new task in the root
scope (`foreign`), with the thread's heap; `bhop_export_leave` checks the
counts C holds (`bhop_raw_end`, at the function's closing brace),
destroys the heap and detaches the thread. Such a task is not counted in
`rt_running`.

### 7.3 Scopes, spawn and task handles

The checker (`check_task.c`) gives a `scope` block a local for its
handle, the scope's name or a hidden one, and records it in the SCOPE
node's Res; a SPAWN node's Res names the target scope's handle and the
`SPF_*` flags (`SPF_FRAME`: a scope block of this body; `SPF_MOVED`:
a scope parameter, so every argument must be moved or
copied; `SPF_PINNED`, `SPF_FAIL_FAST`). The rules on
a spawned call's arguments are checked by `lower_spawn`, where the
borrow checker sees them too.

A pinned spawn has the type `Task[R] ! SpawnError` (11.2). A pinned
task gets a detached pthread of its own (`task_thread`), not counted in
`BHOP_WORKERS`, on which it parks by blocking: `bhop_task_spawn` with
`BHOP_SPAWN_PINNED` refuses when `rt_pinned` (main's thread included) has
reached `rt_pinned_limit` (`runtime.set_pinned_limit`), or when
`pthread_create` fails. It
then returns `BHOP_SPAWN_PINNED_LIMIT` or `BHOP_SPAWN_NO_THREAD`, the
error's tag plus one, after the thunk's `BHOP_THUNK_DESTROY` mode has run
the arguments' `drop`s, and `emit_spawn` builds the error union from it.
A task leaves `rt_pinned` as it completes (`task_complete`, before its
joiners wake) or once a stopped task is reclaimed. `runtime.yield()`,
between two safe points, puts a task on a worker at the end of its
worker's queue and switches out; a task that owns its thread, or has C
frames under it, calls `sched_yield`.

The argument rules (11.2; lowering in lower.c `spawn_check_arg`,
`spawn_by_value`, the overlap with later uses in memcheck.c, section 5.8):

- an argument for a `move` parameter moves into the task (a plain or
  counted one is copied); an argument for a read parameter of a type that
  is not second-class is copied when the place cannot be lent
  (`spawn_by_value`);
- any other argument is lent by reference when the target is a scope
  block of this body whose handle was not moved (`spawn_can_lend`): the
  place must be declared outside the scope (`task-lend-inside-scope`),
  and is otherwise `task-lend-escapes`, as is a module-level `var` or
  `task_local var` given to `mut`. A temporary slice or view lends what
  it is made from (`spawn_temp_root`). A `fn` literal lends the places it
  captures; a `fn` parameter passed on is lent;
- a `Scope` cannot be a worker input (`task-input-not-sendable`);
- the task thunk owns the copies and moved values and drops them
  (`emit_spawn`).

A `spawn` in a `fn` literal into a scope of an enclosing body (11.2,
Spawning from a function literal) gets `SPF_LIT`: naming the scope is a
capture of its handle (`note_capture`), so the literal holds a reference
to the handle like to any other capture, and the spawn is lowered in
the literal's body as above, the handle reached through the
environment. Its loans must last until that scope exits, which the
literal's body cannot see, so the body that declares the scope holds
them. Each literal between the spawn and the scope lists the spawn in
`ClosureInfo.spawns`; lowering the spawn records the locals it lends
(`lit_lend`, into `lit_lends`), and when the outermost of those literals
is formed, `lend_literal_spawns` emits, per spawn, a pseudo-call flagged
`KRF_SPAWN | SPF_LEND` whose operands are the environment's references
to the lent captures and whose `aux` names the handle. The borrow checker
(`stored_into_args`) stores what those references hold into the
handle, exactly as for a direct spawn, and code generation emits nothing
for it (nor the build cache's call graph an edge). A local declared
inside the target scope, the literal's own included, cannot be lent:
the checker reports the common case by name (`spawn_lit_locals`), and
`spawn_check_arg` checks every argument as for a direct spawn. A spawn
into a scope parameter (`SPF_MOVED`) lends nothing,
so it needs none of this.

`lower_scope` makes the handle with
`bhop_task_scope_begin(&mut h, flags, timeout_ns, deadline_ns)` (flags:
1 `fail_fast`, 2 a timeout, 4 a deadline), which pushes the scope on the
task's chain (`cur`) and links it into the scope tree; every exit from the block, `return`, `break`, `fail`
and `try` included, calls `bhop_task_scope_end(h, early, ...)`
(`leave_task_scopes`) before the block's deferred statements run and its
locals are destroyed. An early exit cancels the scope first. The end waits
until the scope's count of live tasks is zero (each task's completion
decrements it and signals the owner), pops the scope, and, when the
block's own result is a cancellation error and a task of a `fail_fast`
scope failed, replaces that error with the scope's first error and
continues its return trace at the scope (11.3, 9.8).

**The scope tree.** Cancellation walks the scope tree (section 7.4). A
scope's parent is the scope that encloses it (`parent`: the owner's next
outer scope, or the owner's home scope for the owner's outermost one,
its `top`), and its children are the owner's next inner scope (`inner`)
and the `top` of every task spawned into it, which are in its `tasks`
list, linked through `snext` and `sprev`, wherever their spawner was: a
`spawn (s)` into a scope parameter links the task under `s`. The list
and the children change under the scope's own lock: a spawn links its
task in, a task leaves it in `rt_leave`, and a scope enters and leaves
the tree (`scope_link`, `scope_unlink`) under its parent's lock, or with
none for the main task's outermost scope, which is in no other's
subtree. `scope_walk(r, act)` visits every task in the subtree of `r`,
depth first, holding the locks of the scopes from `r` down to the one it
is in (ancestors first, which is the lock order), and keeps its place in
each scope (`wpos`, `wphase`) under that scope's lock. A spawn into a
scope the walk has passed waits for its lock, and then sees what the
walk set (a cancelled flag on the path, a `killed` spawner); a scope the
walk is in cannot leave the tree, since its parent's lock is held. Only
code inside a scope can name it, so every task that can spawn into a
scope is itself in the scope's subtree, or is its owner. A walk costs
the size of the subtree, never the number of tasks in the program.

A join (`bhop_task_join`) waits on the task's completion list and copies
the result out; dropping an unjoined handle (`bhop_task_drop`) leaves the
result to the task, which destroys it when it finishes.

### 7.4 Cancellation and deadlines

A scope record holds its `cancelled` flag (atomic, read without a
lock), its deadline in monotonic nanoseconds (`INT64_MAX`: none, fixed
when the scope begins) and its parent. Code
is cancelled when any scope on its task's chain, through the scopes that
enclose the task's home scope, is cancelled or past its deadline
(`rt_cancelled`). Cleanup code (`bhop_cleanup_depth`, the deferred
statements and destruction run on an exit) is cancelled for
`runtime.is_cancelled()`, but its blocking operations are not: for them
the walk stops at the first scope of the task entered at a lower cleanup
depth (`bhop_scope.cdepth`), or at the task's home scope. A scope entered
in cleanup code is the root of its own cancellation domain (`root`), and
every walk, `s.is_cancelled()` included, ends there: it inherits no outer
cancellation or deadline, its own deadline and `cancel` apply to the
code and tasks in it, and a `defer` inside it is again cleanup code. `Scope.cancel`, an
early exit and a `fail_fast` failure (`bhop_task_fail`, which also records
the first error and its trace, under the scope's lock) cancel the scope
once (`scope_cancel`: a compare-and-swap of the flag), then unpark its
owner and walk its subtree (section 7.3), unparking every task in it;
each woken task re-checks its own chain. A task that begins to wait
after the walk passed it sees the flag, which is set first, and a task
spawned into the subtree after the walk sees it when it first checks.
A deadline needs no timer of its own:
every wait parks no later than the earliest deadline on its chain, a
limit the timer thread enforces (section 7.2), so it notices the
deadline when it passes. `runtime.is_cancelled()` is
`bhop_task_is_cancelled`, and `s.is_cancelled()` walks from the scope `s`
up. Blocking operations return their error type's `cancelled()` error,
which `try` propagates (11.3); a `select` without a `cancelled` arm returns
the cancellation of the enclosing function's error type.

### 7.5 Blocking operations

`join`, `send`, `recv`, `lock`, `sleep`, a `select` and a wait for a
`once let` each loop under the lock of the object they wait on (a
`select`, of every object it names): check the condition, then
cancellation (except `once let` and `join`, which always complete), then
wait in `rt_wait` (section 7.2) registered on the objects that can
change the condition. Without contention a `send`, `recv` or `lock` is
one acquisition of its object's lock, and a `join` of a finished task
none (its `done` is read atomically). An operation racing a cancellation
completes entirely or not at all (11.3, 11.5): a mutex or a permit
handed to a waiter (its `grant`) and a channel value a counterpart
moved are checked before cancellation, so the waiter returns them
normally, and a waiter that fails with the cancellation has taken
nothing, since nothing is handed to a registration that is gone. `time.sleep(d)` waits until its end (`bhop_sleep_ns`, false on
cancellation); `time.after(d)` is an operation that becomes ready at its
start plus `d` and lowers the wait's limit to that time. Every wake-up is
caused by a change some other thread makes before it signals, or by a
deadline; there is no polling and no `sched_yield`. Reads and writes of
pipes and the standard streams, and a wait for a child, wait for
readiness in the same loop (`bhop_wait_fd`, section 7.2), so they are
cancellation points too: in code already cancelled they fail at once,
moving no data and reaping nothing, and a cancellation that comes while
they wait ends the wait with `IoError` kind `Cancelled` (the runtime's
`-ECANCELED`, whose OS code std drops, so the error reads
`read: cancelled`). A blocking call into C or the operating system
that has no readiness (a regular file, a C library) holds its thread
until it returns and is not cancellable while it runs (11.10); the
monitor hands its worker's other tasks to another thread (section
7.2).

### 7.6 `select` and the panic path

`lower_select` evaluates the arms' operations in order into `Op`
temporaries that live until the select completes, then calls
`bhop_task_select(ops, n, flags, &index)` (flags: 1 a default arm, 2 a
`cancelled` arm). `index` is the operation's position, `n` for the
default arm, `n + 1` for cancellation; each arm takes its result with
`bhop_task_op_result(op, &mut binding)`. A `move self` operation
(`join_op`) leaves its receiver in place until its arm runs, which moves
it, so the handle is moved on that path only (11.5). `bhop_task_select`
checks every operation; when several are ready it picks one uniformly
(reservoir sampling over a per-thread generator), performs it and returns;
with none ready and no default arm it registers on every operation's
object and waits, until the earliest `after` or deadline. It takes the
locks of all its objects, in the order of their addresses and each once
(`sel_locks`), and checks, performs and registers only while it holds
them all; it releases them all when it parks. All of one select's
registrations share one `bhop_sel`, whose `done` word is 0 while the
select is open. A channel's counterpart that completes one of them
(section 7.8) holds only that channel's lock, and claims the select by a
compare-and-swap of `done` from 0 to the operation's index plus one
(`chan_peer`), so exactly one completion wins and the others pass the
registration by. The select reads `done` first each time it holds its
locks, and since a counterpart claims only under one of those locks, a
counterpart and the select's own pass never both complete it. A receive registers
with a buffer of its own for the value, which becomes the operation's
result when a sender fills it and is freed otherwise; a send registers
its slot's value, which a receiver takes, clearing the slot. When the
select wakes it checks `done` first, so an operation completed by a
counterpart is never lost to a cancellation or a deadline that came at
the same time. A `send_op` keeps its value in its slot unless it
completes.

A panic is reported once: the first panicking thread sets
`rt_panicking`, every later one parks, and the report is written under
the streams' lock, which is never released, then the process exits with
101 (`_Exit`). The report is therefore the last output. `e.holds[E]()` of an
`Error` (`BM_ERROR_IS`) is lowered to `bhop_error_is`, which compares the
identity of the original error's type with E's (section 5.6).

### 7.7 Time and std/time

`Duration` is a distinct `i64` of nanoseconds and `Instant` a monotonic
reading, as std.md 7 defines them; `time.now()` is `bhop_clock_ns`
(`CLOCK_MONOTONIC`). Waits use absolute `CLOCK_MONOTONIC` limits
(condition variables made with `pthread_condattr_setclock`), so they end
no earlier than they are due and do not drift with the wall clock. The
deadline of a sleep, an `after` or a scope is the limit of the one park
that needs it, which the timer thread (section 7.2) ends. `time.deadline(d, body)` is BunnyHopper:
`body` runs in a `scope (timeout = d)`, whose result it returns as it is.

`Timestamp` (std/time's `timestamp.bhop`) is a plain struct of an `i64`
count; `time.wall()` is the intrinsic `wall_ns` (`bhop_wall_ns`,
`CLOCK_REALTIME`). RFC 3339 conversions are BunnyHopper, with Howard
Hinnant's `days_from_civil` and `civil_from_days` and floor division, so
times before the epoch print correctly; the parser computes the count in
`i128` to tell `Overflow`. A field whose value is out of range (month,
day, hour, minute, second, offset) is `Invalid` at the field's first
byte, as the conformance test expects.

### 7.8 Channels, Mutex and Atomic

- **Channel[T]** (`bhop_chan`): a ring buffer of at most `capacity`
  values (unbounded: a ring that doubles), the closed flag, and two
  queues of registrations, waiting receivers and waiting senders, each
  carrying where its value goes or comes from. A value moves only from a
  sender to the buffer, from the buffer to a receiver, or from a waiting
  sender straight to a waiting receiver (handoff), so a `send` returns
  only when its value is in the buffer or with a receiver, and capacity 0
  is a rendezvous. `send` gives its value to the oldest waiting receiver
  whose wait is not yet completed, else pushes it if there is room, else
  registers and blocks; `recv` pops the oldest value and moves the oldest
  waiting sender's value into the freed slot, else takes a waiting
  sender's value directly, else blocks. Completing a counterpart sets its
  wait's `done` and signals it; a woken sender or receiver checks `done`
  before cancellation. A task's own registrations are skipped (a
  `select` may offer a send and a receive on one channel). `close` wakes
  everyone; a closed channel's `send` and a closed and empty channel's
  `recv` give `ChannelError.Closed`. Once a channel is closed, `recv` (and a
  `recv_op` arm) never reads the send queue: neither the handoff from a
  waiting sender nor the refill of a freed buffer slot, so a sender that
  was blocked when `close` ran wakes and fails with `Closed`, its value
  undelivered (11.4), and a `send_op` arm leaves the value in its slot.
  Destroying the channel destroys the
  values left in it, oldest first (the drop glue of `T`, passed at
  creation).
- **Mutex[T]** (`bhop_mtx`): the value, the owner, the poison flag and the
  waiter list. `lock(fn(v) {...})` waits for the owner to be none, calls
  the closure with `&mut` of the value, and unlocks on every exit of the
  closure. A release passes the mutex to its
  oldest waiter (`mutex_pass`) without unlocking it: the waiter's
  registration is unlinked, its `grant` set, and only it is woken, so a
  release wakes one task and a newcomer queues behind the waiters. A
  waiter that would not take a poisoned mutex (`lock`, not
  `lock_poisoned`) is refused and wakes to fail. A woken waiter looks at
  its grant before its cancellation, so a mutex handed over as the task
  is cancelled is returned held (11.3). A mutex is not re-entrant:
  `bhop_mutex_lock` on one whose owner is the calling task panics
  `mutex-reentered` (11.9) at the call, whose position bhopc passes
  through `bhop_lend_site` before each direct `lock` and `lock_poisoned`
  call (and already did before calls through function values).
- **Condvar and Semaphore** (std.md 3): runtime records holding a waiter
  list (`bhop_condvar`), and a count and a waiter list (`bhop_sem`), whose
  std/sync methods are intrinsics. `Condvar.wait(m, f)` locks `m` and
  calls `f` on its value; while `f` gives `null`, `bhop_condvar_wait`
  registers on the condvar under the condvar's lock before it releases
  `m` (so a notification after the release is never lost), waits until a
  notification unlinks it or the task is cancelled, then locks `m` again,
  giving `LockError.Cancelled` or `Poisoned` as `lock` does. `notify_one`
  unlinks and wakes the oldest waiter, `notify_all` every one, marking
  each registration notified (`grant`). A notified waiter keeps its
  registration on its own list until it holds `m` again; one that fails
  before it runs `f` (cancelled while it locks `m`, stopped, or on a
  poisoned mutex) passes the notification to the next waiter
  (`cond_pass`, also from `reg_abandon`), so a `notify_one` is not
  spent on a task that never looks at the state (11.3; the extra wake
  is at worst spurious, which std.md 3 allows). A
  semaphore's `acquire` fails at once in cancelled code, else takes a
  permit or waits; `release` hands the permit to the oldest waiter
  (`sem_pass`, like a mutex's hand-over), or adds it to the count when
  none waits (a count that would pass 2^64 - 1 panics). Both are `Send` and are
  shared through `shared` handles; `wait` lends `m`'s contents like `lock`.
- **Atomic[T]**: the operations a `T` lacks (`fetch_add` and
  `fetch_sub` of a `bool` or raw pointer, `fetch_and`, `fetch_or` and
  `fetch_xor` of a float or raw pointer, each also `_with`) are
  `invalid-atomic-operation` in the checker (`atomic_op_ok`, program.c),
  at the call or at the method named as a value; in a generic body a
  type parameter has an operation only when every type its constraint
  admits has it (`T: Float` has no `fetch_and`), so instances never
  need the check. The methods are `kernel fn`s with `self` receivers (11.9,
  so kernel code may call them), generated as the GCC `__atomic_*`
  builtins on the field with the order given (`seq_cst` for the
  plain forms), on every type `invalid-atomic-type` admits. The integer
  `fetch_add` and `fetch_sub` wrap, as the builtins do and as std.md
  (`Atomic`) says. A float `fetch_add` is a compare-exchange
  loop; for `f16` and `bf16`, which are structs of their bits (section
  7), the generic builtins (`__atomic_load`, `__atomic_compare_exchange`)
  work on the bits, so `compare_exchange` compares bits, and the sum is
  computed in `f64` and rounded once. The orders are std's `LoadOrder`,
  `StoreOrder` and `Order` (`bhop_mo_load`, `bhop_mo_store`, `bhop_mo`);
  `compare_exchange` returns `(bool, T)`, whether it stored and the
  value it found, by `__atomic_compare_exchange` on a copy, and its
  failure order follows C++ (`bhop_mo_fail`: `AcqRel` gives `Acquire`,
  `Release` gives `Relaxed`). `i128` and `u128` use the same
  builtins on 16 bytes. Where the target has no instruction for a size
  (16 bytes, since bhopc does not assume `cmpxchg16b`, and 2 bytes on
  some targets), gcc and clang call libatomic, which bhopc always links
  (section 8); it picks an instruction at run time where the CPU has one
  and takes a lock otherwise. The others are single instructions.

### 7.9 `task_local var` and `once let`

A `task_local var` is checked as a module-level `var` that needs no
`unsafe` and holds a plain type (`check.c`), and kernel code cannot use it.
Each task has its own instance, which starts at the initializer's value,
a constant (4.6), or its type's zero value. Code generation defines the
variable as the image of the instances, with that value, in a section
of its own (`BHOP_TLSEC`: `bhop_tlocal` on ELF, `__DATA,__bhop_tlocal` on
macOS), which the linker gathers from every object, so the
offsets are fixed at link time and separate compilation and the cache
need nothing more. A task's block (7.2) gets a copy of the section when
the task starts (`rt_tl_init`; nothing for a program without one), and
an access is `BHOP_TL(x)`: the task's `tl_bias`, the copy's address less
the section's start (`__start_bhop_tlocal`, a weak reference), plus x's
address, three instructions on x86-64. A worker helping with a
`parallel for` has no copy; kernel code cannot name a `task_local var`. A debugger shows the
image, not the running task's instance. Darwin Clang excludes these
immutable initialization images from ASan global instrumentation, which
would otherwise put poisoned redzones inside the section copied as a
byte image. The separately allocated per-task copies and their accesses
remain instrumented.

A `once let` is a state word (new, running, done, poisoned), its owner
and its value. `bhop_once_begin` claims a new one for the reading task, and
returns false for a done one; a reader of a running one waits on that
`once let`'s own waiter list, under its own lock (both in `bhop_once`,
whose all-zero definition is a new one), unless the reader is the computing task or nested
in it through scopes, which is `once-cycle`, since the wait would never
end. Only the scopes the initializer entered count: `bhop_once_begin`
records the owner's innermost scope (`bhop_once.scope`), and `once_cycle`
walks the reader's chain of homes; at the first home that the owner
entered, the read is a cycle unless that scope is on the owner's scope
chain from the recorded one down, that is, entered before the
initializer began. A task spawned before the initializer began, into a
scope that is still open around it, is not waited for by the initializer,
so its read waits (a reader racing the owner's first read of an unrelated
`once let` would otherwise panic or not by timing). The walk is the
reader's nesting depth plus the owner's scope depth, on the slow path
only. `bhop_once_end` marks it done and
wakes its waiters, and no other `once let`'s.

### 7.10 Private-result parallel algorithms and kprint

There is no parallel-loop syntax, outlined KIR loop or runtime chunk executor.
`pkg/par` uses ordinary `scope`, `spawn` and `Task` operations (section 7.2),
without package-specific compiler privileges. Workers read an explicit `Send`
context; callbacks are stored `shared fn` values with task-free captures.

`map` partitions the range into consecutive blocks of 1024 values, admitting at
most 64 block tasks in one scope. Each task builds a private `List[R]`. The
controller consumes its local list of handles in admission order, joins each
block and appends its owned values to the final list. It admits another batch
only after the previous scope ends. There are no writable controller-output slots.
This limits admitted jobs and in-flight block counts, not variable result bytes
or total output size.

`reduce` uses the same admission strategy but returns one private accumulator
per block. Each block folds from init in range order. The controller combines
adjacent results with a binary counter, `[64]?T` of complete tree nodes. A block
combines with finished nodes below it; the incomplete nodes left at the end
combine from the smallest up, each the right child of the next. This implements
the fixed balanced tree, promoting odd nodes unchanged. Neither block partition
nor arithmetic grouping depends on `BHOP_WORKERS`. The range's first two
values supply start, stride and direction. Empty calls invoke no callback.

Failure, cancellation and nested work use ordinary task behavior, including on
one worker. No scheduler-stack kernel callback, parallel-job trap forwarding or
second work-launch protocol remains. `kprint` formats and writes external stderr
immediately from its calling task; there is no deferred ring or dropped-message
report. Output across independent tasks has no specified order. Application
logging instead returns owned records to its controller.

### 7.11 Kernel functions in code generation

A kernel function is generated as an ordinary C function. Its closure
parameters make it a template (12.2): each combination of closures
passed to it gets its own specialization, an instance named by the
closures (test-contract 7.2: `reduce_range[row_sum#1, row_sum#2]`).

- A closure is a `TY_CLOSARG` pseudo-type (`a`: a declaration; `n`: a
  literal's number in it, or `CLOSARG_FN` for a kernel function; `list`:
  the arguments of the declaration's instance, for a literal written in
  an instance), appended to the instance's type arguments after the real
  ones. It is not a type: it has depth 0, and substitution only maps its
  list. A literal's number is its position in source order among the
  literals of its declaration, from 1 (`fn_lit_number`, `decorate.c`);
  a decorator's wrapper of the written body is `#0`, so the decorated
  body is `guard[f32, at#0]`. Names follow test-contract 7.2
  (`name_into`).
- The checker (`check_call_to`) records each call of a kernel function
  with non-`mut` closure parameters (`kernel_specializes`), and
  `kernel_spec_finish` computes its closures when every closure argument
  is known (`closure_of`: a literal, a non-generic kernel function, or a
  closure parameter of an enclosing specialization, which forwards the
  closure that specialization was given). A non-generic callee's
  specialization is enqueued as an instance, with the closures as its
  arguments; a generic callee's closures are appended to the type
  arguments its instance is enqueued with (`generic_finish`). A call
  whose closures are not all known uses the unspecialized instance.
- The specialization is checked and lowered from the kernel function's
  body with each closure parameter bound (`CheckedBody.args` holds the
  closures after the type arguments). A call of a bound parameter
  (`bound_closure` in `lower.c`, `KRF_BOUND`) calls the bound code by
  name: the literal's closure instance (`fn_ref`) or the kernel
  function's trampoline (`tramp_ref`), with the closure value still
  passed for its environment.
- A literal's closure instance is keyed by its declaration's instance and
  its number (`kir_closure_ref`), and is owned by the unit of that
  instance (`inst_owner`), which lowers it with its declaration: a
  specialization in another unit declares it extern, with the signature
  taken from its `fn` type (`fn_sig`). Editing the literal therefore
  regenerates its own declaration and the specializations that received
  it (section 9.8); editing a decorated body regenerates the function and
  its decorator's specialization, and nothing that calls it, since the
  check interface of a decorated function leaves out the written body
  (`written_body` in `incr_unit.c`) as it does any other's.
- The instance graph is finite because the depth of specializations is at
  most 16 (section 7.12).

### 7.12 Kernel checks

The walk has no fixed caps: `kw_place` keeps the steps of a place in a
growable array (a place 300 fields deep is checked as one 3 deep), and
`kernel_type` follows view structs with a stack of the ones being
checked (one met again is compatible as far as that path goes) instead
of a depth limit, memoized per type in `Program.kernel_types`. The walk's
own recursion guard (`KW.depth` up to 200000, and `stack_deep()`,
section 1) reports `nesting-too-deep` rather than skipping a subtree;
binary chains are walked iteratively (`KW.spine`), in the order the
recursion took, so a 5000-term sum in kernel code is no nesting. A member that is not a place (a method or variant member) is
walked through its children: before, `kw_place` handed it back to
`kw_expr` and the two recursed into each other until the guard cut
them off, silently, after 2000 frames per such member.

`check_kernel.c` runs once per body at the end of `checker_finish`, over
the syntax tree with the checker's final types (never for instances,
which repeat their generic's body). Kernel regions are a `kernel fn`'s
body and every function literal passed to a
closure parameter of a kernel function. In a region:

- `non-kernel-type`: a value of a type that is not kernel-compatible
  (`kernel_type`: plain types, slices, views, borrows, arrays, optionals,
  tuples of them, `fn` types of them, `view struct`s of them, and
  never `str`, `ref`, `shared`, `dyn`, owned
  containers, `Error` or `Formatter`), or a call of `new` or `share`.
  Reported once per statement, at the statement. A kernel function's
  signature is reported once at the function, and its bad parameters'
  uses are not reported again. A string literal first argument of
  `kprint`, `panic` or `assert` is allowed. A synchronous kernel literal
  can read an enclosing collection as a read slice (element reads and `len`).
- `non-kernel-call`: a call of a function that is not a kernel function,
  when its result type would be allowed. Kernel functions are those
  declared `kernel fn`, the predeclared
  functions whose types are kernel-compatible (`len`, the methods of
  ranges, `all`, `any`, `blend`, `panic`, `assert`, `kprint`), and
  calls of a closure parameter or of a let-bound literal or kernel
  function.
- `non-kernel-operation`: `defer`, `unsafe`, `select`, `scope`, `spawn`,
  a blocking operation of the standard library (`blocking_fn`:
  `Task.join`, and a std function whose error type conforms to `Cancel`,
  such as `time.sleep`; 11.1, 11.3), and
  module-level `var`, `task_local var` and `once let`, at each form or
  access. It takes precedence: the statement's `non-kernel-call` and
  `non-kernel-type` reports are kept in `KW.pending` until the statement
  ends (`subset_err`) and dropped when it has an operation, so
  `time.sleep(d);`, `spawn (s) f();` or a `select` is reported once. A nested statement (an arm's body) keeps
  its own reports.
- `kernel-closure-unknown`: a closure argument for a closure parameter
  of a kernel function that is neither a function literal, the name of a
  kernel function, nor a `let` local bound to one of these (such as an
  ordinary function's closure parameter, a `let` bound to it, or a `var`
  local, which may hold another closure by the call), in kernel code also
  a closure parameter of the enclosing kernel function. A `let` bound literal of code that
  is not kernel code is walked again as kernel code at its first pass
  (`lit_kernel`), with its reports on its own `let` statement.
- `kernel-error-union`: a kernel function returning `T ! E`.
- `kernel-closure-mutable-capture`: a literal passed to a kernel
  function (directly or let-bound) that writes a capture; the writes
  are recorded per literal and reported at each write once.

Kernel code uses *field paths* (12.2), not whole variables: `kw_place`
splits a place into its root local, the field path from it (`chain_path`:
fields of structs and payloads and elements of tuples held directly, with
no dereference or coercion of the base), and the steps after it. The
type check applies to the path's type (a container of the enclosing code
is read as a slice, as a local one is), and the steps of the path are not
checked one by one, so `self.xs[i]` is valid for a `self` whose type holds
a `str`. `len` of a container at a field path reads only its length
(`enclosing_path_container`). Field paths are typed directly; storage-part keys
and cross-iteration overlap analysis no longer exist. A literal keeps only its
captured write sites (`LitSum.writes`), reported once when passed to a kernel
function. No captured-read/iteration-part summaries remain.

Recursion and specializations are whole-program properties. The walk
records `KernelEdge{from, to, file, at, flags, args, nargs}` in
`Program.kernel_edges`: `KE_CALL` (a call of a kernel function), `KE_PASS`
(a kernel function passed as a closure by name; a function literal is
part of the function it is written in, so passing one is no edge, and
the calls in its body are that function's) and `KE_SPEC` (a call that
specializes a kernel function for the closures it passes). A `KE_SPEC`
edge has, in `Program.kernel_cargs`, what it passes to each closure
parameter (`KernelCArg`): a kernel function by name, directly or
through a `let` bound to its name; closure parameter j of the caller; a
function literal, by its number in the caller (`fn_lit_number`), which
*depends* on the caller's specialization when its body names a closure
parameter of the caller or a `let` local bound to a literal (both from
outside it); or something not known. `kernel_graph_check`, after every
body is checked, finds the cycles among kernel functions over CALL and
PASS edges with an iterative Tarjan and reports `kernel-recursion` at
each edge inside a cyclic component (so recursion through closures is
found too).

Then `kernel_spz_check` follows the rules of the Lean model
(`compiler/BunnyHopper/Sema/Kernel/Spz.lean`, `spzCheck`), over the live
SPEC edges: those of and to functions on no cycle, with as many
closures as the callee has closure parameters, all known. It visits the
functions in topological order (Kahn's) and computes each one's
specializations and depths from its incoming edges, all of whose
callers are done. A function no live edge reaches is compiled once, as
itself: one specialization, its own closure parameters, at depth 0. An
edge whose closures do not depend on the caller's specialization makes
one specialization and depth 1; any other makes the distinct lists of
closures it passes in the caller's specializations, and one level
deeper than each of the caller's depths. Closures and lists of them
are interned in a hash-consed table (`SpzTab`), so equal ones have one
number, and per-edge and per-function stamps drop repeats. A dependent
edge from a kernel function at depth 16 is
`kernel-specialization-too-deep`, and one that makes more than 256 is
`kernel-specialization-too-many` at its call. Its callee then keeps no
specializations, nor does a kernel function passed by name (calls not
seen may specialize it): the dependent calls of such a function make
none known and are not reported. So a function has at most 256
specializations per call of it, depths are a set capped at 17 (a bit
mask), and the work is that of the edges times at most 256: no more
than the specialized bodies the program compiles to.

The build cache keeps a unit's kernel edges with its record and replays
them for a cached unit (section 9.6; ends and sites named by module, key and member-relative node; the
kernel functions a call passes by name by module and key, literals by
their number). An edge whose end, or a kernel function it passes, has
no identity makes the unit uncacheable. A module whose bodies have
`KE_SPEC` edges keeps no summary, so it is never left unchecked
(section 9.7): the specializations computed over the whole program may
be reported at one of its edges.

### 7.13 Costs

Compile time: the task checks are a constant amount of work per
`scope`, `spawn` and `select`; the kernel walk visits each node of a
body once; the graph passes are linear in the edges, the count of
specializations 256 times over, and the cache stores one record entry
per edge. Literal numbers are computed once per
declaration (n log n in its literals) and found by binary search; a
specialization is one more instance, checked and lowered like any other;
a module that specializes
kernel functions is always loaded fully, never from stubs.

Run time: a spawn is a record and a stack from its worker's free lists,
an argument copy into the record and an exchange into its worker's
slot, taking its scope's lock and, when the slot held a task, its
queue's, and no system call in the common case; a spawn and
finish of an empty task is under 1 µs from a task or from `main`, at
every worker count measured (docs/scheduler-plan.md step 7); a send, receive or lock that does not
block is one acquisition of its object's lock, and a join of a finished
task an atomic load. Tasks that share no object share no lock, so
independent pairs of tasks scale with the workers. A blocked task costs
no CPU. Cancellation walks the affected scope's
subtree (linear in its tasks and scopes, not in the program's), and
each woken task re-checks its scope chain (linear in its depth). A
`select` is linear in its operations, plus the sort of its locks
(n log n). Private-result algorithms pay ordinary task admission/join costs per
block, plus allocation and movement of owned map results. `kprint` pays formatting
and immediate external output costs. A change to a waited-for object
wakes only the waiters it concerns: a channel completes one counterpart
directly, and its scan for one passes only over the registrations of
selects already completed but not yet woken; a mutex's or a semaphore's
release wakes one waiter; a close, a task's completion and the end of a
`once let` wake that object's waiters, each of which then completes.

Per-task state behind the task pointer (section 7.2) costs one more
load in the stack check of every function, the limit's after the
slot's, and an access of `bhop_cleanup_depth` and the others one more
load each. Its cost lies less in the load than in what the C compiler
does around it: with the two loads as separate statements (or the
first `volatile`), gcc -O1 judged small functions such as
`StringBuilder.push` too large to inline, and json_bench's encoding
cells took 17% to 62% longer; `bhop_ts_limit` makes both loads one `asm
inline` statement. Measured on json_bench (2026-11-01, gcc 15 -O1, CPU
3, two runs each, runs within 0.3% of each other), against the
thread-local variables: the cells moved by -2% to +4% (strings typed
decode 2.31 ms to 2.40, strings encoding 0.80 to 0.82, numbers dynamic
encoding 1.48 to 1.45). Keeping the limit in a thread-local slot of the
worker that a switch rewrites, as Go keeps it in `g`, read by one asm
load, moved them by -2% to +1.3%. A recursive `fib(40)` (3·10^8 calls)
is as fast under clang either way, but under gcc it moves by up to 35%
with the code's layout alone: the task pointer costs 34% at -O1 and the
worker's slot nothing, and at -O2 they cost 37% and 29%. The tasks as
fibers (section 7.2) took the worker's slot: json_bench's cells moved by
-4.2% to +1.6% against thread-per-task (the same settings, one run
each; strings typed decode 2.39 ms to 2.29, records typed decode 2.97
to 3.02).

Tasks as fibers, measured 2026-11-01 (gcc 15 -O1, 8 CPUs by `taskset`,
24 online), against one thread per task. Spawning an empty task and
waiting for it in a scope, one at a time, took 10.7 µs from `main` and
from a task; it takes 1.2 µs from `main`, whose wait blocks the thread,
and 0.94 µs from a task (0.71 µs with `BHOP_WORKERS=1`, where nothing
crosses threads). Spawning 1000 and then waiting for them took 6.5 µs a
task, and takes 1.5 to 1.6 µs. Before the workers looked again before
sleeping, every spawn woke a sleeping worker, a system call, and a spawn
from a task took 3.7 µs. Blocked tasks (tests/scale/blocked_tasks.py,
each task blocked in a `recv`) cost 10.3 KB each as threads (125.6 MiB
peak at 12,500) and 4.9 KiB as fibers: 61.8 MiB at 12,500, 121.7 MiB at
25,000, 241.1 MiB at 50,000, and 957 MiB at 200,000, in 1.7 s. A stack
not cached costs an `mmap`, an `mprotect`, its first pages' faults and a
`munmap`, about 6 µs; the cache of 1024 keeps that off the common path.

The mark of a C call (section 7.2), measured 2026-11-01 (the same
settings): a loop calling a trivial imported C function (a `static
inline` of the header, or `labs`) took 0.40 and 0.49 ns a call, and
takes 1.05 and 1.09 ns; in plain C the wrapper went from 0.27 to 0.66 ns
whether the marks are two increments, one load and two stores, or two
constant stores, so the cost is the extra stores and load, not their
dependency. A spawn and wait from a task moved from 0.91 to 0.93 µs
(0.70 to 0.72 with one worker), within the runs' spread. With one
worker, a task queued behind one that blocks in C (`usleep` of 30 ms)
used to wait the 30 ms; it starts 90 µs after the block began on
average back to back (worst 170 µs), 140 µs after an idle spell of the
monitor (worst 200 µs): the monitor first sees the call at its next
tick, which with the wake's latency comes every 30 to 37 µs, hands the
slot off at the tick 20 µs after that, in 5 to 8 µs (the `membarrier`
and a spare's wake), and the spare's thread then wakes. json_bench's cells moved
by -1.8% to +0.3% (gcc -O1, CPU 3, against the previous commit), within
noise: its calls into the C library are few against its work.

Preemption at function entry (section 7.2), measured 2026-11-01 (gcc
15 and clang 21, CPU 3, against the previous commit). With one worker, a
task that becomes ready behind one computing `fib` in a loop starts
7.7 ms later on average (worst 8.0 ms; the busy task had run about 3 ms
when the other was spawned), the slice and up to a look of the monitor;
before, it waited for the computation to end. A spawn and wait from a
task is unchanged (0.73 µs with one worker, 0.94 to 1.14 µs with eight,
both before and after). A recursive `fib(35)`, built with the code
shifted by 0, 16, 32 and 48 bytes to average out its placement, took
(µs) 30330 37981 33433 30264 and takes 31608 39599 32897 30311 at gcc
-O1, 27188 34986 31047 27224 and 23413 23419 23416 23412 at gcc -O2,
27460 40036 30783 27218 and 27222 39997 30406 27128 at clang -O1, and
27213 39995 30858 27137 and 31981 30791 27438 31986 at clang -O2:
placement moves it by up to 47%, the change by no more within it.
json_bench's decoding cells moved by -3.6% to +3.0%, but its encoding
cells by +2.2% to +7.8% (records typed encode 1.357 ms to 1.464, numbers
dynamic encode 1.505 to 1.588; two runs each within 1%). That cost is
the stack checks of inlined callees that gcc and clang dropped before
and keep now (write_escape keeps 31 of its checks against 5; the
program's text grew 6%): a slow path that returns joins the fast one,
so the compiler no longer knows after a check that the frame is above
the limit. A loop around the check, a re-assertion after the call, an
`asm goto` back to the check, a cold label and a zero branch probability
kept them all the same in both compilers. Keeping the slow path's
operands out of the hot code (the constants after the call) took the
decoding cells from -0.6% to +5.0% to the figures above; a plain call,
which costs the caller its registers, cost encoding 23% to 68%.

Leaf functions without a check (section 7.2), measured 2026-11-01 (gcc
15 -O1, CPU 3, three runs each, against the commit before preemption and
the one with it, built side by side). Of the 1105 std functions
json_bench's build writes, 186 lose their check, none for its frame;
the program's checks fall from 1763 to 1350 and its text from 986 to
953 KB, half of what preemption added. But the hot encoding paths are
not leaves: `write_escape` keeps all 31 of its checks, those of
`StringBuilder.push`, `append` and `List.extend_from`, inlined, each of
which calls `List.grow`. Against the commit before preemption the cells
moved by +5.3%, +5.4%, +5.7%, +6.2% and +5.7% with it (numbers typed,
numbers dynamic, strings typed, strings dynamic and records typed
encode) and move by +2.6%, +2.6%, +7.1%, +8.2% and +11.4% now; the
decoding cells moved by -0.3% to +14.6% and move by -2.6% to +7.4%
(strings typed decode 2.306 ms, 2.642, 2.476). A second session of two
runs each agreed within 1.5 points. The checks on the strings and
records encoding paths did not change, so their moves are most likely
the code's placement, not measured here by shifting it.

Merged checks (section 7.2: one asm statement whose text is the same
at every small frame, the location from the line table), measured
2026-11-01 (gcc 15 -O1, CPU 3; the commit before preemption, the one
with leaves, this one, and this one without the leaf rule, built side by
side, each with its code shifted by 0, 16, 32 and 48 bytes, two runs at
each shift, the best of the two, then the geometric mean over the
shifts). json_bench's checks fall from 876 to 714 (894 before
preemption; 896 without the leaf rule) and its text from 498 to 477 KB
(478 before preemption, 487 without leaves); `write_quoted`, into which
`write_escape` is inlined, keeps 8 of its 44 (11 before preemption).
Against the commit before preemption, every cell is faster: decoding
by 2.1% to 7.2%, encoding by 0.7% to 6.9% (numbers typed, numbers
dynamic, strings typed, strings dynamic and records typed encode -3.0%,
-3.1%, -3.9%, -3.7%, -0.7%, against +3.0%, +3.3%, +6.7%, +6.8%, +8.5%
with leaves alone; records typed decode 2.991 ms to 2.775); the shifts
alone moved a cell by up to 17% (strings typed decode), most by under
3%. Without the leaf rule the cells are 1.1 to 3.0 points slower than
with it in seven of the twelve (strings dynamic and typed encode -0.8%
and -0.9% against -3.7% and -3.9%), 0.2 to 0.6 in three, the same in
one, and 1.3 points faster in records typed encode, so the rule stays. A recursive `fib(35)`, shifted the same way, took (µs, before
preemption, with leaves, now) 34526, 33696 and 32812 on average at gcc
-O1, 32045, 20778 and 20942 at gcc -O2, 32481, 32579 and 31525 at clang
-O1, and 32483, 32391 and 31396 at clang -O2, within its placement's
spread of up to 40%. Before, the slow path read the location from
operands after the call; now an overflow's report reads the line table
from the file, a pass over it, which only an overflow pays.

Waits for descriptors (section 7.2), measured 2026-11-01 (8 processors,
`taskset -c 0-7`): a round trip of one byte through `cat`, a write to
its input and a read of its output, took 3.0 µs from `main` and 3.1 µs
from a task with blocking pipes, and takes 5.3 to 6.7 µs from `main` and
3.4 to 4.3 µs from a task, with one worker or four. A wait that would
block costs an `EAGAIN`, an `epoll_ctl` to add and one to remove, the
poller's `epoll_wait` and, for the main task, the wake of its thread.
Two spins cost far more than these: a worker that looked again for a
few microseconds before polling made the round trip 137 µs with one
worker, since the pause instruction takes about 140 cycles here and
the event waited out the whole spin, and the main task's park
spinning before it blocked made it 18 to 28 µs; neither spins now while waits
are registered. A spawn and wait from a task is unchanged, 0.89 to
0.99 µs, and json_bench's cells moved by -0.7% to
+1.3%, except the two string decodes, +3.7% and +8.8%: their functions
are the same instructions placed 160 bytes later, since std/os grew, so
their loops sit differently against 64-byte lines; with the new runtime
and the old std they moved +1.3%.

glibc gives each thread an arena of its own and raises the size from
which it maps a block whenever a mapped block is freed, so each arena
then keeps a freed large block resident; with tasks moving among 24
workers, a test that frees a 16 MiB list per task peaked at 400 MiB
instead of 20. The runtime fixes the threshold at 1 MiB (`mallopt` in
`rt_workers_start`), so large blocks stay mapped and go back to the
system when freed.

Abandonment (section 7.6) walks frames and initialized owned values
only after a stop, retaining rather than sweeping their heap. ASan
builds also snapshot values actively being destroyed. What every
program pays is the frame cells and `-fexceptions`. The mechanism was
chosen over a registry of frames that generated code would push and pop
(a store and a load per call) and over per-task allocation chunks (which
free no frame's owned values) after a spike: a forced unwind through
cleanups of a thread's frames, ending in a `longjmp`, freed everything
under gcc 15 and clang 21, plain and under AddressSanitizer and
ThreadSanitizer, also through a `-fno-exceptions` trap function; a
function holding two `List`s around two calls cost 7.0 ns per call with
the cleanup against 7.1 without and 8.5 with a registry (gcc; clang 7.0,
6.2, 7.7). Only long bodies and bodies of many owners use such a
registry (frame records), where the store and load are negligible next
to the body. Measured in bhopc (best user time of 5 runs, gcc -O1 unless noted;
"records" is the first design, a record of addresses per frame):

| Benchmark | Before reclamation | Records | Cells |
|---|---|---|---|
| c1: a body owning two `List`s calling two others, 10^8 calls | 0.42 s | 0.82 | 0.43 |
| c3 (4·10^8 iterations): calls returning owned values | 0.92 | 5.47 | 0.93 |
| c3, clang | 0.70 | | 0.69 |
| c3, gcc -O2 | 0.54 | 3.24 | 0.52 |
| c1, clang | 0.24 | | 0.23 |
| c1, gcc -O2 | 0.31 | | 0.35 |
| c3 (10^8 iterations), c2, c4, calls, p_mid | 0.11, 0.18, 0.13, 0.56, 0.42 | | 0.11, 0.13, 0.13, 0.56, 0.42 |
| c5, rec (recursion owning a `List` and a `str`) | 1.45, 1.59 | | 0.90, 1.24 |

- `-fexceptions` alone changes no run time measurably and adds about
  0.7% to the size of an executable (its unwind tables).
- The cells cost a test of each flag and of `bhop_reaping` at an exit,
  which mostly folds since the flags are cleared before `return`, and
  their landing pads; some programs got faster than before
  reclamation, from the flag clearing and the spelled-out null buffers
  of string constants.
- Compile time: the scale suite (52 generators) took 14m35s of user
  time against 13m52s before reclamation, 5% more, all within their
  bounds; the generators' builds summed 289 s against 274 s. The cost is
  in long bodies and their records (the record's defines, the table of
  `kfs_`, the wrappers its table names): reach_calls 24.9 s to 27.7,
  shared_deep 9.1 to 10.9, cleanup_owned 8.8 to 10.1, ref_last_use 13.4
  to 14.3. Before free glue became drop glue (`free_pure`) and `kfs_` a
  table, the suite took 16m02s.
- The cleanups are emitted only where a flag may be set at a call or
  check that may unwind (`frame_needed`), and the stack check comes
  before them, so leaf functions and most functions without owners pay
  nothing.

### 7.14 Files, streams and processes (std/io, std/fs, std/os)

The std APIs of std.md 4 and 6 are BunnyHopper. std/fs and std/os reach libc
through `extern fn` declarations (13.4) and a `shim.c` next to their
files, which includes the libc headers and defines functions for what
`extern fn` cannot declare (`errno` values, `environ`, a `dirent`'s
name, the start of a child process); they return 0 or an errno value. Each `.c` file of a loaded std
module is compiled and linked with the program (section 8); std/io has
none. std/fs/path is text only.

- **Blocking.** Reads and writes of the pipes std creates and of the
  standard streams wait for readiness in the runtime (7.2, "I/O
  readiness"), so they suspend only their task and are cancellation
  points (std.md 4.3): in cancelled code they fail at once, and a
  cancellation that comes while one waits ends it with `Cancelled`.
  std makes its end of each pipe `O_NONBLOCK` (`bhop_set_nonblock`) and
  reads and writes it with `bhop_fd_read` and `bhop_fd_write`, which try
  the call and wait when it would block. The standard streams are
  inherited and keep their mode, which other processes share. A read
  waits until the stream looks ready (`poll` with no timeout first, then
  a wait), then makes the call as it is, which may block still if
  another reader took the data meanwhile, as a C call the monitor hands
  off. A write of standard output or error (`bhop_stream_write`) never
  gives a stream that can be full more than fits: to a pipe, socket or
  terminal it is `pwritev2` with `RWF_NOWAIT` on Linux, which writes
  what fits as a non-blocking descriptor does, waiting on `EAGAIN`;
  where that is `EOPNOTSUPP` (a terminal, a kernel older than pipes'
  support) or missing, a wait until the stream looks ready, then at most
  `PIPE_BUF` bytes, which a pipe that polls writable takes at once.
  What the stream is is found once per stream (`stream_way`, `fstat`);
  a regular file, a block device and a character device other than a
  terminal (`/dev/null`) are written as they are, with no poll. Every other
  system call is a C call (7.2): one that blocks hands its worker's
  other tasks to another thread, so it blocks only its task, but it is
  not a cancellation point while it runs. Known deviation from spec 11.3:
  reads and writes of regular files and the file system calls, which
  have no readiness; io_uring is the way to make them cancellable.
- **Partial writes.** A drain of a pipe or a standard stream writes
  what fits and returns the count, waiting only until something can be
  written; a cancellation that comes while it waits, before anything
  was written, fails the drain, and the bytes already written by earlier
  drains stay written. So `Writer.write`, whose call passes its bytes
  in one drain when the buffer is empty and they fill it, returns the
  count of a short drain and reports the error at the next call
  (std.md 4.3). A `Writer` counts the bytes it has drained (`passed`);
  a failing `write`, `write_all`, `splat`, `print` or `flush` sets
  `IoError.written` to what it drained since it began, its buffer's
  earlier bytes included. A drain of the buffer that fails keeps the
  bytes not drained at the buffer's front, so a later flush sends them
  and what reached the sink is always a prefix of what the `Writer`
  took. `File.write_all` sets `written` to the bytes before the failing
  write(2).
- **Sources and buffers.** A `Source` fills the spare capacity of a
  `List[u8]`, up to `List.capacity()`, which is public (std.md 4.1):
  `List.spare()` (`[]mut T` past the end) and
  `List.grow_len(n)` are private methods of the prelude, which the std
  modules see (`private_method_visible`, section 5.6, a bootstrap-only
  rule); they also share
  `IoError.of` and `IoError.os` (std/io, an error with a path, the
  kind of an errno from `bhop_io_kind`) and `fs.File.from_fd`/`fd_of`.
  A `Reader` keeps the unconsumed bytes at `buf[start..]` and moves them
  to the front before a refill; its capacity never grows, so what does
  not fit is `TooLarge`. A `Writer` drains through `Sink.drain` with one
  part; it requires `S: Sink + Storable` (std.md 4.1): a `mut`
  receiver of a type parameter whose interface has a method taking a
  slice of slices may lend borrows into it (spec 7.5), which `Storable`
  rules out.
- **Sorting.** std/sort is one stable merge sort (insertion-sorted runs
  of 16, then bottom-up merges), O(n log n) comparisons in the worst
  case, of a `List[usize]` of indices compared through the elements they
  name; the elements are then put in that order by following the cycles
  of the permutation with `slice_swap`, an intrinsic that exchanges two
  elements bitwise. No element is copied, moved out or destroyed while
  the comparison runs, so a slice of owned values sorts as one of numbers
  does, and `sort` and `stable_sort` are the same function.
- **Logging.** pkg/log (std.md 10) is BunnyHopper. A `Logger` is a name,
  its context fields and a `shared Core` holding the level (an
  `Atomic[u8]`) and the routes; `with`, `named` and `at` copy the core
  reference, so `set_level` reaches every derived logger. A disabled
  level returns before the message is formatted or a field encoded. A
  field value is turned into a `log.Value` by `to_value`, an `Encoder`
  that builds the value on a stack of frames: a record becomes a `Map`
  of its fields, a unit variant its name, a payload variant a one-entry
  `Map`. `Text` and `JsonLines` hold their sink in a `Mutex`, so one
  record is one write of one line; they require `S: Send` beside
  std.md's `Sink + Storable`, which the `Mutex` needs. Backends run in a
  `defer`, as cleanup code, so a cancelled task still logs. The default
  logger is a `once let` `shared Mutex[shared Logger]`; `Stdin`,
  `Stdout`, `Stderr` and `File` list `Send`, so a backend holding one
  crosses tasks.
- **Standard streams.** `io.stdin()`, `stdout()` and `stderr()` read and
  write through the intrinsics `stream_read`, `stream_write` and
  `stream_flush` (`bhop_stream_*`), the last two under the lock
  `io.print` takes, a write after flushing what `print` buffered, so
  output keeps its order; a write is one write(2) of the descriptor,
  a flush `fflush` of the C stream. `print`, `eprint` and `flush` are
  not cancelled (std.md 4.4) and stay C calls through stdio. Dropping a
  handle closes nothing. `io.print` and `kprint` have no error result, so
  on `EPIPE` the runtime (`rt_out_failed`) puts back `SIGPIPE`'s default
  disposition, unblocks it in the calling thread and raises it, ending
  the process at once with no cleanup (std.md 4.4); their other write
  errors are ignored. Standard output keeps C's buffering (line-buffered
  to a terminal, fully buffered otherwise); `rt_out_write` writes the
  buffer before a `print` that does not fit in what is left of it
  (`__fpending`, `__fbufsize`), so stdio never splits one print across
  two writes. Standard output is flushed before anything goes to
  standard error (`eprint`, `kprint`, a panic's or `main`'s error
  report, a write to fd 2), before a read of fd 0, at exit, and by
  `io.flush` (`bhop_io_flush`).
- **`IoError`'s format** is hand-written in io.bhop; its OS message
  comes from `bhop_os_message` (`strerror_r`, first letter lowercased).
- **Files.** `File` holds a descriptor, -1 once `close` has taken it,
  the path it was opened with (null from `from_fd`) for `path()` and
  errors, and its access mode, so a read of a write-only file or a write
  of a read-only one is `InvalidInput` before any system call;
  every descriptor std opens is `O_CLOEXEC`, so a child started by
  another task inherits none. A path crosses to C as a copy with a NUL
  (`c_path`); one holding a NUL is `InvalidInput`. `read` sizes its list
  from `fstat`. `read_dir` and `remove_dir_all` use `opendir`/`readdir`,
  a `d_type` of `DT_UNKNOWN` falling back to `fstatat` on the stream's
  descriptor; `remove_dir_all` opens each level relative to the one
  above (`openat` with `O_NOFOLLOW`, `fdopendir`, `unlinkat`), so it never
  follows a link, works on the bytes of names, and removes a symbolic
  link given as its path. `Metadata` keeps `st_mtim` (`st_mtimespec` on
  macOS) in nanoseconds for `modified`. `send_to` fast paths are not
  implemented.
- **`fs.Dir`** (`dir.bhop`) holds a directory descriptor. Each method
  resolves its path one component at a time (`resolve`): every directory
  on the way is opened relative to the one before with `O_DIRECTORY`,
  `O_NOFOLLOW` and `O_PATH` (where there is one), so the kernel follows
  neither a link nor a `..`; a `..` closes the innermost and returns to
  the one before, and is `PermissionDenied` when there is none, as is an
  absolute path. A link (`ELOOP`, `ENOTDIR` or `EMLINK` from the open,
  or `readlinkat` of a last component that is followed) is read and its
  target pushed in its place, resolved the same way, so an absolute or
  escaping target fails too; 40 links at most, then `ELOOP`. The last
  component is acted on relative to its directory, never following a
  link (`O_NOFOLLOW`, `AT_SYMLINK_NOFOLLOW`, `unlinkat`, `renameat`), so
  a link swapped in after the check fails the call rather than escaping.
  This is the portable form of `openat2`'s `RESOLVE_BENEATH`, which is
  not used: one path walk on every system. Listing entries carry names,
  not descriptors. `Dir.entry_metadata` uses `fstatat` with
  `AT_SYMLINK_NOFOLLOW` on the explicitly supplied directory handle.
  `canonical` reads the path of an `O_PATH` descriptor (`/proc/self/fd`, or `F_GETPATH` on
  macOS), so it is an absolute path of the whole file system.
- **Processes.** `Command.start` builds `argv` and, when `env` changed
  something, `envp` (the startup environment less the changed names,
  then the changes, the last for a name winning), and calls
  `posix_spawnp`, which runs no code of this process in the child, so it
  is safe in a process of many threads. File actions connect the streams:
  `/dev/null`, a `dup2` of a file (a `Stdio.File` is duplicated with
  `F_DUPFD_CLOEXEC` when it is set, since `stdin(s: Stdio)` borrows `s`),
  or one end of a `pipe2(O_CLOEXEC)`; `dir` is
  `posix_spawn_file_actions_addchdir_np`, and a relative program path
  holding `/` is first made absolute against this process's directory,
  as std.md says it is relative to it. The child starts with an empty
  signal mask and every signal at its default disposition
  (`POSIX_SPAWN_SETSIGDEF` with a full set), since the runtime's `main`
  ignores `SIGPIPE` so that a write to a closed pipe is `BrokenPipe`
  (std.md 4.3). Exec failures come back from
  `posix_spawnp` as errno values (`ENOENT`, `EACCES`). Standard output
  is flushed first, so what `io.print` wrote comes before the child's.
- **Waiting.** `bhop_child_watch` opens a pidfd for the child
  (`pidfd_open`, Linux 5.3), which becomes readable when the child ends;
  on macOS the poll waits with `EVFILT_PROC` on the pid (untested).
  `Child.wait` checks its code's cancellation first, then reaps the
  child with `waitpid(WNOHANG)` under the child's lock, else waits for the
  pidfd and tries again, so it suspends only its task and no thread
  waits per child. A cancelled wait, in code already cancelled
  included, kills the child and reaps nothing: a later wait outside the
  cancelled code reaps it and returns its status, killed by `SIGKILL`
  (std.md 6). Reaping under the lock that `kill` takes means a kill never
  reaches a reused pid. Where `pidfd_open` fails (`ENOSYS` before
  Linux 5.3), `start` kills and reaps the child at once and fails with
  a `Spawn` error whose detail names the requirement: there is no other
  way to wait for it as a cancellable operation. A `Child` that is
  dropped without a wait leaves the child running; its pidfd is
  registered with the poll and a call of the poller reaps it when it
  ends (`child_orphan`); only if that cannot be registered does a thread
  wait for it. `output` waits for both pipes with `bhop_wait_fds`, reads
  whichever is ready, then waits for the child. Cancelled, in its reads
  or its wait, it kills the child and reaps it (`bhop_child_end`: a
  blocking `waitid` with `WNOWAIT` as a C call, then the reap under
  the child's lock), and fails with op `Wait`; in cancelled code it checks
  first and starts no child (std.md 6).
- **Arguments, environment, exit.** `main` keeps `argc` and `argv`
  (`bhop_argc`, `bhop_argv`); `os.args()` makes the list on each call.
  `os.env` is `getenv` (the environment is never changed, std.md 6), a
  value that is not UTF-8 being treated as unset. `os.exit` is
  `bhop_os_exit`: it takes the output lock for good, flushes and
  `_exit`s, so no other task's output follows and nothing else runs.

### 7.15 std/math and the fixed-width integer helpers

std/math (std.md 13) is a file of `kernel pure` intrinsics, so kernels
and contracts call them. `emit_math` in cgen gives their bodies:
`sqrt`, `fma`, `floor`, `ceil`, `trunc` and `round` are the C builtins
(`__builtin_sqrt[f]` and so on), which the C compiler turns into the
hardware instruction, correctly rounded; `-ffp-contract=off` stops
only implicit contraction, not an explicit `fma`. `f16` and `bf16` go
through `f64`, which is exact for these operations except `fma`, which
uses `bhop_fma_odd` (round to odd in `f64`, then to the half type, so it
is rounded once). Float `min`/`max` are IEEE minimum/maximum: NaN wins
and -0 is below +0. Float `abs` clears the sign bit in the representation,
including for NaNs: f32/f64 use memcpy to an unsigned integer, mask the
sign, and copy back; halves mask their stored bits directly. It does not
use C fabs, whose NaN folding can leave a negative sign on GCC when an
operation producing a NaN is visible in the same translation unit. This
keeps scratch and cached builds consistent with std.md 13.2.
`checked_*` are `__builtin_*_overflow`, and `truncate` a C cast.

`truncate[T](x)` and `try_as[T](x)` take one written type argument, the
target; the checker (`check_target_call`) infers `X` from the argument,
and `try_as` requires `x as T` to be a valid conversion. A direct call
of `try_as` is lowered in place (`lower_try_as`) as the cast `KC_TRY`,
whose result is `?T`: cgen emits the checks of `as`, with each failed
check going to null instead of a panic, then T's `where` predicate if
any. `math.abs` of a signed minimum, and `encoding.put_le` and friends
on a short slice, are checked at the call (`abs_check`, `endian_check`
in lower.c), so the panic names the caller's line. `T.MIN` and `T.MAX`
(spec 3.2) are constants of the checker (`P_INT_LIMIT`).

## 8. Driver

`bhopc build` writes the C to a temporary directory and runs
`$CC` (default `cc`, may contain arguments) with
`-O<level> -g -w -fno-strict-aliasing -fexceptions -ffp-contract=off
-fno-delete-null-pointer-checks -fno-stack-protector
-fno-omit-frame-pointer -mno-omit-leaf-frame-pointer` (`-fexceptions`
for the frame records of section 7.6, frame pointers for profilers,
section 6.1; the level below) and gcc's
`-Wno-` options for its access warnings (`-Wno-free-nonheap-object`,
`-Wno-array-bounds` and the others in `cc_command`; section 6 says why)
and `--param=ggc-min-expand=30`, so that gcc collects garbage when its
heap has grown by 30% rather than doubled: its peak memory then follows
the live data instead of jumping by up to twice it (clang ignores it).
The C backend uses C11 for generated programs, incremental translation
units, the runtime, and compiler probes. Compile-time optimization work
belongs in the native backend.

The driver compiles the generated file with the runtime include path.
It emits assembly with `-S`, rewrites it for `.bhop` columns and symbol
names, and assembles it with `$CC -c` (section 6.1). For a C compiler
other than gcc or clang, it uses `-c` directly. A file holding a
function too long to optimize is compiled at `-O0` when the C compiler
is not gcc (section 6). Finally, the driver
links that object with `bhop_rt.c`, the objects of the C sources (the
std modules' `.c` files in the order of the modules' names, then those
of the command line) and `-lm`. With
`--sanitize` it adds `-fsanitize=undefined,address
-fno-sanitize-recover=all -fno-sanitize-address-use-after-scope` (gcc's
use-after-scope instrumentation grows faster than linearly in the
addressable variables of one function, and a long function keeps every
variable in memory, section 6: a 3000-term `&&` chain took 6.5 GB; the
generated code declares its variables at function scope, so the check
finds nothing there; the runtime turns on
`detect_stack_use_after_return` instead, 4.18), and with `--sanitize=thread`
`-fsanitize=undefined,thread` in its place (to the runtime too; part 2's
threads use pthreads and C11 atomics, which ThreadSanitizer sees). The C compiler's output goes to a log file that
is shown only when it fails; a failure is an internal error (exit 2), and
the generated C is kept for inspection. libc, libm, libatomic (for
16-byte and half-float atomics, section 7.8) and pthreads are always
linked; the unwinder comes with the C compiler's own runtime
(libgcc_s).

**C options** (test-contract 1). `-L` and `-l`, each with its value
joined or as the next argument, are kept joined and in order
(`Options.libs`), and a path ending in `.c` is a C source of the program
(`Options.csrcs`); any other option, `-I` and `-D` included, is a usage
error. `-L` and `-l` go to the final link after every object and the
runtime, before `-lm`, so that `--as-needed` keeps them. A C source is
compiled as the `.c` files of the std modules are (`compile_shims`,
`compile_c_source`: C11, the runtime's directory on the include path)
and its object linked after theirs, in the order given; one that cannot
be read is `cannot-read`. `check` ignores all of them. In the build cache
(section 9.2) they are part of the build's key only, a C source with
its bytes, so no check or code record depends on them; and since the
library files and the headers a C source includes are in no key, a build
that names a library or a C source neither keeps its executable nor
reuses a link. The runtime is found from
`$BHOPC_RUNTIME` or by walking up from the executable.

`--cache=<dir>` and `--build-log=<file>` turn on the build cache and
the build log (section 9). With the cache, each module's C file and the
runtime are compiled on their own through the object cache, and linked
in one command, from partial links of groups for more than 64 objects
(section 9.9). The C sources are compiled in every build that links,
and their bytes are part of the link's key.

**Optimization levels** (test-contract 1). `--opt=1` (the default),
`--opt=2` and `--opt=3` compile the generated C, the C sources and
the runtime at the C compiler's `-O1`, `-O2` and `-O3`; `--opt=debug` at
`-O0` (section 6.1). Any other value is a usage error, and `check`
takes none. The last `--opt` given counts. A level changes no generated
C: the code records (section 9.8) are shared between levels 1 to 3, and
`--opt=debug`, which names variables, is in their key (`code_env`).
Everything made by the C compiler is keyed by its command line, which
holds `-O<level>`: each object, the runtime's included, and through
their keys the partial links and the executable; the run memo hashes
the level (`env_key` of the build). So builds at different levels share
a cache and never an object. A level removes no check: contracts,
asserts, overflow and bounds checks are code in the C, which the C
compiler may only prove redundant.

What was tuned at `-O1` holds at every level: a long function's
`BHOP_UNOPT` is `optimize("O0")` whatever the file's level, the
`no-thread-jumps` pragma covers the tree threading passes of `-O2` too
(gated by `-fthread-jumps`), and `ggc-min-expand` is about gcc's heap,
not its passes. One gcc pass of `-O2` is not linear: identical code
folding of read-only variables (`-fipa-icf-variables`, part of
`-fipa-icf`) costs the square of the equal variables that one function
refers to. Measured with gcc 15.2 on tests/scale refined_const_pure at
n = 16000, whose two long functions each name 8000 equal static `bhop_str`
messages of their `where` checks: the C took 5.1 s at `-O1` and 21.2 s
at `-O2`, `ipa icf` 15.8 s of it (`-ftime-report`); a C file of one
function naming n equal static constants took 3.7, 13.9 and 65.8 s at
`-O2` for n = 8000, 16000 and 32000. The same holds for a program's own
constants: 2000, 4000 and 8000 equal module-level `str` constants read
by one function built in 2.7, 3.8 and 9.1 s at `--opt=2` (1.5, 2.1 and
3.4 s at `--opt=1`). The pass is global, not per function, so no pragma
turns it off; the driver passes `-fno-ipa-icf-variables` to gcc at
levels 2 and 3 (`cc_command`, after `cc_kind` has told gcc from clang,
which rejects the option). Merged variables save only data; folding of
functions, which grows linearly, stays. With it refined_const_pure at
n = 4000, 8000 and 16000 builds in 3.2, 4.4 and 8.1 s at `--opt=2`
against 2.7, 3.9 and 7.5 s at `--opt=1`, and the string constants in
2.4, 2.7 and 4.1 s. `LONG_FUNCTION` stays one bound for every level, so
that the C does not depend on the level; tests/scale passes at
`--opt=2` (section 6's bound).

Undocumented options, for debugging only: `--dump-ast` (check),
`--dump-kir` (check and build), `--emit-c FILE` (build). For the formal
track: `--dump-types=json` (check, section 4.19). For the loan clauses:
`--dump-loans` (check, section 4.21).

## 9. The build cache (milestone 7)

`bhopc check` and `bhopc build` take `--cache=<dir>` and
`--build-log=<file>` (test-contract 7.1, 7.2). Without either,
`c->incr` is NULL, every hook returns at once, and the compiler does
exactly what it did before. With them, a run reuses what earlier runs
found, at these grains, from the coarsest:

1. the **run memo** (9.4): the whole result of an earlier run of the
   same command on the same bytes, found before anything is parsed;
2. the **token memo** (9.4): the same for files whose tokens and
   positions are unchanged (an edited comment), found after parsing;
3. **modules** (9.7): what other modules read of a module whose files
   and dependencies are unchanged, so that it is not parsed, or only its
   stubs are;
4. **units** (9.5, 9.6): the result of checking one declaration, kept
   while its source and the check interfaces of what it read are
   unchanged;
5. **code** (9.8 to 9.10): the C of each unit of code generation, the
   translation unit and object of each module, and the executable.

`incr.c` holds the options, the log, the environment keys and the memos;
`incr_ghost.c` the module summaries and stubs; `incr_unit.c` the units;
`incr_code.c` the code records and translation units; `incr_kir.c` the
KIR kept for later builds; `cache.c` the directory and the entry
encoding; `hash.c` the hash. `incr_internal.h` is what the `incr` files
share.
All state hangs off `c->incr`; nothing is global.

**The log.** Events are gathered in memory and written when the run ends
(`buildlog_close`), one JSON object per line, in the order of 7.2:
`parse` per file parsed (`incr_note_parse`, from `program_load`),
`interface` per module loaded from source whose interface is new
(`incr_note_interfaces`, after `program_decorate`, or `incr_plan` for a
module a summary knows, 9.7), `check` per unit checked (`incr_plan`),
`codegen` per code record made (9.8; without the declaration cache, per
body, global and nominal type that cgen emitted, `incr_note_codegen`),
with the `args` of an instance in the canonical spelling of
`type_canon_name`, `NM_CANON`, and `link` per link run. The
root module is `.`, and the predeclared declarations written in BunnyHopper
are `std/builtin`. `incr_decl_log_name` names a method `T.m` and puts
derived methods and drop glue under their type. A `HashSet` of
(event, module, decl, file, args) keeps each unit to one line. Events of
our own start with `x-`: `x-derive` for the generated file of derived
methods, `x-instance` for an instantiation of a generic function
checked, `x-stub` for a stub parsed and `x-interface` for an interface
computed that a summary already held (9.7). `check` logs no `codegen` and no `link`.

**Errors.** Any failure to create, read or write the cache directory or
the log sets `error`, and `incr_finish` turns the run's status into 2
with no diagnostic (7.1), only the tool failure `cannot-write` under
`--diagnostics=json` (section 1, "Tool failures"). A cache entry that cannot be decoded is not an
error: it is treated as missing. An entry is never trusted beyond its
key: `cache_read` verifies its check (9.3), and every reader checks the
format number and the bounds of each read (`Rd` sets `bad` instead of
reading past the end). So a damaged entry (a flipped byte, a truncated
or edited file) makes the run do that work again, never a different
result.

### 9.1 Hashing

`Hash` is 128 bits (`hash.c`): two 64-bit multiply-and-rotate lanes over
8-byte words, finished with the length and a 64-bit avalanche per lane.
It is not cryptographic; it separates inputs that differ by accident.
`Hasher` is incremental, `hasher_str` prefixes the length so that
concatenations do not collide, and every use seeds the hasher with its
own constant so that hashes of different kinds of things never meet.

### 9.2 Keys of the environment

`env_key` covers what every result of a command depends on besides the
source: `CACHE_FORMAT`, the hash of bhopc's own executable
(`/proc/self/exe` on Linux, the path `_NSGetExecutablePath` reports on
macOS, so a rebuilt compiler never reads an older one's entries; when
neither can be read the cache cannot be used and the run exits 2), the
command, `--diagnostics`, the program path as given and
the std directory; for `build` also the c-options (section 8),
`--sanitize`, `--opt`, `$CC`, the runtime directory and the bytes of its
sources. A successful build also stores
its result under the key of `check` with the same options
(`key_check`), since it answers that too. Units use a smaller
environment (`unit_env`): `CACHE_FORMAT`, the executable, whether the
program has a `main`, and the paths and bytes of the predeclared
modules' files.

### 9.3 Layout on disk

An entry of kind `k` and key `h` is the file `<dir>/k/<hh>/<hex of h>`,
where `hh` is the first two hex digits. Kinds: `memoidx`, `memo`,
`tokmemo`, `exe` and `link` (9.4, 9.9), `unit` (9.6), `msum` and `stub`
(9.7), `code`, `cudesc` and `cdecl` (9.8, 9.9), `tumemo` and `obj` (9.9),
and `kir` (9.10). Entries with variants (`unit`, `msum`, `code`,
`tumemo`, `kir`) hold at most 8, newest first, one per signature of
their dependencies. Entries are written to a temporary file of their
own (`<path>.tmpXXXXXX`, `mkstemp`, unique also between threads of one
process) and renamed into place, so a reader sees a whole entry or
none, and concurrent runs on one cache (the test runner runs four) at
worst write the same entry twice. Entries are LEB128 integers,
length-prefixed strings and raw 16-byte hashes (`Buf`, `Rd`), each
starting with `CACHE_FORMAT`. Every entry, objects and executables
included, ends with a 16-byte *check*: the hash of its kind, key and
bytes, which `cache_read` verifies and strips; an entry without a
matching check reads as missing. Writers that skip an entry already
present ask `cache_has`, which verifies it, so a damaged entry is
replaced; only `has_stubs` asks `cache_present` (the file exists), since
a stub that then fails to read loads its module from source
(`incr_load_failed`). Executables are stored by the hash of their bytes
(verified again when copied out) and copied to `-o` through a temporary
file and a rename. Nothing is ever deleted: the cache grows until its
directory is removed, by one executable per link of a new program,
besides the entries of the edited units.

### 9.4 The memos

While loading, `program_load` reports every file it reads and every
directory it lists (`incr_world_file`, `incr_world_dir`), so the run
knows its *world*: the files with their hashes, and each directory
listed with whether it was a module and which files it included. A
run memo is stored under (environment key, hash of the world), and an
index entry under the environment key lists the last 32 worlds seen. A
new run reads the index, and for each world checks it against the disk
(each file's hash, each directory's listing, `world_holds`); the first
that holds is replayed: its status, its standard error and its
executable. A memo hit parses nothing and logs nothing.

The token memo is keyed by the environment and the hash of every
parsed file's path and tokens (kind, flags, bytes, line, column) and doc
comments, so a run whose files differ only in comments or blank space
within a line finds it after parsing, before the module-level phase. A
lexical error or a file read outside the parsed files
turns both memos off for the run. Runs with debugging options
(`--dump-ast`, `--emit-c`, ...) use no memo.

A run stores its memos when it ends with status 0 or 1 consistent with
its errors, nothing was not implemented, and nothing came from a memo.

### 9.5 Units, check interfaces and keys

`incr_plan` runs in `check_program` after the module-level phase and
before any body. It is off (every declaration checked and logged) when
there is no cache or the run uses no memo.

**Identities.** A declaration's key in its module is its name, `T.m` for
a method, `T#m` for one in a file the compiler generated, and `(x)` for the hidden
whole of a tuple `let` whose first name is `x`. Its identity is the hash
of (module name, key); `ids` maps identities back to `DeclId`s and marks
an identity two declarations share as ambiguous. Instantiations of
generic types have no identity of their own: they are their generic and
their arguments. Declarations fall into three classes: user ones with an
identity, the predeclared ones (in the environment, never a
dependency) and ones with no identity. A unit that reads one with no identity is not
cached.

**Units.** A unit is what the log calls a declaration (7.2): one
declaration, plus the generated methods of a type in the type's unit.
A unit with two members of one key (an error), more than 64 members, or
a decorated function is never cached.

**Check interfaces.** `ci_shallow` hashes what checking another
declaration can read from a declaration: kind, attributes, `pub`,
recursion, owner, type parameters with their bounds and constant types,
type and base, parameters with modes, fields with types, `pub`, `@align`,
default values and whether a default calls a function, variants with
values, explicit error wrappers and payloads, included interfaces, the value of a
constant (`decl_const`, the exact value of an untyped one, and whether
it failed), derived and generated interfaces, `drop`, the map of
methods by name, and the item's tokens without positions and without a
function's body. Types are hashed structurally (`type_ci`, memoized by
`TypeId`), with declarations by identity. While hashing, every
declaration a type or reference names becomes an edge, and so does
each method of a type (from the type). `deep_cis` runs Tarjan's
algorithm iteratively over those edges; a component's hash covers its
members' shallow hashes and its successors' component hashes, each
sorted, and a declaration's deep interface is its component's hash with
its own. A deep interface therefore changes exactly when something a
check could reach through the declaration's interface changes. This
covers what the checker memoizes across declarations (layouts,
conformance, constant values), because it reaches those only through
interfaces.

**The key of a unit** hashes the unit environment, the module and unit
names, and per member: its key, its deep interface, its file's path,
its item's tokens with their positions and its doc comment, and what its
file sees (`file_view`): its module's namespace (every name with its
kind and `pub`, sorted) and its imports with the names of their target
modules and their namespaces.

### 9.6 Recording, records and replay

**Dependencies.** While a fresh unit's body is checked
(`incr_body_begin` to `incr_body_end`) and lowered (`incr_lower_unit`),
`c->cur_unit` names it. Every `decl_get` then calls `incr_touch`, which
records the declaration (an instantiation as its generic) once per unit
with a stamp array. Declarations created after planning, decls of
another class than user or predeclared, and a check that reports
something not implemented make the unit uncacheable. The checker reaches declarations only through
`decl_get`; code that scans all declarations (the refinement checks
before `main`, lower.c) reads the raw array and touches only those it
uses.

**Records.** When the run ends with a status consistent with its
errors, each fresh cacheable unit stores a record (`encode_record`):

- its dependencies: (module, key, deep interface) of every declaration
  touched outside the unit and outside the prelude;
- flags: whether lowering ran, and whether the check reported errors;
- a table of the types the record names, each constructed type by kind,
  flags, operands and list, with declarations by identity and
  instantiated declarations as their generic and argument types;
- the generic types it instantiated, and the instantiations of generic
  functions it asked for (seeds), each with the member and the AST node
  of the use, as an offset back from the member's item and the node's
  kind;
- the generic bodies of the unit whose trial lowering failed;
- its diagnostics, each with severity, phase (check or lowering), slug,
  member, offset from the start of the member's item, line, column,
  length of its range (0 for none) and message. A diagnostic outside the
  unit's items makes it uncacheable.

Records are stored under the unit's key, newest first, at most 8, one
per distinct set of dependencies, so that switching between two
versions of a dependency finds both.

**Planning.** For each unit, `incr_plan` takes the first record whose
dependencies all name one declaration with the same deep interface.
A record without lowering serves only a run that does not lower, that
is one whose program has check errors, which the records with errors
show; a build whose records show no errors also needs each unit's code
record, or its kept KIR, and checks the units without either (9.8,
9.10). Cached records are then
decoded against this program: the types are rebuilt (`type_make`,
`instantiate_type`), the seeds' nodes found, the diagnostics' members
found; any failure makes the unit fresh. Decoding can drop the last
record with errors, so the error question is asked again until it is
stable (twice at most). Every fresh unit is logged as `check`.

**Replay.** At the first body of a cached unit, its check diagnostics
are pushed (counting errors) and its seeds re-enqueued, so that the
instantiations of generic functions it used are checked as before;
its type instantiations were made while decoding. After the trial
lowerings, `incr_replay_lowering` pushes the lowering diagnostics of
the cached units and marks their failed trials. A dropped trial is not
in any record: it is reported not implemented, and a run with such a
construct stores nothing, so the next run lowers the body again and
reports it the same way. Diagnostics are sorted
when printed, so a replayed one prints where the fresh one would, and
`diags_write` prints one of each severity, slug, file and line, which is
what identifies a diagnostic (docs/diagnostics.md).

### 9.7 Modules left unchecked: summaries and stubs

Part 1 still parsed every file and ran every module's module-level
phase. `incr_ghost.c` removes that: a module whose files are those of an
earlier run that checked it cleanly is not checked again, and is parsed
only when another module that is checked needs its names.

**Discovery.** Before anything is parsed, `incr_discover` walks the
program from `std/prelude`, the root and `std/fmt`, following the imports
that summaries name. For each module it lists the directory, hashes the
files, and computes the module's summary key: H(`CACHE_FORMAT`, bhopc's
executable, the hashes of the prelude's files, whether the root is a
program, the module's name, its files' paths and hashes). The files read
here count toward the run's world (9.4). A module with no summary under
its key is *dirty*. Discovery is off, and every module loaded from its
source, when the root is a single file, the run uses no memo, or there
is no cache.

**Summaries** (kind `msum`, under the summary key). A module gets one
when the run ends with all its units clean: cached or stored, without
diagnostics or failed trials, and no diagnostic in its files. The std
modules and stub-loaded modules never get one. A summary has
up to `UNIT_VARIANTS` variants, newest first, one per signature of its
dependencies; each variant holds:

- its dependencies: (module, key, interface for other modules) of each
  declaration of another module that the module's check interfaces
  reach, or that one of its units' records depends on;
- its imports, by module name;
- its declarations: key, deep interface, the deep interface as other
  modules see it (`deep_ext`), and its unit;
- its units: name and key;
- the instantiations of generic functions and types of other modules,
  the prelude's included, that its units use (*seeds*): generic, type
  arguments (in a type table of the variant's own) and the declarations
  they name. An instantiation made while an argument was still being
  inferred is no seed: it is made again with the argument once known.

**Loading.** `program_load` asks `incr_load_mode` for each module. Dirty
modules, modules promoted by an earlier attempt (9.11) and the std
modules are loaded from their source: parsed, their interfaces computed,
their units checked or replayed (9.6). A module that one of those
imports is loaded from its *stubs* when its summary has them: kind
`stub`, keyed by (path, file hash), the file with the interior of every
non-generic, non-kernel function body replaced by spaces (newlines
kept, so every position is the same) and imports that nothing left
names blanked as well. Stubs are parsed for the names and types that
importers resolve, logged as `x-stub`, and none of their declarations
is checked; the module-level phase skips their `once let` and `where`
checks. Any other module is not loaded at all; when the root is one of
them, module 0 is an empty root with no files.

**Validation.** In `incr_plan`, once the loaded modules' interfaces are
computed, each module not loaded from source selects the first variant
whose dependencies hold: each names a declaration whose interface for
other modules is the computed one (a loaded module) or the selected
variant's (a module not loaded). A dependency on a module with no
variant selected yet waits instead of failing, and selection repeats
until nothing changes. A stub-loaded module's variant must also list
exactly the declarations the stubs declared. The interfaces of
stub-loaded declarations enter `deep_cis` as fixed components with the
summary's hashes. Selection visits the modules depth first over their
imports, each after those it imports; each frame keeps its reader at the
next import, so the walk is O(modules + imports). When a module selects
no variant, the run starts again with it loaded from source (9.11). Interfaces of a module whose files a
summary knows are computed but logged as `interface` only when no
variant holds them, since nothing they depend on changed otherwise
(test-contract 7.3 rule 2); the work is logged as `x-interface`.

**Edges through names.** An interface holds an alias it names, and a
constant, only resolved. `name_edges` adds an edge from each declaration
to every `m.Name` of another module its source names outside a function
body, so that a change to that alias or constant reaches the summaries
that keep the resolved form.

**Instances.** A unit of a module left unchecked may use an instance of
a generic function of a checked module, whose body this run checks and
lowers. The selected variants' seeds are enqueued when their generic's
unit or a declaration their arguments name is checked in this run; a
seed whose declarations are not loaded loads their module from stubs in
the next attempt; one attempt asks for every module its seeds need, so
the next loads them all. The root is no exception: an instance of a type the
root declares loads the root from its stubs (`program_load` then gives
module 0 the stub files), so the root's source is not parsed when
nothing of it is checked or generated (test-contract 7.3 rule 1).

A seed names only what a unit uses directly. An instance that another
instance uses (`low.leaf[i64]` used by `mid.left[i64]`, used by the
root) is in no summary; when its generic's body is edited, the records
of the instances above it still hold, since an instance's code key has
no callee bodies (9.8), so nothing above it is checked again. Code
generation then finds the leaf instance named by a kept record with no
record for its new key (`demand_desc`). Its description (`cudesc`)
holds its arguments in a type table, laid out as a seed, so it becomes
a *demanded seed* (`incr_demanded`, `Incr.dseeds`, once per unit id):
the attempt ends asking for the modules its declarations need, and the
next attempt checks it like a seed (`seed_entry`), and generates it.
The edit thus costs one more attempt and checks only the leaf
instances, whatever the depth or width of the instances above them.

**Diagnostics.** Only modules without diagnostics get summaries, so a
module with errors or warnings is loaded from source and its units'
records replay them (9.6). A diagnostic in a stub file, or one found
while checking an instance seeded for a module left unchecked, makes the
run start again with every module loaded from source, so that the
diagnostics are those a run from scratch reports (`incr_errors_restart`).

### 9.8 Code records

**Stable names.** The C that cgen writes never names a `DeclId`,
`TypeId` or `InstId` of the run (`cname.c`). A declaration's identity is
H(module name, key) (9.5); a type's hash is its structure with
declarations by identity (`cn_type`); an instance is H(function, the
`cn_type` of its arguments) (`cn_inst`). Names use 16 hex digits:
`T<h>` for aggregates, `kf_<h>` functions, `kg_<h>` and `ko_<h>`
globals, `kgo_<h>` `once let` accessors, `kdrop_<h>` and the other glue,
`kti_<h>`, `kfmt_<h>`, `kv_<h>` and `kd_<h>` for tables, `kt_<h>` for a
function as a value, `bhop_file_<h>` for a source path. A closure is
named after its parent instance and its ordinal, compare glue after
(type, operator, flags), a field default after (owner, field) and a
`where` check after its type. So the C of a body is the same whichever
other declarations the program has.

**Code units and records** (`cgen.h`). The code of a program is made in
units of code generation: a declaration's unit (the check unit of 9.5,
with the derived methods and glue of a type), an instance of a generic
function, and an instantiation of a generic type with its definition
and glue, or for a refined generic distinct type its `where` check,
lowered with the record (`lower_decl_extras`) whether or not the run's
code converted into it, so that the record is the same in every run. Each unit's code is a *record* (`CgRecord`) of *pieces*, each
one C entity with a stable name and up to four sections (type
declarations, type definitions, declarations, code), plus the
declarations of the pieces of other units it refers to, and for a type of
another unit only its name and owner. A record also holds the facts its
code makes true (the `BHOP_M_` marks of the object types it marks, and
whether it freezes), which every translation unit reads as macros, so
that one unit's code never depends on another unit's body.

**Keys.** A declaration unit's code key is H(`CGEN_VERSION`, kind, its
unit key). An instance's or generic type's is H(`CGEN_VERSION`, kind,
its stable name, the unit key of its generic, the unit key of each
declaration its arguments name) (spec 8.7, test-contract 7.3 rule 4).
Records are stored (kind `code`) as variants like unit records, with the
dependencies of the generic's unit plus (module, key, deep interface)
of each declaration the arguments name. A record holds when its
dependencies do; a unit checked in this run has none that hold, and is
generated again (`codegen`).

**What is made** (`incr_code`). A build with the declaration cache asks
for the code of every declaration unit with code (functions with
bodies, non-generic types, module-level variables, and generic types
whose field defaults are calls: such a call does not depend on the type
parameters, and its body is the generic's, as a non-generic type's is
its own), and of every
instance and generic type those records name, found from the records
themselves through `cudesc` entries (a description per unit id: its
generic and the declarations its arguments name, from which its key is
made again). A record kept from an earlier run thus brings in what it
uses without its body being lowered. `incr_plan` checks a unit again
when its code record is missing and no KIR is kept for it (9.10).
`codegen` is logged per record made, with the instance's arguments in
canonical spelling.

### 9.9 Translation units, objects and the link

**One translation unit per module.** The records owned by one module
that the program reaches (9.14), sorted by unit id, are written as one C
file (`cg_write_tu`): type
declarations, type definitions in dependency order, declarations, code.
Functions and variables are extern and everything else static, so a type
or table that several modules use is defined in each, under the same
name. A module is the unit of compilation because its records share most
of their types and glue, which one C file defines once, while an edit
recompiles one module's file only. A file with a function too long to
optimize is compiled at `-O0` when the C compiler is not gcc (section 6).
The only code that crosses modules is that of `@inline` functions.

**`@inline` across modules** (spec 4.7, 10.4 rule 6). cgen marks the
piece of a function `@inline` that is not `@export`, `@noinline` or a
kernel function's (`CgPiece.inl`), except with `--opt=debug`, which
therefore writes the same C as without the attribute. Generic instances
of an `@inline` function or method are marked alike. Such a function is
written `inline` where it is defined, since gcc -O1 inlines only what is
declared so; in a program written as one file (section 6) that is all
`@inline` does. In a module's file `cg_write_tu` replaces the
declaration of each marked function of another module that the file
names by a copy of its code (`tu_copy_inline`): the record holding it is
resolved like a record whose types the file defines, the function's
declaration and definition become `static inline` (`BHOP_INL`), and what
that code names is added as for the file's own records. Its other
functions stay declared and extern, private ones included, which is what
makes copying sound: a private function or variable of a module is
extern already (hidden), and types, glue and tables are defined in each
file under the same name. The copy is a worklist over the file's
entries, so a copied function that calls another `@inline` function of
any other module copies that one too, and each function is copied once
per file, which ends recursion and cycles. A function too long to
optimize (`BHOP_UNOPT`) or with a frame record is not `inline` and not
copied. The copy keeps the original's C identifier: the file never
refers to the extern original, so the two never meet in one object, and
the symbol mark makes a copy that gcc keeps out of line a local symbol
named in BunnyHopper like the original (6.1), as are frames inlined from
it. A function value of it goes through its trampoline `kt_<h>`, weak
and hidden, so its address is one in every unit (4.18).

The copied record is one of the resolved records of the file's `tumemo`
variant, by hash, so an edit of an `@inline` body changes the text of
the files of the modules that call it, which are written and compiled
again, while their own records hold and are not generated again. An
edit of any other body changes no other file. The attribute itself is
part of the declaration's shallow interface (9.5), so adding or removing
it generates the callers' records again. bhopc logs `x-compile` with
the module when it compiles a module's file, which tests/driver checks.
Copies cost code size: a program calling a function from k modules
compiles it k + 1 times, which is why std marks only small functions on
hot paths (docs/optimization.md 5).

**Memos of translation units** (kind `tumemo`). Writing a file needs
the records of other units whose types it defines or whose `@inline`
functions it copies, and the program-wide facts. The memo of a module's file is keyed by H(`CACHE_FORMAT`,
`CGEN_VERSION`, bhopc's executable, the module, its reached records' ids
and hashes), and each variant lists the records of other units it resolved
(by hash) and the facts it read, with the hash of the text. When a
variant holds, the file is known by the hash of its text alone and is not
written. A module left unchecked (9.7) contributes its units from its
code summary (kind `cdecl`, keyed by its summary key and signature):
per unit, its id, code key, record hash, owners named (those of its
code edges first, 9.14), whether it is a root, facts and whether it is
long; its records are read only when its file must be
written.

**Objects.** Each file is compiled with `$CC ... -c` to an object
cached (kind `obj`) under H(the runtime's sources, the C command without
its `-ffile-prefix-map` options, the hash of the text). The runtime is
compiled once per command and cached the same way. When a file known by
its hash alone has no object (another `$CC`), the run starts again
writing every file (9.11). The objects missing from the cache are
compiled in parallel (`run_jobs`), `$BHOPC_JOBS` at a time (default: the
processors online), each in a worker process that writes its own log
and standard error; afterwards, in the files' order, each object is
stored and logged, or the first failure reported as its worker wrote it,
so the build log and the error are the same whichever worker finishes
first.

**The link.** The link key hashes the objects' keys, the bytes of the C
sources (section 8) and the link
command, including Darwin's fixed signing identity. When the cache
holds an executable linked under it, that
executable is copied to `-o` and no link is logged (test-contract 7.3
rule 5); otherwise the program is linked and the executable stored by
the hash of its bytes. The linker's memory grows with the number of
objects it reads, so a program of more than 64 objects is linked from
groups (`link_groups`): a group ends before an object whose key is 0
modulo 32, or at 64 members, each group is linked once with
`$CC -r -nostdlib` into one relocatable object cached under its members'
keys, and groups are grouped again until at most 64 are left. Group
boundaries depend on the keys alone, so an edit changes only the groups
next to its object, and every build of the same objects links the same
groups in the same order.

**Determinism.** The executable is the same across working
directories, cache directories, and incremental and scratch builds: the
C names nothing of the run, each file and object is named after its key
in a temporary directory, `-ffile-prefix-map` maps that directory, the
runtime directory and the working directory to fixed names, and
`-gno-record-gcc-switches` keeps the command line out of the debug
information. Translation units, objects, groups and the link arguments
are in a fixed order (modules sorted, the runtime last; the std
modules' C sources by module name, not in the order the modules were
loaded, which differs between a cached run and one from scratch). On Darwin,
`-oso_prefix` removes the temporary object directory from the debug map;
`dsymutil` receives that prefix while the objects still exist, and
`ZERO_AR_DATE` suppresses object timestamps in the map. Final links use
`-final_output bhop`, also included in the link key, so the valid
ad-hoc signature has a fixed identifier rather than the output basename.

### 9.10 KIR kept from runs that make no code

A `check`, or a build with errors, checks units but makes no code for
them. So that the next build need not check them again (test-contract
7.3 rules 3 and 4), such a run stores the KIR of each unit whose members
are non-generic functions (`incr_kir.c`; kind `kir`, key H(unit key),
variants by dependencies as unit records). The encoding names
everything by what it is: types through the type table of unit records,
declarations by (module, key), instances by declaration and type
arguments (a closure by parent and ordinal, compare glue by type and
operator, with its body only when the unit made it), tables of
dispatch, formatting and destruction by their types, files by path,
names by their text. A build whose unit record holds and whose code
record is missing decodes the KIR into its `KirProgram`, re-making each
table as lowering would, and generates the code; a record that cannot be
decoded turns KIR off for the run, which starts again (9.11).

A build with check errors does not lower. `incr_kir_quiet` lowers its
clean units for the cache anyway, when no error is outside every unit:
a unit is lowered when it and everything it touched are free of errors,
and any diagnostic, error count or not-implemented mark lowering
produces is rolled back. A unit whose lowering reports nothing stores
its KIR and records that lowering ran.

### 9.11 Attempts

A run may start again with a fresh `Compiler` that keeps the `Incr`
(the log and its deduplication, discovery and the world): when a module
not loaded from source selects no summary variant or must be checked
(it is promoted and loaded from source; the root also when a module
loaded from source declares a refined constant, 9.5), when a stub's diagnostic or a
seeded instance's must be reported as a full run would, when code
summaries or records are inconsistent, or a KIR record cannot be
decoded (every module is then loaded from source), when code
generation needs an instance or generic type it has no record of and
did not check (9.7, demanded seeds), and when an object
known only by its text's hash is missing (`need_text`: every file is
written). From the third attempt on (`FULL_ATTEMPT`) every module is
loaded from source. The log never reports work not done: each attempt's
events are those of work it did, deduplicated, so work an attempt
repeats is logged once. A run that would need a ninth attempt stops with
an internal error (exit 2).

### 9.12 Cost

Planning is linear: the identities, units and shallow interfaces visit
each declaration once, type hashes are memoized per `TypeId`, the edges
are deduplicated per source with a stamp array, Tarjan's algorithm is
linear in declarations and edges, namespaces and file views are hashed
once per module and file, and record lookups are hash-table probes.
Recording is linear in the touches and diagnostics (bucketed by unit
once at the end).

A warm rebuild after one body edit does, besides reading and hashing the
program's files (discovery and the world) and the link:

- parsing, the module-level phase and interfaces of the edited module,
  the std modules, and the stubs of the modules the edited one imports;
- checking, lowering and generating the edited units, and the
  instances whose keys changed;
- for each other module, reading its summary variant and its code
  summary (O(its declarations and units)), and one `tumemo` probe; the
  edited module's file is written and compiled, and when the edited
  body is `@inline`, the files of the modules that copy it;
- relinking O(log n) groups of at most 64 objects, and the final link
  of at most 64 groups.

What remains linear in the program in a rebuild is reading these
entries, the walk over the units they list (9.14), hashing files, and
the final link's input bytes. Verifying an
entry's check is linear in the bytes read, which the reader reads
anyway. The run memo's index checks up to 32 earlier worlds against the
disk (`world_holds`), each a pass over the program's files: a constant
factor on the hashing. No phase holds
the checked ASTs of modules left unchecked, since they are never parsed.
A build from an empty cache is linear in the program, as without the
cache.

### 9.13 C header imports

Removed with `import c` (section 2.1).

### 9.14 Reachable units

A cached build writes, compiles and links only the code units the
program reaches (section 6.2), at the grain of units (9.8) rather than
pieces.

**Records are still made.** Every unit with code gets its record, made
or found as 9.8 says, reached or not, and code summaries list every
unit. A unit that an edit elsewhere makes reachable can thus be written
without checking its module again: its record is in the cache, while
its body is not, for a module left unchecked (9.7) has no KIR. Making a
record is cheap next to compiling it (bhopc's own work is a few percent
of a build), and test-contract 7.3 rule 4 lets a run decide either way.

**The walk** (`reachable` in `incr_code.c`). The roots are the units
whose record is a root (`CgRecord.root`: `bhop_main`, an `@export`
entry). From a reached unit the walk follows each *code edge* of its
record (`code_edge`): a piece of another unit that the record declares
(`ext`, with its owner), unless the piece is a type. A type is no edge
because each translation unit writes the definitions of the types it
names from their owners' records itself (9.9), with or without the
owner's code; what of a type's unit the code needs (its glue, `kti_`,
methods) is a piece of its own and an edge. A unit of a module left
unchecked has no record in memory; its code summary (`cdecl`) carries
whether it is a root and the owners it names, those of its code edges
first (`CodeUnit.ncode`). Owners are looked up by unit id in the
existing table (`by_id`). Each unit is visited once and each edge
followed once, so the walk is linear in the units and their edges.

**What follows from it.** The facts of the program (the `BHOP_M_` marks,
freezing) are those of the reached records
only. Each module's file holds its reached records (`module_tu`); a
module none of whose units is reached has no file and no object. The
memo of a file (9.9) is keyed by the ids and hashes of its reached
records, so:

- an edit that changes no unit's reachability changes no other file's
  key, and recompiles what it did before;
- an edit that makes a unit of another module reachable (a new call of
  `util.second` in main) changes that module's set and key, and its file
  is written again, with the record read from the cache, and compiled;
  so is the file of each module the new unit reaches in turn, as a table
  of a `dyn` conversion reaches a method;
- an edit that leaves a unit unreached removes it from its module's
  file, whose key changes, so its code is never linked stale; reverting
  either edit finds the earlier variant and object and compiles nothing
  (tests/build reach-callee-in-unedited-module, tests/driver
  reachable-code).

A change in what is reached changes the facts only if the units that
come or go hold facts, and a fact read by a file is part of its variant
as before.

**Grain.** A unit holds a type's glue and derived methods with its
definition, so a reached type brings all of them, where the pass
without the cache (6.2) makes only the pieces named. For the std/json
sample at `--opt=debug` that is 135 more functions of about 1,270, nearly
all glue. Edges between pieces in the code summaries would remove them
at the cost of larger summaries.

**Alternatives.** The linker alone (`-ffunction-sections
-fdata-sections`, `--gc-sections` or `-dead_strip`) removes unreached
code from the executable but saves none of the C compiler's time, which
is what a build costs; the executable shrinks little as its debug
information stays (measured: std/json 4.64 MB to 4.57 MB). Writing each
module as several files, chunked by key, would make a change in
reachability recompile one chunk rather than the module, but each file
defines again the types and tables its code uses, and the link reads
more objects; one file per module stays (9.9). Leaving records of
unreached units unmade would need their KIR once they become reachable,
which modules left unchecked do not keep.

`CACHE_FORMAT` 16 added the root flag and code edge count to code
summaries, `CGEN_VERSION` 38 the root flag to records. `CGEN_VERSION` 39
copies step glue (9.8) and spells a payload of a generic enum's instance with its arguments in
symbols (`Opt[i32].Some#parts`): the glue of the payloads of two
instances, extern in a module's file, had one symbol.
`CACHE_FORMAT` 17, `KIR_VERSION` 32 and `CGEN_VERSION` 41: type-directed
elision (7.5) changed which clauses a function type's `TY_LOANS` key
holds, and so its TypeId and C spelling. `KIR_VERSION` 37 and
`CGEN_VERSION` 42: explicit dereference (`*r`, spec 7.3) and loop names
that are never references (6.5) changed how references and loop
patterns lower. `CACHE_FORMAT` 18, `KIR_VERSION` 38 and `CGEN_VERSION`
43: rule 2 of elision (7.5) lost its type filter, which again changed
which written clauses a function type's `TY_LOANS` key keeps. `KIR_VERSION` 39 and `CGEN_VERSION` 44: only a loop over
`move e` or a temporary consumes (6.5), so one whose body moves a plain
element by `move x` reads its elements in place.

## 10. Source layout

| File | Role |
|---|---|
| `src/types.[ch]` | the type store, constructors, classification, layout, printing |
| `src/program.[ch]` | modules, files, imports, declarations, lookup, `resolve_type`, `main` and recursion checks |
| `src/check.[ch]`, `src/check_internal.h` | the checker's interface, contexts, inference, constant evaluation, module-level constants, `check_program` |
| `src/check_expr.c` | expressions |
| `src/check_stmt.c` | scopes, statements, bodies |
| `src/check_match.c` | patterns, `match`, exhaustiveness |
| `src/check_simd.c` | vectors, matrices, complex numbers |
| `src/check_contract.c` | the expression of `assert`, pure and hermetic code |
| `src/check_generic.c` | generic uses, inference through constraints, constraint checks, constants and moves of type parameters |
| `src/check_format.c` | literal format strings: specifications and their types |
| `src/check_view.c` | N-dimensional views: the calls that make them, indexing |
| `src/builtin.c` | the table of the built-in methods without a declaration, and their `dyn` wrappers (section 4.9) |
| `src/check_task.c` | `scope`, `spawn` and `select` (section 7.3) |
| `src/check_kernel.c` | kernel code, `parallel for` parts, the kernel call graph (section 7.12) |
| `src/decorate.c` | decorators, rewritten into calls (section 4.12) |
| `src/generics.c` | substitution, instantiated types, interface methods, conformance (`satisfies`) |
| `src/exact.[ch]` | exact arithmetic (big integers, rationals) |
| `src/kir.[ch]` | KIR, its builders, the control-flow graph (`kir_cfg`), definite assignment and missing return, the dump |
| `src/memcheck.[ch]` | the overlap rule of 7.3 to 7.5 and lending to tasks (section 5.8) |
| `src/idset.[ch]` | persistent sets and maps of small integers for the KIR analyses: reference-counted tries that share what they have in common |
| `src/lower.[ch]` | lowering to KIR |
| `src/cgen.[ch]` | C emission |
| `src/main.c` | the command line and the pipeline, running the C compiler |
| `src/hash.[ch]` | the 128-bit content hash of the build cache (section 9.1) |
| `src/cache.[ch]` | the cache directory, its entries' encoding, the build log (sections 9, 9.3) |
| `src/incr.[ch]`, `src/incr_internal.h` | the cache and log of a run: environment keys, the world, the run and token memos (sections 9.2, 9.4) |
| `src/incr_unit.c` | units, check interfaces, records and their replay (sections 9.5, 9.6) |
| `src/incr_ghost.c` | module summaries, stubs and modules left unchecked (section 9.7) |
| `src/incr_code.c` | code records, code summaries and translation units (sections 9.8, 9.9) |
| `src/incr_kir.c` | KIR kept by runs that make no code, and its decoding (section 9.10) |
| `src/cname.[ch]` | stable names of declarations, types and instances (section 9.8) |
| `../runtime/bhop_rt.[ch]` | the runtime of built programs |
| `../lib/std/` | the standard library, in BunnyHopper (`std/io`, `std/fmt` with `fmt.str`, `std/prelude`: `List`, `Map`, `StringBuilder`, the methods of `str` and `[]u8`, and the task types of section 7.1; `std/sync`, `std/time`, `std/sort`, `std/encoding`; `std/fs`, `std/fs/path` and `std/os` over libc, section 7.14) |
| `../pkg/` | bundled first-party libraries: `pkg/cli`, `pkg/json`, `pkg/log`, `pkg/par`, `pkg/datetime`; ordinary modules without std builtin privileges |
| `../runtime/gen_case.py`, `../runtime/bhop_case.h` | the generator of the Unicode case tables, and the tables |
| `../runtime/bhop_spec.h` | the parser of format specifications, shared by the runtime and the checker |

## 11. Next steps

Left over from milestone 8: values and code generation of raw pointer
types, so `Atomic[*T]` checks but does not build (chapter 13, section
7.1). Left over from milestone 6: the borrows into objects that lowering reports as not
implemented (section 5.10). Left over from milestone 4: `hash` is unkeyed FNV-1a (no per-process
seed), deriving `Encode` and `Decode`, and interfaces named as values. Left over from milestone 3:
constants of optional and error union types, ghost `const`s, and compile-time
evaluation of `where` predicates over fields, indexes, lanes and composite
literals (section 4.8).

Design debts that later milestones must pay:

- **Kernel frames on worker stacks** (sections 1, 7.10). A `parallel
  for` body or kernel function whose expression is very large (a
  60000-term sum) has a C frame larger than a worker's 1 MB stack, and
  kernel code has no stack check, so it overflows at run time (SIGSEGV,
  not a panic). The compile-time guards bound nesting, not frame size; a
  frame-size check per kernel body (as `BHOP_STACK_CHECK` does elsewhere)
  or larger worker stacks would close it.
- **Whole-object `ref dyn` marks** (section 5.10, gap 61). A borrow
  through a `ref dyn I` marks the whole object, so a write to any part
  of it while the borrow lives traps, also one 7.6 would allow.
- **A form-1 body inside a form-2 decorator** (section 4.18). Its
  captures are the form-2 literal's parameters, so its stores into them
  follow the closure rule (5.11) and a store that 4.8 allows for the
  function's own parameters, such as `out.push(x)` under `@fwd @logged`,
  is `borrow-not-from-source`. Written the other way round, or alone,
  the decorators allow it.
- **Binding a `void` decorator result** (gap 60). `let r = body();` in a
  generic decorator instantiated with `R = void` exits 2 ("an
  instantiation that does not check like its generic function"), as at
  d996adb; whether binding a `void` value is valid is undecided.
- **Follow-on errors after `nesting-too-deep`**. Lowering replaces the
  too-deep expression with a constant, so a body may also report
  `missing-return` or a type-dependent error after the first one.
- **Sources of stores** (section 5.8). A parameter of a type parameter
  that cannot reach the `mut` parameter stored into is still a source of
  stores (7.5 allows leaving it out), at the call site and in the
  callee; and the conversion guard of 7.5 runs only for an argument of
  a call of a declared generic function, not for a function stored in a
  `ref fn` of a generic type. A result whose type can hold a reference
  borrows a second-class argument's place itself, from the types alone
  (7.5), so a lending iterator's `?&T` element borrows the iterator
  local, and `id[T](x: T) T` or `replace` given a second-class local
  borrow that local (open question H2: a refinement by the parts a `&U`
  can point at).
- **Finalized Mutexes and Channels** (section 5.10): a `Mutex` or
  `Channel` lent through a parameter, a `ref` or generic code traps only
  once its owner's own `drop` has returned; one of another object of
  the set locked before that object is finalized does not trap, so the
  outcome depends on the finalization order (open question H3).
  A call through a method value reports the trap at `<runtime>`.

- **Gaps of milestone 8.5's destruction** (section 5.10): a write
  through `self` in a `drop` of a finalized object that is not frozen is
  not checked (only writes through a `ref` are, and writes through a
  `[]mut T` of a container held in an object); at the store, only a
  direct copy of a `Weak` place (`p.w2 = p.w`) is looked up in the
  weak references the group held, so `replace(mut p.w2, p.w)` or a
  struct holding such a copy still traps `frozen-write` at the store,
  which the late check would allow; the value inside an
  `Error` is a block of its own,
  destroyed in phase 2 with its `drop`s rather than finalized in phase
  1; a `Task` handle held in an object is dropped in phase 2. After an
  error from `main` the leak report counts groups that `main`'s heap,
  not destroyed on that path, still holds.
  Resource types that hold operating system handles have no
  reclamation yet, since none exists; a heap that C holds counts of
  leaks (section 7.6).
- **Frame cells depend on the C compiler's optimizer** (section 7.6):
  which owners get value cells is a scan of the generated text for
  addresses taken, the cells rely on scalar replacement of aggregates to
  stay in registers, and a few runtime functions are declared
  `BHOP_NOTHROW` by hand. At gcc -O2 a body owning a `List` and calling
  two others still runs about 10% slower than without cleanups (c1 of
  the benchmarks: 0.35 s against 0.31). Code generation that knows
  which owners are addressed (from KIR) and a backend with its own
  unwind tables would remove the guesswork.
- **What the fiber scheduler does not do yet** (section 7.2,
  docs/scheduler-plan.md increments 3 to 8). A blocking call into C or
  the operating system holds its worker until it returns, and a task
  with C frames under it parks by blocking its worker, so with one
  worker such a task stalls the others. A task that never parks or
  yields keeps its worker: there is no preemption. I/O does not wait in
  the scheduler. `parallel for` keeps its own pool, and the task that
  runs a loop blocks its worker while it waits.
- **`par.reduce` runs its blocks in order on one thread** (section 7.10):
  it is deterministic but not parallel.
- **16-byte atomics are library calls** (section 7.8): `Atomic` of
  `i128` and `u128` calls libatomic, which picks `cmpxchg16b` at run
  time where the CPU has it and takes a lock where it does not; kernel
  code on a device will need its own form.
- **Kernel code on devices** is planned in the bootstrap plan; every
  kernel region runs on the CPU pool today.
- **Large constant factors of the checker** (review L5). Compile time and
  memory are linear everywhere measured, but the check phase costs about
  1.5 KB per binary-operator term (1.8 GB for a chain of 10^6 `&&`
  terms), about 15 KB per struct field with derived `Eq` and `Format`,
  and about 25 KB per enum variant. Compacting the checker's per-node
  tables (most entries of `FileTables` are empty for most nodes) and the
  derived methods' generated source would bring them down.
- **The C compiler on huge functions** (review L5, AC16). Generated C
  keeps a BunnyHopper function as one C function, so a body of 10^5 terms
  (one long sum) makes cc1 exceed a 4 GB limit. Measured (round 9, F4):
  cc1 needs about 60 KB of memory per term. Building 16k terms takes
  6.3 s and 1.0 GB, 32k terms 12.1 s and 1.9 GB, and 64k terms 25.8 s
  and 3.9 GB. At 125k terms or more, cc1 is killed under an 8 GB cap and
  bhopc exits 2. Checking stays linear: 10^6 terms cost about 5.4 KB per
  term (tests/scale operator_chain). Splitting very large generated
  functions (or a backend of its own) is the fix. It is kept as a debt
  (HB9): bhopc could split a function whose generated body is past a
  size bound into several C functions, later.
- **`T ! E` holds both members** (section 3.4), so its size is the sum and
  grows with nested error-wrapper payloads. Its drop glue is gated on `err`
  (section 5.6); a union of the two would be the better layout.
- **`Error` is a `bhop_karg`** (section 7), whose primitive kinds only the
  runtime's own errors still use; a `fail_fast` scope's recorded copy of
  an error (`emit_error_copy`) carries no type identity, so `is` and
  `downcast` do not see through it.
  `Error.from` named as a function value is its instance, which works,
  but `fail Error.from(e)` passes `e`'s trace on only when written
  directly.

Left over from milestone 2:


1. `kprint` of `Format` structs and tuples (reported as not implemented;
   arrays, vectors, matrices and complex numbers print).
