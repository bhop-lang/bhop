# Findings from the sample apps

What the paired rewrites found, after merging the friction logs of both
versions of an app. A finding that both writers hit on their own counts
for more than one hit by only one. Each finding names where it is fixed.

## Round 1: logscan and mini (2026-10-28)

All four versions match their expected output exactly.

- **logscan:** a is 178 lines and b is 186. They converged almost line for
  line: the same `Stats` struct with defaults, the same `parse` returning
  `Entry ! Problem` through a `cut`/`??` chain, and the same report.
- **mini:** a is 798 lines in 7 files and b is 694. Both own the tree with
  `Box` and `List` children and both thread `Pos`. They diverged in the
  checker. a puts everything in a `Checker` struct with `mut self` methods
  and clones each signature to escape a borrow conflict. b borrows the
  maps in a `view struct Scope` and passes `diags` as a `mut` parameter.
  When two writers each take a detour, and not the same one, the
  language has no obvious form there.

### Design questions

D1–D4 are adopted (spec 7.3 method footprints, 3.3 value variants, 4.4
implicitly indirect enum fields, 5.11 lent branches) and implemented. The
samples still use the old forms; the next round rewrites them.

| # | Finding | Hit by | Status |
|---|---|---|---|
| D1 | A pass written as methods on a context struct holds a borrow of `self.fns` from `get`, and then `self.error(...)` (`mut self`) conflicts. Writers clone, or split the state into a view struct plus `mut` parameters. | mini a, b (different detours) | Done |
| D2 | A variant that holds one value needs a named field: `Int { v: i64; }`, then `Value.Int{ v = n }` and `n.v`. | mini a, b | Done |
| D3 | Recursive trees need `Box.new` at every node and `.get()` at every use, 14 and 15 times. | mini a, b | Done |
| D4 | `f(if (c) x.get() else y.get())` is `move-out-of-borrow` as a borrowed argument, though each branch alone is valid (3.10). | mini b | Done |
| D5 | Counting by a C-style enum: no variant count, no listing or names, no enum-indexed array. It took a `[4]u64`, `as usize` casts and a table of names. | logscan a, b | Open, with the std work |

### Compiler bugs

All four are fixed; the samples now use the natural forms.

| Bug | Hit by | Status |
|---|---|---|
| A tuple literal does not copy `&T` parts (7.3); a struct literal does: `xs.push((k, v))` over a `Map`. | logscan a, b | Fixed |
| `.Variant` in a tuple literal is `missing-expected-type` when the expected type is `?(E, usize)`. | mini a, b | Fixed |
| A `&usize` is not accepted as an index (`index-not-usize`), though it is accepted as an operand of `+`. | mini a, b | Fixed |
| Stack frames grow with the number of `match` arms (`Interp.eval` 4–5 KB), so about 400–600 nested calls overflow 8 MB. Arms' temporaries should share slots. This matters for the self-hosted compiler too. | mini a, b | Fixed: temporaries are declared in C blocks (bootstrap/DESIGN.md 6). With gcc, mini a's `Interp.eval` frame went from 5,552 to 1,312 bytes, and mini b's from 4,544 to 1,168. Each nested mini call takes three of those frames, so the 8 MB main stack holds about 2,100 nested mini calls with gcc (2,300 for b) and 4,100 with clang (4,300 for b), not yet 5,000. Of what is left, 280 bytes a frame are the by-value parameters `self`, `e` and `env`, copied for each call. |

### Standard library

| Gap | Hit by |
|---|---|
| `{}` of an `IoError` prints the derived struct dump, not a message. `EISDIR` is `Other`, and reader errors lose `path`. | all four |
| `Reader.take_line` fails the whole read with `TooLarge` on a line longer than the buffer. | logscan a, b |
| `std/math` (checked arithmetic, `i64` limits) and `std/cli` are Core in std.md 2, but neither is in `lib/std`. | mini a, b; logscan (cli) |
| No `min`/`max`, no `Ordering.then`. | logscan a, b |
| No `Timestamp.truncate`, no whole seconds from a `Duration`, and `Duration / Duration` stays a `Duration`. | logscan a, b |
| No `str.strip_suffix` returning `?str`, no ASCII byte classes, no `Map.contains`. | logscan a, b; mini a, b |

