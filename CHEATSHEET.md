# BunnyHopper cheatsheet

[Spec](spec/README.md) · [Grammar](spec/A-grammar.md) · [Library](docs/std.md)

## Discovering APIs

Do not guess standard library or `pkg/*` signatures — ask `bhopc info`:

```sh
bhopc info                 # root index: tutorial, cheatsheet, spec, topics, std/*, pkg/*
bhopc info tutorial        # brief walkthrough of idiomatic BunnyHopper
bhopc info spec            # language specification overview and chapter list
bhopc info spec 07-memory  # read a specific spec chapter (or 'spec memory', 'spec grammar')
bhopc info str             # builtin type and all its UTF-8 methods
bhopc info std/fs          # module summary
bhopc info fs.Options      # type, public fields/variants, and methods
bhopc info formatting      # reference topic (scoped, concurrency, kernels, c-interop, directives)
bhopc info --search utf8   # search names, signatures, and docs
bhopc info --in src Foo    # include local modules (or set `info-root` in bhop.manifest)
```

## Program shape and bindings

```c
import "std/io";
import "geometry/shapes" as sh;

pub fn main() {
    let x = 10;                        // i64; literals take context type (else i64 / f64)
    var count: u32 = 0;
    count += 1;
    const N: usize = 64;
    let primes = [_]{ 2, 3, 5, 7 };    // [4]i64
    let (q, r) = (17 / 5, 17 % 5);
    var names = List[str].new();
    let ids: List[u8] = .new();        // '.new()', '.Variant', '.{ ... }' take expected type
    names.push("ada");
    io.print("{} {} {} {}\n", x, count, q + r, N);
}
```

- Modules are directories of `.bhop` files; declarations are private unless `pub`.
- `pkg/...` imports bundled packages (local modules win). `main` returns `void`, `i32`, or `void ! Error`.
- Module-level `let` requires a type and a constant: `let VERSION: str = "1.0";`.

- `const VERSION = @define("PACKAGE_VERSION", "dev");` reads a compile-time string.
  `-DKEY=value` overrides `define KEY value` in `bhop.manifest`, then package metadata.
- In `@when`, use `@defined("DEBUG")` (`-DDEBUG` sets `1`), `@define("LEVEL", "0") >= 3`
  for integers, `@define("MODE") == "dev"` for strings, or `@version("PACKAGE_VERSION") >= "1.9.0"` for versions.

## Types and kinds

| Write | Kind | Meaning |
|---|---|---|
| `i8`…`i128`, `u8`…`u128`, `usize`, `f32`, `f64`, `bool`, `char` | plain | copied; indexes and lengths are `usize` |
| `[N]T`, tuples, structs and enums of plain parts | plain | copied |
| `?T`, `T ! E` | as `T` | a `T` or `null`; a `T` or an error `E` |
| `List[T]`, `Map[K, V]`, `Box[T]`, `File`, types with `drop` | owned | moved; copied only by explicit clone |
| `str`, `shared T`, `shared dyn I`, `shared fn(A) R` | counted | copying retains a handle; contents read-only |
| `[]T`, `[]mut T`, `dyn I`, `fn(A) R`, `do(A)`, `Scope` | parameter-only | the whole type of a parameter, never a local/field/result |
| `&T`, `&mut T`, structs holding references | scoped | init at declaration, never reassigned or stored (`bhopc info scoped`) |

- Parameter-only types cannot be bound to locals (`let s = xs[1..];` is `parameter-only-type`).
  Pass slices directly as arguments: `sum(xs[1..])` or `zero(mut xs[1..])`.

## Strings and UTF-8

`str` is always valid UTF-8 and reference-counted. `s.len()`, `s[i]`, `s[i..j]` and `s.find()` use **Unicode scalars**.
Use `s.as_bytes()[i]`, `s.byte_len()` and `s.slice_bytes(i, j)` for exact byte offsets.

Use `s.prefix_bytes(n)` or `s.suffix_bytes(n)` for a byte budget. For parsing, prefer text methods:

