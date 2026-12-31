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
- Inside `@when`, use `@defined("DEBUG")` for presence (`-DDEBUG` sets `1`),
  `@define("LEVEL", "0") >= 3` for integers, `@define("MODE") == "dev"` for
  strings, or `@version("PACKAGE_VERSION") >= "1.9.0"` for version precedence.
- `@inline` hints that a function should be inlined across call sites.

## `bhopc derive`

Listing `: Eq`, `: Ord`, `: Hash`, `: Clone`, `: Format`, `: Encode`, or
`: Decode` on a `struct` or `enum` only **checks** that the type declares the
required methods. Write them directly or run `bhopc derive model.bhop` to
write `model_derived.bhop` beside the input. The command skips handwritten
methods, including those in sibling files. Use `--stdout` to preview or
`--check` to verify freshness in CI. No external generator is required.

## `bhop.manifest` and `bhopc info`

Add `info-root <relpath>` to a project's `bhop.manifest` so `bhopc info`
automatically indexes your local `.bhop` modules from any subdirectory, or pass
`bhopc info --in <dir> <query>`.