### Docs

- `try` covers calls nested as arguments: `try xs.push(p.item())`. mini a
  thought it needed two statements.
- `if let (x = o)`, not `if (let (x = o))`. Both logscan writers tried the
  wrong form, and the diagnostic could name the right one.
- `fs.open(path, .{})` opens for reading. One writer wasn't sure and wrote
  `.{ read = true }`.
- When a parameter needs `move`: logscan a wrote `e: move Entry` for a
  struct of `str`s, which is copied anyway.
- `spawn (stack = n)` is missing from the cheatsheet.
- Reserved words a compiler wants as names: `scope`, `type`, `match`,
  `ref`, `in`.

## Round 2: mini c and d (2026-10-28)

Two more independent rewrites of mini, after D1–D4. Their checkers
converged almost line for line (`struct Checker { fns: Map[str, Sig];
diags: List[Diag]; }`, `mut self` methods, one `sort.stable_sort_by`), which
confirms D1.

### Language

| Finding | Hit by | Status |
|---|---|---|
| L1: `return try f()` and `fail e` are not accepted after `??` or `catch` or in a match-expression arm, where `return x` alone is. Widening the grammar's `jump` to a full expression stays LALR(1) conflict-free. | c, d | Done (9b1b703) |
| L2: no empty array literal: `[_]{}` was `cannot-infer-type`. | d | Done: `[_]{}` is a `[0]T`, typed from context (d83fb2f) |
| L3: fields shared by every variant (a position on each `Expr`). c's wrapper `struct Expr { pos: Pos; kind: ExprKind; }` reads well; a docs item. | d | Docs |
| `,` and `;` between match arms are easy to swap. | c, d | Docs |

### Compiler

- The main task ran on the OS's 8 MB stack, and a mini call took about
  3 KB of frames. Both writers ran the evaluator in `spawn (stack = 1 << 30)`
  as a `// WORKAROUND:`. Fixed: main runs on a 1 GiB stack, and large
  borrowed arguments pass by pointer (15fc6cb); mini now recurses about
  385,000 levels. The workarounds can go.
- Field access through `&&T` dereferences only once: with
  `Map[str, &FnDecl]`, `m.get(name)!.body` fails. Spec 7.3 says field
  access dereferences automatically. Open.

### Standard library

`std/math` and `i64.MIN`/`i64.MAX` (both), `Map.contains` and
insert-if-absent (both), and `IoError` printing as a struct dump, now hit
by every writer in both rounds.

### Docs

`&xs[i]` for an element that isn't copied; the precedence of
`spawn (...) f(x).join()`; bare variant names in patterns (`Num(n)`, not
`.Num(n)`) as the one form.

## Round 2: kv and nbody (2026-10-28)

Two writers each, from the first briefs with exact binary and numeric
output, and the first apps written from the 3,000-word cheatsheet. All four
pass every test; the nbody output is bit-identical for any worker count.
The pairs converged: both kv writers cut a torn tail by rewriting through
`.tmp`, and both nbody writers hold the bodies as one `List` per quantity
and put each `parallel for` in a free function over slices.

### Language

| Finding | Hit by | Status |
|---|---|---|
| K1: a `catch` handler can't choose between a value and `fail`: `fs.read(p) catch (e) if (e.kind == .NotFound) List[u8].new() else fail ...` is a syntax error, since a jump can't be an `if` branch. Allowing a jump as an `if`-expression branch and an `if` expression as a handler stays LALR(1) conflict-free. | kv a, b | Done (e27c890) |
| K2: `parallel for` and `par.reduce` closures can't use a collection that is a field (`self.xs[i]`): `non-kernel-type`. Spec 11.6 and 12.2 don't say whether a field path is "a collection from the enclosing scope". | nbody a, b | Done (e27c890) |
| K3: `f() catch null` is a `type-mismatch` in a `?T` context, so an error union has no short conversion to an optional (Zig's `catch null`, Rust's `.ok()`). | nbody b | Done (e27c890) |
| K4: a mutable slice of a `List` field can't be bound to a local: `var xs: []mut f64 = self.xs[..];`. | nbody a | Open |
| `0..if (c) a else b` needs parentheses, since `if` binds loosest. | nbody b | As designed |

