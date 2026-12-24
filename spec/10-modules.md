# 10. Modules and compilation units

This chapter defines how programs are divided into modules, and the rules that
make incremental compilation of very large programs fast.

## 10.1 Modules

A module is a directory of `.bhop` files. All files in the directory share one
namespace; a declaration in one file is visible in the others without import.
Files have no module header. A declaration may hide a predeclared name, but
not a built-in type's, and `builtin.<name>` always reaches the predeclared
one (see [4.1](04-declarations.md#scopes-and-shadowing)).

A module's name, for importing, is its path relative to a package root.

Some files are included only when building for particular targets; see 10.7.
A directory that holds no `.bhop` file included for the target is not a
module, so an import of it is `unknown-module` (10.2).

## 10.2 Imports

```c
import "std/io";                  // binds the name io
import "geometry/shapes" as sh;   // binds the name sh
```

An import binds the last path component (or the `as` name) in the importing
file. Imported declarations are accessed with `.`: `io.print`, `sh.Circle`.
An import of a module that does not exist is an error (`unknown-module`), on
the `import` line. Two imports of one file that bind the same name are an
error at the second, and so is an import that binds `builtin` (4.1), or
the name of a module-level declaration of its own module, in any of its
files (`duplicate-declaration`, reported at the import).

Imports precede non-import declarations in each source file. An import may carry
`@when` (4.7): excluded imports bind no name and do not load their target module.
The selection condition is checked before resolving imports.

Imports must not form cycles; each `import` that is part of a cycle is an
error. Mutually dependent code belongs in one module.

Only `pub` declarations of a module are visible to importers.

### Import locations and bundled packages

The application root is the directory being compiled, or the containing
directory when compiling a single file. Ordinary import paths name modules
relative to that root. Paths beginning with `std/` instead name modules of the
compiler distribution's `lib/std` directory; an application cannot override them.

First-party packages ship in the distribution's `pkg` directory, beside `lib`.
For an import `pkg/a`, first look for the complete module at
`<application-root>/pkg/a`. If no module exists there, look at
`<distribution-root>/pkg/a`. A local directory with no included `.bhop` files
is not a module (10.1), so it does not prevent fallback. Select all files from
one location: local and bundled files are never overlaid. An unreadable source
file in a selected module is an error, not a reason to try the other location.
Other ordinary paths have no bundled fallback.

The import identity remains `pkg/a` in either location. Package imports remain
application-root-relative, not relative to the importing source file. Resource
paths such as `@embed_bytes` remain relative to their declaring source file
(4.1). Bundled packages are ordinary modules: they receive no std-only builtins
or private access. A missing package reports `unknown-module`, and the ordinary
visibility and cycle rules still apply. Incremental compilation must revalidate
both selection and selected source/resource dependencies, including an
unsuccessful local lookup before a bundled module is reused.

## 10.3 Module interfaces

The *interface* of a module is what other modules read from it. It has two
parts, and each part has one entry per declaration, hashed separately:

- The **check interface** is what importers read to check their own code:
  - the signatures of its `pub` functions and methods: type parameters and
    constraints,
    parameter types and modes but not their names, the result, and `pure`, `hermetic`, `kernel` and the
    attributes that change how callers are checked, such as `@deprecated`;
    a function family's exact specialization keys also describe its dispatch
    (8.2);
  - its `pub` types: type parameters, `pub` fields with their types and
    default expressions, which importers evaluate when they construct values
    (4.4), the *type summary* (below) in place of the private fields, enum
    variants with their payload fields (4.5), interface declarations,
    distinct types, aliases, and the attributes and kind listings that
    change how importers are checked, such as `@extensible` (4.7) and
    `Plain` (3.1);
  - its `pub` constants and module-level `let` values, each as its type (or
    untyped kind) and exact value (5.9), plus whether it is an embedded-input
    constant or its direct alias (4.1), not the expression that computes it;
  - for each `pub` `once let`, its type and whether pure and hermetic code may read it
    (4.6), but not its initializer;
  - for each `pub` kernel function, its *capability summary*: the target
    capabilities (12.3) that its body and the kernel functions it calls
    need.
- The **instantiation interface** has one hash for each body of a generic
  function or method (a method of a generic type is generic) and of a kernel
  function with `fn` parameters, `pub` or not, since an instance of a
  `pub` one may call a private one. Only instance keys use it (8.7); it is
  never read to check an importer. The hash of a body covers its source (its
  tokens, file and start position, on which the positions it reports
  depend) and, for each name it uses, written or implied (below), the
  declaration the name resolves to and that declaration's check-interface
  hash.

The *type summary* of a type is computed from its fields and from the
summaries of the types they name, never from a function body. It holds:

- its size and alignment;
- its kind (3.1): plain, owned or counted, and whether it has a `drop`
  method;
- the parts of a format specification that apply to it (std 5.2).

Every declaration, `pub` or not, has a check-interface entry made of the
same parts: a function's signature, a constant's type and value, a type's
declaration with its fields, their types and defaults. A private
declaration's entry is read only within its module. Inside its own module, a
declaration also sees a type's private fields in place of its summary.

**The check interface of a module can be computed by parsing the module,
given the summaries of the types it names from other modules, without
type-checking any function body.** The capability summaries are the one
exception: they come from checking kernel bodies. For a given target, the
interface selection depends on platform file names (10.7) and checked `@when`
conditions (4.7). Cached interfaces must also validate the resolved package
definitions used by selected `@define` constants (4.1). Embedded constants additionally depend on their declared resource
snapshots (4.1); those dependencies must be validated before cached interfaces are
reused. Every rule in this specification that requires an explicit
type (function signatures, module-level `let`, constant types) exists to
preserve this property.

Whether a declaration is valid depends only on its own text and on the
check interfaces of the declarations that its names resolve to, in its own
module or in imported ones, together with the names it uses implicitly: the
iteration method that a `for` over a declared type calls (6.5), the
methods that a conversion to `dyn` or a constraint needs, and `drop`. The
one exception is the checks that 8.4 makes on instances, of lane counts,
of the depth of type arguments and of the depth and size of types
(`invalid-builtin-type-argument`,
`instantiation-too-large`, `type-too-deep`, `type-too-complex`), which
also read the instantiation interfaces of the generics instantiated. Since
a name resolves to exactly one declaration (there is no overloading, no
extension method and no conformance declared outside a type's module), a
compiler can record a declaration's dependencies as a set of names.

## 10.4 Separate compilation

This section is informative. It describes the compilation model the language
is designed for.

1. Each module is parsed independently. Its interface is extracted, and each
   part of each declaration's entry is hashed.
2. A module is type-checked using the check interfaces of the declarations
   it names in the modules it imports. Function bodies within a module are
   type-checked independently of each other. The instances that
   [8.4](08-generics.md#finite-instantiation) checks are those of the
   module's own uses, found with the declarations it imports.
3. A declaration is checked again only when its own text changes, or when a
   name it uses resolves to another declaration or to one whose check
   interface hash changed (*early cutoff*). So editing a function body, a
   generic body, or a private field in a way that keeps its
   type's summary checks no importer again.
4. Code for each function is generated independently. Code generation may
   read more than checking: the private fields of the types it uses, and
   the bodies it instantiates. Generic instantiations are cached by content
   hash (see [8.7](08-generics.md#87-compilation-model)).
5. All build outputs are content-addressed and deterministic, so they can be
   shared between developers and CI machines.
6. Functions are not inlined across modules, except those marked `@inline`
   ([4.7](04-declarations.md#47-attributes)), so a change to a function body
   affects only that function's generated code, and for an `@inline`
   function also the code of the modules that call it.

Editing a function body therefore costs: parse one module, type-check one
function, generate code for one function and any instantiations of it,
regenerate the modules that call it if it is `@inline`, and relink.

None of this changes which programs are valid or what they do: a compiler
that rebuilds everything accepts and runs the same programs. So the work a
compiler's build cache must not repeat is not a rule of the language. It is
part of the compiler contract ([docs/test-contract.md](../docs/test-contract.md#7-build-tests)),
which the build tests check.

## 10.5 Packages

A package is a directory tree of modules distributed together, described by a
manifest file, which also holds build configuration. The manifest format, version
selection and the build tool are specified in
[docs/toolchain.md](../docs/toolchain.md).

## 10.6 Program entry

An executable has a root module containing:

```c
pub fn main() { ... }
// or
pub fn main() i32 { ... }
```

`main` may be `pub` or not. A program whose root module has no `main` is an
error. `main` takes no parameters. The `i32` result, if any, is the process
exit status. `main` may also return an error union (see
[9.11](09-errors.md#911-errors-from-main)). Command-line arguments come from
the standard library's `os.args()`, which reports an argument that is not
valid UTF-8 as an error instead of failing before `main` runs, and
`os.args_bytes()`, which gives them as bytes.

Files named `*_test.bhop` and the `test_`, `fuzz_` and `bench_` functions in
them are compiled only by `kee test` and related commands (see the standard
library's testing section), never into a normal build, so a module's public
interface does not include them.

## 10.7 Platform-specific code

A file whose name ends in a target suffix is part of its module only when
building for a matching target:

| Suffix | Included when building for |
|---|---|
| `_linux`, `_macos`, `_windows`, `_freebsd`, ... | that operating system |
| `_unix` | any Unix-like operating system (Linux, macOS, the BSDs) |
| `_x86_64`, `_aarch64`, `_riscv64`, ... | that architecture |
| `_linux_aarch64`, ... | that operating system on that architecture |

The suffix comes directly before `.bhop`, or before `_test.bhop` for test files:
`poll_linux.bhop`, `poll_windows.bhop`, `addr_unix_test.bhop`. A module typically
declares a function in each platform's file, with the same signature, and
calls it from common code. Included files share one namespace, so they may
declare the same function name as a primary and exact specializations under
8.2. Other duplicate declarations are errors.

For smaller differences, `std/target` provides constants describing the
target, which can be tested with an ordinary `if`:

```c
import "std/target";

let SEP: char = if (target.OS == .Windows) '\\' else '/';

fn checksum(data: []u8) u32 {
    if (target.ARCH == .Aarch64) { ... }
    ...
}
```

`target.OS`, `target.ARCH`, `target.ENDIAN` and `target.POINTER_BITS` are
constants, and the compiler removes the branch that cannot run. Both branches
are type-checked on every target, so code that uses a declaration that exists
only on some targets belongs in a platform-specific file or a declaration selected
by `@when` (4.7).

The restricted pre-import `target` namespace in `@when` uses the same target facts,
but excludes declarations rather than ordinary control-flow branches. There is no
general preprocessor or arbitrary compile-time condition evaluation. Configuration
that is not a
property of the target, such as optional features of a package, is selected
by the package manifest, which names the modules to build.