```c
fn parse_header(line: str) ?(str, str) {
    let trimmed = line.trim();
    if (!trimmed.contains(":")) { return null; }
    let (k, v) = trimmed.cut(":") ?? return null;
    let tail = v.trim().suffix_bytes(24);           // UTF-8 safe; never `slice_bytes` arbitrary offsets
    let b0 = if (tail.byte_len() > 0) tail.as_bytes()[0] else 0;
    var out_v = StringBuilder.new();
    out_v.push_str(k.trim().to_ascii_lower());
    out_v.push_str("=");
    out_v.push_str(v.trim());
    if (b0 == b'#') { return null; }
    return (k.trim(), out_v.to_str());
}
```

- **Iterate safely**: use `s.chars()` for Unicode scalars (`char`), `s.char_indices()` for `(scalar_index, char)`,
  and `s.as_bytes()` only when intentionally working on raw bytes. Never sort or reverse raw bytes of a `str`.
  `s.slice_bytes(i, j)` panics (`not-char-boundary`) if `i` or `j` splits a multi-byte UTF-8 sequence — only pass known char boundaries (e.g. from `find_bytes`).
- **Search and split**: `cut`, `split`, `lines`, `fields`, `trim`, `starts_with`, `ends_with`, `contains`, `replace`
  all preserve UTF-8 boundaries (`bhopc info str`).
- **Build strings**: there is no `+` on `str`. Use `StringBuilder` (`push_str`, `push_byte`, `push_char`, `push_utf8`, `to_str`)
  for loops/assembly (`bhopc info StringBuilder`), or `fmt.str("{}-{}", a, b)` for one-shot formatting.
- **Validate raw bytes**: `str.from_utf8(b)` / `str.from_utf8_owned(move list)` return `str ! Utf8Error`.

## Structs, enums, distinct types

```c
struct Vec2: Eq { x: f32; y: f32; }                 // fields end with ';'
pure fn Vec2.eq(self, o: Vec2) bool { return self.x == o.x && self.y == o.y; }

pub struct Config { pub threads: u32 = 4; pub name: str; }

enum Shape {
    Circle { center: Vec2; r: f32; }                // payload variant
    Rect { min: Vec2; max: Vec2; }
    Empty;                                          // unit variant
}

enum Expr { Num(i64); Add { l: Expr; r: Expr; } }   // value variant; recursive without Box
enum Color: u8 { Red = 1; Green; Blue; }            // C-style: Green is 2
type Meters = distinct f64;

fn literals() {
    let p = Vec2{ x = 1, y = 2 };                   // '=' in initializers, never ':'
    let cfg = Config{ name = "x" };                 // threads defaults to 4
    let t: Shape = .Rect{ min = p, max = p };
    let d = 3.5 as Meters;                          // distinct types convert only with 'as'
    io.print("{} {} {}\n", p.eq(p), cfg.threads, d as f64);
}
```

- Listing `: Eq`, `Ord`, `Hash`, `Clone`, `Format`, `Encode`, or `Decode` only **checks**
  that the type declares the methods (`eq`, `cmp`, `clone` are `pure fn`). Write them or use `tools/derive`.
- Tuples, arrays, and optionals have no methods and conform to no interface.

## Functions, modes, and moves

```c
fn add(a: i32, b: i32) i32 { return a + b; }        // return type follows ')', no '->'
fn bump(n: mut u32) { n += 1; }                     // mutates caller's place
fn consume(xs: move List[i32]) usize { return xs.len(); }

struct Counter { n: u64; }
fn Counter.new() Counter { return Counter{ n = 0 }; }
fn Counter.get(self) u64 { return self.n; }
fn Counter.inc(mut self) { self.n += 1; }

fn ownership(obj: mut Holder, a: mut Node, docs: mut List[Doc]) {
    var c = Counter.new();
    c.inc();                                        // no marker on receivers
    var n: u32 = 0;
    bump(mut n);                                    // 'mut' written at call site
    var x = List[i32].new();
    let y = move x;                                 // owned local: must write 'move'
    _ = consume(move y);
    let items = take(mut obj.items);                // move out of a place, leaving zero value
    let old = replace(mut obj.name, "new");         // move out, put replacement in
    swap(mut a.left, mut a.right);                  // exchange two disjoint places
    docs.push(docs[0].clone());                     // overlap fix: clone, take, or swap
    docs.swap(0, 1);
    io.print("{} {} {} {}\n", c.get(), n, items.len(), old);
}

// Read params borrow owned/drop types in place (no copy, no drop). `&T` / `?&T` cannot be returned.
fn draw_mesh(prog: Prog, m: Mesh, texs: []?Tex, tid: usize) {
    if let (t = texs[tid]) { prog.bind(t); }        // borrows owned ?Tex in place; no take/move
    prog.draw(m);
}

fn render_node(w: mut Win, mid: usize, tid: usize) {
    // Calling `w.draw(w.meshes[mid])` with `mut self` overlaps on `w`;
    // pass disjoint fields (or use read `self`) instead of `take` + `move` (which drops `m`!).
    if let (m = w.meshes[mid]) {
        draw_mesh(w.prog, m, w.textures[..], tid);  // [..] views List as []T; m stays owned
    }
}
```

