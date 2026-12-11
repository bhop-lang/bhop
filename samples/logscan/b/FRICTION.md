# logscan (b): friction log

Ordered by how much each one hurt.

## 1. A tuple literal does not copy out of `&T` parts (compiler)

```c
for ((name, count) in stats.components) { ranked.push((name, count)); }
// error[type-mismatch]: expected `(str, u64)`, found `(&str, &u64)`
```

Map iteration binds `&str` and `&u64`. Spec 7.3 ("Reference types") says a
`&T` of an implicitly copied type gives a copy where a `T` is expected,
including "a part of a literal whose type is known" and a binding with the
type written. bhopc does this for a struct literal but not for a tuple
literal. Minimal repro:

```c
import "std/io";
struct P { a: str; b: u64; }
pub fn main() {
    var m: Map[str, u64] = .new();
    _ = m.insert("x", 1);
    var xs = List[(str, u64)].new();
    var ps = List[P].new();
    for ((k, v) in m) {
        ps.push(P{ a = k, b = v });      // accepted
        let t: (str, u64) = (k, v);      // rejected: type-mismatch
        xs.push((k, v));                 // rejected: type-mismatch
    }
    io.print("{} {}\n", xs.len(), ps.len());
}
```

Workaround in main.bhop: copy each part into a typed `let` first.

**Fixed** in bhopc: `ranked.push((name, count))` compiles, and main.bhop uses it.

## 2. `IoError` prints as a struct dump (std)

```c
io.eprint("logscan: {}: {}\n", path, e);
// logscan: nosuch.log: IoError{ kind = NotFound, op = Open, path = nosuch.log, os_code = 2, detail = null }
// logscan: /: IoError{ kind = Other, op = Read, path = null, os_code = 21, detail = null }
```

`IoError` uses the derived `Format`, so the one thing every CLI does with an
I/O error, print it, gives debug output. Wanted: `no such file or directory`
(strerror-like text, or `open nosuch.log: not found`). Also, `EISDIR`
classifies as `Other`, and errors from `Reader` reads have `path = null`
because the `Reader` does not know the path. docs/std.md 4.3 does not say
what `{}` of an `IoError` prints.

## 3. `Reader.take_line` fails on a line longer than its buffer (std)

```c
var r = io.Reader.new(f, 65536);
let bytes = try r.take_line() ?? break;
```

A line longer than the capacity fails the whole read with `TooLarge`
(tried with a 70,000-byte line), so a log scanner that should skip or report
one bad line instead aborts. There is no way to say "give me the line, grow
if needed" or "skip the rest of this line". Wanted a growing variant, or
`take_line` returning a truncated line plus a flag. `skip_until(b'\n')`
exists, but `take_line` has already consumed part of the line by then, so
recovering the line number and continuing is awkward. The size limit is
not mentioned next to `take_line` in docs/std.md.

## 4. No way to name or iterate the variants of a C-style enum (language/std)

```c
enum Level: u8 { Error; Warn; Info; Debug; }
const LEVEL_NAMES = [_]{ "ERROR", "WARN", "INFO", "DEBUG" };
...
for (i, n in LEVEL_NAMES) { if (n == name) { return i as Level; } }
...
levels: [4]u64;                         // by Level
self.levels[e.level as usize] += 1;
```

Parsing a level from its name, printing it, and counting per level need a
parallel name table, a hard-coded `4`, and `as` casts both ways. Wanted:
`Level.variants()` (or `for (l in Level)`), a name of a variant, and an
array sized by an enum. Derived `Format` prints `Error`, not `ERROR`, so
it does not help here.

## 5. No floor division, and no truncation of a `Timestamp` (std)

```c
let per_minute = time.MINUTE as i64;
let ns = t.nanos();
var into = ns % per_minute;
if (into < 0) { into += per_minute; }     // floor, also before 1970
return time.Timestamp.from_nanos(ns - into);
```

Bucketing by minute is common in log tools. Wanted
`t.truncate(time.MINUTE)`, or at least `i64.rem_euclid` / `div_floor`.

## 6. `Duration / Duration` is a `Duration`; no whole-seconds accessor (language/std)

```c
let secs = (last.since(first) / time.SECOND) as i64;
io.print("span: ... ({:02}:{:02}:{:02})\n", secs / 3600, secs / 60 % 60, secs % 60);
```

Dividing a distinct type by itself keeps the distinct type, so the
count of seconds is typed as a `Duration` (90 "nanoseconds") until the
`as`. Wanted `d.secs()` (and maybe `{}` of a `Duration` printing
`48m8s`); `{}` of a `Duration` prints raw nanoseconds.

## 7. Min/max of an optional running value (std)

```c
if (self.earliest == null || e.at < self.earliest!) { self.earliest = e.at; }
if (self.latest == null || e.at > self.latest!) { self.latest = e.at; }
```

There is no predeclared `min`/`max` (the cheatsheet even defines its own
`max` in an example). Wanted `self.earliest = min(self.earliest ?? e.at, e.at);`.

## 8. Sorting by two keys (std)

```c
sort.sort_by(mut ranked, fn(a, b) => if (a.1 != b.1) b.1.cmp(a.1) else a.0.cmp(b.0));
```

Works, but `Ordering` has no `then`, so a tie-break is an `if` expression
that repeats the comparison. Wanted `b.1.cmp(a.1).then(a.0.cmp(b.0))`.

## 9. No `strip_suffix` on `str` (std)

```c
if (!token.ends_with(":")) { return null; }
let name = token[..token.len() - 1];
```

Wanted `let name = token.strip_suffix(":") ?? return null;`. `cut`
exists, but splits at the first `:`, not the last.

## 10. Near-miss: `if (let (...))` (compiler, diagnostics)

```c
if (let (first = stats.earliest)) {
// error[syntax-error]: expected an expression, found `let`
```

My guess from the "parentheses are mandatory" rule; the cheatsheet does
show `if let (v = opt)`. The diagnostic could name the right form:
"write `if let (first = ...)`".
