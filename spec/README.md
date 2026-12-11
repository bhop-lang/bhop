# BunnyHopper language specification

This directory defines the BunnyHopper language: valid syntax, the meaning of
programs, and the errors implementations must detect. It is a reference for
language users and compiler implementers, not a guide to installing the tools.

**Status: Draft 0.** The language is still changing. The specification describes
the intended language; it is not a claim that the compiler implements every
feature yet. To build and run a program, start with the
[repository guide](../README.md#build-and-run). For current compiler scope, see
[the bootstrap compiler](../bootstrap/README.md).

## Where to start

- **New to the language?** Read [Overview](01-overview.md), then use
  [the cheatsheet](../CHEATSHEET.md) and [samples](../samples/README.md)
  for concrete code. Come back here when you need an exact rule.
- **Looking up a construct?** Use the chapter list below. Types and expressions
  define values and operations; memory explains moves, how parameters are
  passed, blocks and sharing; modules explains how source files form
  programs.
- **Working on a parser?** Start with [lexical structure](02-lexical.md), which
  defines tokens such as names and literals, and [Appendix A](A-grammar.md),
  which defines how tokens form programs. The appendix also states syntax
  restrictions and rules for ambiguous forms; the grammar alone is not the
  entire syntax contract.
- **Writing tests or diagnostics?** Read the
  [test contract](../docs/test-contract.md) and
  [diagnostic catalog](../docs/diagnostics.md) alongside the relevant rule.

The [standard-library specification](../docs/std.md) separately defines library
APIs, including I/O, collections, and JSON. The chapters here define the language
mechanisms those APIs use.

## Chapters

1. [Overview](01-overview.md)
2. [Lexical structure](02-lexical.md)
3. [Types](03-types.md)
4. [Declarations](04-declarations.md)
5. [Expressions](05-expressions.md)
6. [Statements](06-statements.md)
7. [Memory model and ownership](07-memory.md)
8. [Generics and interfaces](08-generics.md)
9. [Error handling](09-errors.md)
10. [Modules and compilation units](10-modules.md)
11. [Concurrency](11-concurrency.md)
12. [Kernels and devices](12-kernels.md)
13. [Unsafe code and C interoperability](13-c-interop.md)
14. [Purity and assertions](14-contracts.md)

Appendix A. [Grammar](A-grammar.md)

Appendix B. [Library declarations the language names](B-library.md)

Appendix C. [Canonical source formatting](C-formatting.md)

## How to read the rules

- **must / must not** state requirements on programs. A program that violates a
  *must* is ill-formed, and the compiler reports an error, unless the text says
  the violation is detected at run time.
- **traps** means execution stops in a defined way at run time (see
  [panics](09-errors.md#910-panics)). A trap has defined behavior; it is not undefined behavior. Safe code
  has no undefined behavior.
- Grammar fragments use an informal **EBNF** notation (a way to describe
  syntax): `X?` means optional, `X*` means zero or more, `X+` means one or more,
  `|` separates alternatives, and quoted text names literal tokens.