- **Modes**: read `x: T` (default, by reference — never copies), `mut`, `move`. Omitted result is `void`.
- **Move markers**: write `move x` to move an owned local in assignments, `move` params, literals, `return`, `try`, `??`, `catch`.
  Method receivers (`buf.finish()`) and fresh temporaries need no `move`.
  `uninit` parameters (`dst: uninit T`, called `f(uninit x)`) start uninitialized, must be assigned before normal return, and drop on `fail` if initialized.
- **Places**: nothing moves directly out of a collection element, read/`mut` param, match binding, `Box`, or `shared`
  (`move-out-of-place`); use `take`, `replace`, or `swap`.
- **Overlap rule**: call operands must not overlap with `mut`/`move` (sequence elements count as one place; struct fields are separate).
  Variables used by a `do` block or `fn` literal are operands: `for (x in xs) { xs.push(x); }` is an error.
  Overlapping plain/counted operands copy; owned ones fail with `overlapping-arguments` — fix with `.clone()`, `take`, or `swap`.

## Control flow and match

```c
fn control(xs: []i32, n: usize, s: Shape, kind: Kind, broken: bool) f32 {
    if (n == 0) { return 0; }                       // parentheses and braces are mandatory
    let sign = if (n > 10) -1 else 1;               // no ?:, no block branches
    var i: usize = 0;
    while (i < n) { i += 1; }                       // no do/while
    for (k in 0..n) { io.print("{}\n", k); }        // 0..n-1; 0..=n includes n
    for (j, v in xs) { io.print("{}: {}\n", j, v); }
    let label = match (kind) {                      // exhaustive; every arm ends with ','
        .Dir, .File => "d",                         // multi-pattern uses ',', never '|'
        .Link if (broken) => "!",
        _ => "-",
    };
    io.print("{} {}\n", sign, label);
    match (s) {
        Circle(c) => { return 3.14159 * c.r * c.r; },
        Rect(r) => return (r.max.x - r.min.x) * (r.max.y - r.min.y),
        Empty => {},
    }
    return 0;
}
```

- `for (mut x in xs)` mutates in place; `for (x in move xs)` consumes `xs`. Labeled loops: `outer: for (...) { break outer; }`.
- Error-union patterns require `ok(p)` / `err(p)`. `match (mut e)` makes bindings mutable places.
- `if let (Circle(c) = s) { ... }` matches one pattern (no `while let`). String literals match; string ranges do not.
- Use `std/hint` (`hint.likely(cond)`, `hint.unlikely(cond)`) when you know which path dominates. Benchmark `@optimize(prefer_branches)` vs `@optimize(prefer_selects)` on representative data shapes and distributions.
- Use `@expect_codegen(no_spills, no_bounds_checks, max_stack = 32, max_code_size = 128)` to flag regressions in hot functions. Expectations check the result without changing it; inspect `--stats=json` for details.

## Blocks and iteration

BunnyHopper uses `for` loops and `do` blocks instead of iterator chains (`.iter().map().filter()`).

```c
struct Bag { items: List[i64]; }
fn Bag.each(self, body: do(i64)) {
    for (x in self.items) { if (!body(x)) { return; } }   // false: block stopped
}

fn blocks(b: Bag, m: mut Map[str, u64]) ?i64 {
    for (x in b) { io.print("{}\n", x); }                 // calls b.each()
    m.upsert("hits", 0) do (mut n) { n += 1; };           // one lookup, in place
    for (k, mut v in m) { v = 0; }
    b.each() do (x) {
        if (x < 0) { continue; }                          // ends this run
        if (x > 100) { return x; }                        // leaves blocks()
    };
    return null;
}
```

