# pkg/cli

The command-line package decodes options, positional arguments and subcommands
through the public `Decode` interface and `std/encoding` schemas. Import it with
`import "pkg/cli";`; it is not part of the standard library.

`cli.parse[T]()` reads the process arguments and prints help or errors before
exiting. `cli.parse_args[T](args)` instead takes an explicit argument sequence,
including the program name at index zero, and returns `T ! cli.Error` without
printing or exiting. This form is useful for tests and embedded command runners.
The parsed type's `decode` method can be generated with `tools/derive`.

The complete option, help, schema and error contracts remain in
[the command-line arguments section](../../docs/std.md#command-line-arguments).
The shared encoding protocol is unchanged by the package relocation; its existing
CLI metadata is a separate interface-design question.
