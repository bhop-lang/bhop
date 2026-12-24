# Directives, conditional compilation, and derive

## Compile-time directives

- `@when(target.OS == .Linux)` selects a top-level declaration or `import`
  before loading dependencies (`bhopc info std/target`).
- `@embed_bytes("data.bin")` embeds a file at compile time as a fixed `[N]u8`
  constant; `@embed_str("notice.txt")` embeds valid UTF-8 as a `str` constant.
  Paths must stay within the source directory.
- `const VERSION = @define("PACKAGE_VERSION", "dev");` reads a package string.
  `-DKEY=value` or `--define=KEY=value` overrides `define KEY value` in
  `bhop.manifest`, then `PACKAGE_NAME` / `PACKAGE_VERSION` from `package`.
  A missing key without a fallback is an error.
- `@inline` hints that a function should be inlined across call sites.

## `tools/derive`

Listing `: Eq`, `: Ord`, `: Hash`, `: Clone`, `: Format`, `: Encode`, or
`: Decode` on a `struct` or `enum` only **checks** that the type declares the
required methods — it does not auto-generate them. Write the methods directly
or generate them with `tools/derive` (see `tools/derive/README.md`).

## `bhop.manifest` and `bhopc info`

Add `info-root <relpath>` to a project's `bhop.manifest` so `bhopc info`
automatically indexes your local `.bhop` modules from any subdirectory, or pass
`bhopc info --in <dir> <query>`.
