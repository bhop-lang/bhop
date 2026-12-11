# Appendix C. Canonical source formatting

This appendix defines the canonical source layout enforced by `bhopc fmt` and
checked by the `unformatted` warning. Formatting has no configuration options:
every valid BunnyHopper source file has one canonical layout determined solely by
its own text.

## C.1 Formal invariants

A conforming formatter `fmt` must satisfy three invariants on every syntactically
valid BunnyHopper source file `S`:

1. **Idempotence:** `fmt(fmt(S)) == fmt(S)` byte-for-byte.
2. **AST equivalence:** Parsing `fmt(S)` produces the same abstract syntax tree
   as parsing `S`, up to source spans and the ordering of consecutive top-level
   `import` declarations (C.5). Formatting must never alter program meaning,
   token kinds, literal values, or diagnostics.
3. **Comment preservation:** Every line comment (`//`), doc comment (`///`), and
   block comment (`/* ... */`) in `S` appears verbatim in `fmt(S)` in the same
   relative order.

If `S` contains lexical or syntax errors, `bhopc fmt` must leave `S` unchanged
and report a failure rather than risk corrupting code.

## C.2 Line endings, encoding, and blank lines

- Line endings are LF (`\n`). CRLF (`\r\n`) is normalized to LF.
- No line has trailing spaces or tabs.
- A non-empty file ends with exactly one `\n`. An empty file (or whitespace-only
  file with no comments) formats to empty.
- Leading blank lines at the start of a file or immediately after `{`, and
  trailing blank lines immediately before `}` or end-of-file, are removed.
- Runs of two or more consecutive blank lines are collapsed to a single blank
  line.

## C.3 Indentation

- Indentation uses **4 spaces** per nesting level; tabs are never emitted for
  indentation.
- Each multi-line `{ ... }`, `( ... )`, or `[ ... ]` block increases the
  indentation level by 4 spaces for its contents; the closing delimiter dedents
  to the enclosing level.
- Single-line blocks (`pub fn id(x: i64) i64 { return x; }`,
  `struct Vec2 { x: f32; y: f32; }`, `let p = Vec2{ x = 1, y = 2 };`) may
  remain on one line when written on one line without internal comments.

## C.4 Token spacing

1. **Binary operators and keywords:** A single space surrounds binary operators
   (`+`, `-`, `*`, `/`, `%`, `+%`, `-%`, `*%`, `==`, `!=`, `<`, `<=`, `>`, `>=`,
   `.==`, `.!=`, `.<`, `.<=`, `.>`, `.>=`, `&&`, `||`, `&`, `|`, `^`, `<<`, `>>`,
   `=`, `+=`, `-=`, `*=`, `/=`, `%=`, `+%=`, `-%=`, `*%=`, `&=`, `|=`, `^=`,
   `<<=`, `>>=`, `??`, `=>`, `!` in error union types `T ! E`, and keyword
   operators `as`, `is`, `in`, `catch`).
2. **Unary prefix operators:** No space follows unary `-`, `!`, `~`, `&`, `*`,
   or `?` (`-x`, `!ok`, `&mut v`, `?i64`). A single space separates `mut` from
   its operand (`&mut x`, `mut xs[..]`).
3. **Delimiters and punctuation:**
   - `,`: no space before, single space after (when followed on the same line).
   - `;`: no space before; single space after when followed by another token on
     the same line.
   - `:`: no space before, single space after (`x: i64`, `T: Eq + Format`).
   - `.`, `?.`, `..`, `..=`: no spaces around them (`a.b`, `0..n`, `xs[1..]`,
     `.None`).
   - `(`, `[`: no space immediately after; `)`, `]`: no space immediately before.
   - Function/type/index calls have no space before `(` or `[` (`foo(x)`,
     `List[i64]`, `xs[0]`).
   - Control-flow keywords (`if`, `while`, `for`, `match`, `select`, `catch`,
     `scope`, `parallel`) take a single space before `(`.
   - Braces `{`: a single space precedes `{` for declarations, control flow,
     `else`, `=>`, `unsafe`, `defer`, `errdefer`, `scope`, `parallel`, `do`, and
     `catch`. Composite literals (`Vec2{ x = 1 }`, `[4]i64{ 1, 2, 3, 4 }`,
     `[_]{ 1, 2 }`, `.Rect{ a = 1 }`) have no space before `{`. Non-empty
     single-line `{ ... }` has a single space inside both braces; empty `{}` has
     no interior space.
4. **Attributes:** `@name` and `@name(...)` have no space after `@`.

## C.5 Import sorting

A contiguous run of top-level `import` declarations at the start of a file
(each with its immediately preceding comments and `@when` attributes) is sorted
into three groups, separated by a single blank line when more than one group is
present:

1. Standard library imports (`"std/..."`), sorted lexicographically by path.
2. Package and local module imports (`"pkg/..."` and ordinary paths), sorted
   lexicographically by path.
3. C header imports (`import c "..."`), sorted lexicographically by header path.

```c
import "std/fmt";
import "std/io";

import "pkg/json";
import "util/math";
```

## C.6 Diagnostics and enforcement

- `bhopc fmt [<path>...]` formats files in place.
- `bhopc fmt --check [<path>...]` exits with status `1` if any file differs from
  its canonical layout (without modifying files), for use in CI.
- `bhopc fmt --diff [<path>...]` prints the differences for each unformatted
  file and exits with status `1` if any file differs.
- The `unformatted` warning (see [diagnostics](../docs/diagnostics.md#warnings))
  is reported at the first line where a source file differs from its canonical
  layout. In `bhop.manifest` projects, `unformatted` is enabled by default
  (disable with `--no-warn-fmt`); for standalone file checks, enable it with
  `--warn-fmt`.