- A fallible traversal uses `try for (chunk in reader) { ... }`. A buffered reader lends nonempty chunks until EOF.
- Block syntax: `f(args) do (x, mut y) { ... };` — repeat parameter modes (`mut`), never types; `do ()` for zero args.
- Inside a block: `break` stops the call, `continue` ends the iteration, `return`/`try` leave the enclosing function.
- See `bhopc info Map`, `bhopc info List`, `bhopc info std/seq`, `bhopc info std/maps` for container APIs.

## Optionals and errors

```c
enum ParseError: Format { Empty; BadDigit { at: usize; } }

fn parse_u32(s: str) u32 ! ParseError {
    if (s.len() == 0) { fail .Empty; }
    var n: u32 = 0;
    for (i, ch in s.as_bytes()) {
        if (ch < b'0' || ch > b'9') { fail .BadDigit{ at = i }; }
        n = n * 10 + (ch - b'0') as u32;
    }
    return n;
}

fn run(path: str, name: ?str) void ! Error {
    defer io.print("done\n");                       // runs on any exit (`errdefer` only on error)
    let text = fs.read_to_str(path) catch (e) fail Error.from[io.IoError](e);
    let n = parse_u32(text.trim()) catch (e) fail Error.from[ParseError](e);
    let port = parse_u32("80") catch 8080;          // fallback value
    let key = name ?? "anonymous";                  // also '?? return', '?? fail ...'
    if let (who = name) { io.print("hi {}\n", who); } // ?T unwraps directly (no `Some`)
    match (parse_u32(key)) {                        // lowercase `ok`/`err`, never `Ok`/`Err`
        ok(v) => io.print("{}\n", v),
        err(_) => {},
    }
    io.print("{} {} {}\n", n, port, key);
}
```

- Return `T ! E` for recoverable failures; a panic in any task aborts the process without cleanup.
- `try` binds loosest and unwraps every error union in its expression (`try a + f()`), preserving the error type.
- Convert error types explicitly with `catch (e) fail ...` (`bhopc info Error` for `Error.from`, `context`, `downcast`).
- Optionals use `??`, `if let`, `a?.b`, `a!` — never `try`. `a?.b = 1` is an error: use `if let`.
- `defer stmt;` runs at block exit; `errdefer stmt;` runs only on an error return.

## Operators and conversions

- Operators apply to built-in types only (numbers, `bool`, `char`, `str`, vectors, raw pointers, unit-only enums, distinct numeric types).
  Aggregates and collections use `a.eq(b)`, `a.cmp(b) == .Less`; `s is .Circle`, `s is not .Empty` test variants.
- No implicit widening or signed/unsigned mixing: `a + (b as i32)`. `as` binds tighter than `*`; bitwise tighter than comparison.
- `+ - *` trap on overflow (`+% -% *%` wrap; `kernel fn` wraps); `/` and `%` trap on zero. Float-to-int `as` truncates, then traps if out of range. Limits: `i64.MAX`.

## Generics, interfaces, and closures

```c
interface Shape { fn area(self) f32; }
struct Circle: Shape { r: f32; }
fn Circle.area(self) f32 { return 3.14159 * self.r * self.r; }

fn total[T: Shape](xs: []T) f32 {                   // static dispatch
    var sum: f32 = 0;
    for (x in xs) { sum += x.area(); }
    return sum;
}
fn describe(s: dyn Shape) { io.print("{}\n", s.area()); }   // dynamic dispatch

fn closures(xs: mut List[i64]) {
    var seen: u32 = 0;
    xs.retain(fn(x) { seen += 1; return x > 0; });          // fn: borrows seen in place
    let square = fn(x: f64) => x * x;                       // shared fn: write param types
    let show: shared fn(i64) = fn(e) { io.print("{} {}\n", seen, e); };
    show(square(2.0) as i64);
}
```

- Constraints: `[K: Eq + Hash, V]`; constants: `[N: usize]`. A generic `T` is move-only unless `T: Plain`.
- Calls infer omitted type arguments from arguments; write any arguments a call cannot infer (`math.max[i32](a, b)`).
- `fn(A) R` literals borrow caller variables and cannot be stored. `shared fn(A) R` is the stored kind (fields, collections, `spawn`) and copies/moves read-only captures. Write `pure fn(...)` when a `pure fn` type is expected.

