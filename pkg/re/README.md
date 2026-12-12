# Regular expressions (`pkg/re`)

`pkg/re` provides linear-time ($O(m \cdot n)$), UTF-8-native regular expressions
in pure BunnyHopper, modeled on RE2 and Rust's `regex` crate (leftmost-first
semantics, no backtracking, ReDoS-immune).

- `re.compile(pattern)` returns an immutable, `Send` `Regex`. All matching
  methods take `self`, so a single compiled `Regex` can be shared across
  concurrent `spawn` tasks without locks.
- `r.is_match(text)`, `r.find(text)`, `r.find_all(text) do (m) { ... }`,
  `r.captures(text)`, `r.captures_all(text) do (c) { ... }`,
  `r.replace(text, rep)`, `r.replace_all(text, rep)`, and
  `r.split(text) do (part) { ... }`.
- For hot loops or per-worker reuse, allocate an explicit `var cache = r.new_cache()`
  and use `is_match_with`, `find_with`, `find_all_with`, `captures_with`, or
  `captures_all_with`.
- Unicode mode (`(?u)`) is enabled by default: `\w`, `\d`, `\s`, `\b`/`\B`,
  `(?i)` simple case folding, and General Category properties (`\p{L}`,
  `\p{Nd}`, `\P{...}`, etc.) are Unicode-aware. Use `(?-u)` for ASCII-only
  character classes and boundaries.
- `Match` is a `Plain` byte span (`byte_start`, `byte_end`) with `m.byte_len()`.
  Use `m.slice(text)` to extract a match. String brackets use scalar positions,
  whereas `find_at` and bounded searches take UTF-8 byte offsets.
