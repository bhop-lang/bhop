# logscan (a): friction log

Ranked roughly by how much each one hurt.

## 1. A tuple literal does not copy out of `&T` (compiler)

```
for ((name, n) in s.components) { components.push((name, n)); }
```

`error[type-mismatch]: expected (str, u64), found (&str, &u64)`. Spec 7.3
says a `&T` of an implicitly copied type gives a copy in "a part of a
literal whose type is known", and the struct literal `P{ a = k, b = v }`
does work. The tuple literal does not, neither as a `move` argument nor
in `let t: (str, u64) = (k, v);`. Worked around with two typed `let`s
(marked `WORKAROUND` in main.bhop). Repro:

```
pub fn main() {
    var m: Map[str, u64] = .new();
    _ = m.insert("x", 1);
    var xs = List[(str, u64)].new();
    for ((k, v) in m) {
        let t: (str, u64) = (k, v);   // error: found (&str, &u64)
        xs.push(t);
        xs.push((k, v));              // error: found (&str, &u64)
    }
}
```

**Fixed** in bhopc: `components.push((name, n))` compiles, and main.bhop uses it.

## 2. `IoError` prints as a struct dump (std)

```
io.eprint("logscan: {}: {}\n", path, e);
```

prints `logscan: missing.log: IoError{ kind = NotFound, op = Open, path =
missing.log, os_code = 2, detail = null }`. This is the message every CLI
tool shows its user, and the brief says to print "whatever the I/O error
prints". I wanted `logscan: missing.log: not found` (or the strerror
text). `IoError` derives `Format`; it should have a hand-written one, with
`{:?}` for the dump. Related: reading a directory gives `kind = Other,
op = Read, path = null` (EISDIR is not classified, and the read error
loses the path that the open error had).

## 3. `take_line` fails on a line longer than the buffer (std)

```
var reader = io.Reader.new(file, 64 * 1024);
let raw = try reader.take_line() ?? break;
```

The brief's file "may be larger than memory", which pushes you to the
`Reader`. But its buffer never grows, so one line over 64 KiB makes the
whole scan fail with `IoError{ kind = TooLarge }`. Tested with a 70 KB
line. There is no line reader that grows, or that hands back a too-long
line in pieces, so a robust tool has to pick an arbitrary cap. I wanted
`take_line` into a growing `List[u8]` (Go's `bufio.Reader.ReadLine`
reports `isPrefix`; Rust's `read_line` grows).

## 4. No floor division or start-of-minute (std / language)

```
fn minute_of(t: time.Timestamp) time.Timestamp {
    let per_minute = time.MINUTE as i64;
    let n = t.nanos();
    var rem = n % per_minute;
    if (rem < 0) { rem += per_minute; }     // floor, also before 1970
    return time.Timestamp.from_nanos(n - rem);
}
```

`%` truncates, and there is no `div_floor`/`rem_euclid` on integers, nor
`Timestamp.truncate(d: Duration)`. Wanted `t.truncate(time.MINUTE)`.

## 5. Counting by an enum needs `u8` and `as usize` (language)

```
enum Level: u8 { Error; Warn; Info; Debug; }
levels: [4]u64 = [4]u64{};               // indexed by Level
self.levels[e.level as usize] += 1;
s.levels[Level.Error as usize], s.levels[Level.Warn as usize], ...
```

The enum becomes C-style only so it can index an array, the `4` is
written by hand, and the report line repeats `Level.X as usize` four
times. An array indexed by an enum, or a way to get the variant count,
would remove all of it. `Map[Level, u64]` needs `Hash` and loses the
order of the line.

## 6. No `min`/`max`, so optional extremes are spelled out (std)

```
if (self.earliest == null || e.at < self.earliest!) { self.earliest = e.at; }
if (self.latest == null || e.at > self.latest!) { self.latest = e.at; }
```

`max` appears in spec examples but not in the prelude or std. Wanted
`self.earliest = min(self.earliest ?? e.at, e.at);`.

## 7. No `strip_suffix`, no ASCII class tests (std)

```
if (!token.ends_with(":") || token.len() == 1) { fail .BadComponent; }
let component = token[..token.len() - 1];
...
return (b >= b'a' && b <= b'z') || (b >= b'0' && b <= b'9') || ...
```

Wanted `let component = token.strip_suffix(":") ?? fail .BadComponent;`
(a `?str`, as `cut` is), and `b.is_ascii_lowercase()`,
`b.is_ascii_digit()` on `u8`.

## 8. Tie-breaking comparisons have no `then` (std)

```
sort.sort_by(mut components, fn(a, b) => if (a.1 != b.1) b.1.cmp(a.1) else a.0.cmp(b.0));
```

Works, but wanted `b.1.cmp(a.1).then(a.0.cmp(b.0))` on `Ordering`. Also
no `sort_by_key` with a reversed key, so the descending count needs the
hand-written comparator.

## 9. `Duration` has no seconds accessor (std)

```
let secs = (last.since(first) / time.SECOND) as i64;
```

`Duration / Duration` is a `Duration` (a distinct type keeps its type
through `/`), so the count of seconds is typed as nanoseconds until the
`as`. Wanted `d.seconds() i64` (whole, truncated).

## 10. Near-miss: `if let` parentheses (docs)

I first wrote `if (let (first = s.earliest)) {`, from `if (x) {`:
`syntax-error: expected an expression, found let`. The form is
`if let (first = s.earliest) {`. The cheatsheet shows it, but the
mistakes table could list `if (let ...)` beside `if x > 0`.