## Concurrency and sharing

```c
fn concurrency(a: []u8, d: Doc) {
    let s = share(d.clone());                       // counted immutable share
    io.print("{}\n", (*s).title);
    var mine = unshare(s);                          // unique owner again (clones if shared)
    mine.title = "new";
    task_scope {
        let first = spawn checksum(a);              // overlapping read loans are fine
        let second = spawn checksum(a);
        io.print("{} {}\n", first.join(), second.join());
    }
}
```

- Shared data is deeply immutable. Use `Slab` (`bhopc info pkg/collections`) for graphs and handle tables, and `Box[dyn I]` for owned polymorphism.
- More in `bhopc info`: `formatting`, `scoped`, `concurrency` (`select`, `sync.spsc`, `par.map`, `parallel`), `kernels`, `c-interop`, `directives` (`@when`, `@embed_*`, `tools/derive`).

## Mistakes

| Habit from another language | BunnyHopper |
|---|---|
| `if x > 0 { ... }`, `if (x) f();` | `if (x > 0) { f(); }`: parentheses and braces |
| `let mut x = 0;` | `var x = 0;` |
| `for (int i = 0; i < n; i++)`, `i++` | `for (i in 0..n)`, `i += 1;` |
| `[1, 2, 3]`, `vec![1, 2, 3]` | `[_]{ 1, 2, 3 }`, `seq.from[i64]([_]{ 1, 2, 3 })` |
| `Vec<T>`, `Option<T>`, `Result<T, E>` | `List[T]`, `?T`, `T ! E` |
| `s[i..j]` on arbitrary byte offsets, `s + t` | `s.chars()`, `s.cut()`, `s.split()`, `StringBuilder`, `fmt.str` |
| `f()?`, `try f() + try g()` | `try f()`, `try f() + g()`: one prefix over the expression |
| `opt.unwrap()`, `None`, `Some(x)`, `Ok(v)` | `opt ?? default`, `null`, `if let (x = opt)`, `ok(v)` / `err(e)` |
| `Point { x: 1, y: 2 }` | `Point{ x = 1, y = 2 }` |
| `enum E { A, B(i32, u8) }` | `enum E { A; B { v: i32; w: u8; } }`; one value: `B(i32);` |
| `f(&mut x)`, `&x`, `fn f(x: &T)` | `f(mut x)`, `f(x)`, `fn f(x: T)`: modes, not references |
| `fn get(self, i: usize) ?&T` | `&T` cannot be returned; pass `x: T` or `if let (v = xs[i])` |
| `take(mut xs[i])` just to read a `drop` type | `if let (v = xs[i]) { draw(v); }` (pass disjoint fields if `mut self` overlaps) |
| `A | B => ...` in `match` | `A, B => ...` (comma, not pipe) |
| `let s = &xs[1..];`, a field `s: []u8` | pass `xs[1..]` as an argument; store `List[u8]` or `str` |
| `m.iter().filter(p).map(f)` | `for (k, mut v in m) { ... }`: loops and `do` blocks |
| `List.new()`, `max(a, b)` | `List[i32].new()`, `math.max[i32](a, b)` |
| `a == b` on structs, lists, tuples | `a.eq(b)`; `a.cmp(b) == .Less` |
| `h.x`, `b.m()` on `shared` or `Box` | `(*h).x`, `(*b).m()` |
| `#[derive(Eq)]`, `: Eq` generating `eq` | write `eq`, or run `tools/derive` |
| `?` / `.into()` converting error types | `catch (e) fail Error.from[E](e)` |
| `A => x = 1,` or `A => f();` as a match arm | `A => { x = 1; },` and `A => f(),` |
| `fn mk() fn() i32`, a field `f: fn()` | `shared fn() i32`, `f: shared fn()` |
| `%d`, `{0}` | `{}`, `{:x}`, in order (`bhopc info formatting`) |
| reserved words as names (`match`, `type`, `move`, `in`, `is`, `not`, `do`, `shared`) | `kind`, `ty`, `target`, `sh` |