### Standard library

Every writer in this round hit at least two of these:

- `std/math` is missing. Kernel code has no `sqrt`, and C's needs
  `unsafe`, so both nbody writers wrote a correctly rounded software
  `sqrt`, which made the run 5 to 10 times slower and missed the brief's
  timing. `math.truncate[u8]` is also missing, so byte encoding masks with
  `& 0xFF` first.
- `File` has no `set_len` (truncate), `sync` (fsync) or `write_all`. Both
  kv writers rewrote the whole file to drop a torn tail, and wrote records
  through `Sink.drain` or a 1 MiB `io.Writer`.
- `IoError` prints as a struct dump (now hit by every writer in both
  rounds), a `File` doesn't keep its path for errors, and EISDIR is
  `Other`.
- No little-endian helpers, no `List` append of a slice, no CRC-32.
- No `min`/`max`, no `is_ascii_digit`; `parse_int` accepts a leading `+`.

### Compiler and runtime

- `io.print` output to a file is held until exit and written in one
  `write`, though std.md 4.4 says each call is written atomically. Nothing
  is lost (it is flushed on panic and stays ordered with `eprint`). Open.

### Docs

- Fixed: spec 11.6's `par.reduce` example used an undefined `add`; the
  cheatsheet now says a derived `Format` prints strings unquoted.
- The cut cheatsheet covers none of nbody's subject (SIMD, kernels,
  `par.reduce`, `{:e}`), by design; both writers found it in the spec.
  It doesn't mention `io.eprint`, `os.exit`, `match` on string literals,
  or `if let ... else`, which all writers used.
- Briefs: nbody's GPU claim should note that some GPUs lack `f64`; kv
  doesn't say which path a failed rename names; neither covers
  arguments that aren't UTF-8.

### After the std batch and K1–K3 (2026-10-28)

The apps were updated to the new features (std/math, `T.MIN`/`T.MAX`,
`File.set_len`/`write_all`/`sync`, `std/encoding`, `List.extend_from`,
the catch-or-fail `if` handler, `catch null`, field paths in kernels, the
1 GiB main stack). Every `// WORKAROUND:` is gone, each app lost 15 to 53
lines, and nbody's scale case went from 1.1–2.5 s to about 0.3 s on 4
workers. nbody a moved its loops back into `Bodies` methods over
`self.pos`, the form its writer had called the obvious one.

Open:

- Briefs: `IoError` now prints its path (`read data.kv: is a directory`),
  so the briefs' `kv: <path>: ` and `mini: <file>: ` prefixes printed the
  path twice. Fixed: the briefs say `kv: ` and the error, and kv's `Io`
  variant is now `Io(io.IoError)`, without its own path.
- mini: BRIEF.md and reference.py disagree on `MIN % -1` (the reference
  reports an overflow; the brief and both new apps give 0). Untested.
- mini has no `tests.py`; a runner should be added like kv's and nbody's.

### From std/json (Vector, 2026-10-28)

Open, borrow checker:

- F6: inside `Decoder.numeric(mut self)`, a local
  `Tokens.new(text.bytes(), self.options)` over a local string `text` is
  rejected as `borrow-not-from-source`, though the view never leaves the
  call. Moving it into a free function taking `text: str` is accepted.
- F7: `if let (t = self.cached) { self.cached = null; return t; }` on a
  copyable optional field is a borrow conflict; copying the optional to a
  local first is accepted. Matching a copyable payload should copy it.
