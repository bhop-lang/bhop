# BunnyHopper tutorial

A brief walkthrough of writing idiomatic BunnyHopper. For a quick syntax card run
`bhopc info cheatsheet`; for exact rules run `bhopc info spec`.

## 1. Your first program

A BunnyHopper module is a directory of `.bhop` files. Declarations are private to
their module unless marked `pub`.

```c
import "std/io";

pub fn main() {
    io.print("hello, {}\n", "bhop");
}
```

Build and run with `bhopc build` / `bhopc run`, or format with `bhopc fmt`.

## 2. Bindings, structs, and enums

`let` binds an immutable name; `var` binds a mutable one. Literals infer their
type from context (defaulting to `i64` and `f64`).

```c
struct User {
    name: str;
    score: u32 = 0;                       // default field value
}

enum Status {
    Active;
    Banned { reason: str; }
    Pending(u32);                         // single-value variant
}

fn describe_user() {
    let u = User{ name = "ada" };         // '=' in struct literals, ';' in defs
    let st: Status = .Pending(3);         // '.' infers the enum type
    match (st) {                          // exhaustive; every arm ends with ','
        Active => io.print("{} is active\n", u.name),
        Banned(b) => io.print("banned: {}\n", b.reason),
        Pending(days) => io.print("pending {}d\n", days),
    }
}
```

## 3. Strings and UTF-8

`str` is always valid UTF-8 and reference-counted. `s.len()` and `s[i..j]` count Unicode scalars.
For example, `"aéz"[1..2]` gives `"é"`. Use `s.byte_len()` and `s.as_bytes()` for binary formats.
Always prefer BunnyHopper's standard UTF-8 safe string methods (`bhopc info str`):

```c
fn normalize_tag(raw: str) ?str {
    let clean = raw.trim();
    if (clean.len() == 0) { return null; }
    let (key, val) = clean.cut("=") ?? return null;
    var sb = StringBuilder.new();
    sb.push_str(key.trim().to_ascii_lower());
    sb.push_str(":");
    sb.push_str(val.trim());
    return sb.to_str();
}
```

- Walk characters with `for (c in s.chars())` or `for (off, c in s.char_indices())`.
- Split safely with `cut`, `split`, `lines`, `fields`, `trim`, `replace`.
- Assemble strings with `StringBuilder` (`bhopc info StringBuilder`) or
  `fmt.str("{}-{}", a, b)` — there is no `+` on `str`.

## 4. Ownership, modes, and moves

Instead of `&T` / `&mut T` references everywhere, BunnyHopper uses **parameter modes**:

- `x: T` — read-only borrow (default, never copies).
- `x: mut T` — mutable borrow (call site writes `mut`).
- `x: move T` — transfers ownership (call site writes `move`).

Plain types (`i64`, `bool`, structs of plain parts) copy implicitly. Owned
types (`List[T]`, `Map[K, V]`, `File`, anything with `drop`) require an
explicit `move` marker when transferring a local:

```c
fn add_item(xs: mut List[str], item: str) {
    xs.push(item);
}

fn take_all(xs: move List[str]) usize {
    return xs.len();
}

fn ownership_demo() {
    var names = List[str].new();
    add_item(mut names, "ada");           // mut at call site
    add_item(mut names, "grace");
    let count = take_all(move names);     // names is moved; cannot use again
    io.print("count={}\n", count);
}
```

To move a value out of a struct field or collection element, use `take(mut p)`,
`replace(mut p, new_val)`, or `swap(mut a, mut b)`. Call arguments must not
overlap with a `mut` or `move` operand (the **overlap rule**): fix with
`.clone()`, `take`, or `xs.swap(i, j)`.

## 5. Loops and `do` blocks

BunnyHopper favors plain `for` loops and inline `do` blocks over iterator chains:

```c
fn count_words(text: str) Map[str, u64] {
    var counts = Map[str, u64].new();
    text.fields() do (word) {
        counts.upsert(word, 1) do (mut n) { n += 1; };
    };
    return move counts;
}
```

Inside a `do` block, `continue` ends the current call, `break` stops the
iteration, and `return` / `try` exit the enclosing function.

## 6. Errors and optionals

Return `T ! E` for recoverable failures — panics abort the whole process.
Use `fail` to return an error, `try` to propagate errors across an entire
expression, and `catch` to handle or convert them:

```c
enum LoadError: Format { Empty; Io(io.IoError); }

fn load_first_line(path: str) str ! LoadError {
    let text = fs.read_to_str(path) catch (e) fail LoadError.Io(e);
    let (first, _) = text.cut("\n") ?? (text, "");
    if (first.trim().len() == 0) { fail .Empty; }
    return first.trim();
}
```

Optionals (`?T`) use `??`, `if let (x = opt) { ... }`, `a?.b`, and `a!` —
never `try`. Use `defer` for cleanup at block exit and `errdefer` for cleanup
on error returns.

## 7. Structured concurrency

Every spawned task lives inside a `scope` and finishes before the scope exits.
Multiple workers can read the same input simultaneously without copying:

```c
fn parallel_check(data: []u8) {
    task_scope {
        let a = spawn checksum(data);
        let b = spawn checksum(data);
        io.print("{} {}\n", a.join(), b.join());
    }
}
```

For immutable shared values across tasks, use `share(v)` / `unshare(s)`. For
channels, cancellation, and data-parallel loops, see `bhopc info concurrency`.

## 8. Where to go next

- `bhopc info` — root index of all docs, topics, `std/*`, and `pkg/*`
- `bhopc info cheatsheet` — compact syntax and mistakes reference
- `bhopc info spec` — full language specification and chapter index
- `bhopc info <module>` / `bhopc info <Type>` — live API signatures and fields
- `bhopc info --search <term>` — search across docs and APIs
