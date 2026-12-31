# Formatting and printing

BunnyHopper formats values through the `Format` interface (`io.print`, `io.eprint`,
`fmt.str`, `StringBuilder.print`, `io.Writer.print`). Placeholders match
arguments strictly in order — there are no positional `{0}` or `%d` forms.

## Placeholders and specifiers

| Form | Meaning |
|---|---|
| `{}` | default `Format` representation |
| `{:?}` | debug / quoted form (e.g. `"ada"` for `str`) |
| `{:x}` / `{:X}` | lower / upper hexadecimal integers |
| `{:b}` / `{:o}` | binary / octal integers |
| `{:.2}` | fixed-point precision (e.g. `21.50`) |
| `{:e}` | scientific notation for floats |
| `{:<10}` / `{:^10}` / `{:>10}` | left / center / right alignment, width 10 |
| `{{` / `}}` | literal `{` and `}` |

## Custom `Format`

```c
struct Temp: Format { deg: f64; }

fn Temp.format(self, f: mut Formatter) {
    f.print("{:.1}C", self.deg);
}

fn show_temp(t: Temp, xs: List[i32]) {
    io.print("{} {:?} {:x}\n", t, "ada", 255);
    io.print("{}\n", fmt.seq[i32](xs));
}
```

## Helpers

- `fmt.str("key={}", k)` builds a formatted `str` (use `+` for plain `str` concatenation).
- `fmt.seq`, `fmt.map`, `fmt.set`, `fmt.opt`, `fmt.deque` format collections
  (run `bhopc info std/fmt` for full signatures).
- `io.print` buffers stdout; call `io.flush()` when flushing interactively.
  `io.eprint` writes to stderr.
- Full specification: [spec/C-formatting.md](../../spec/C-formatting.md).
