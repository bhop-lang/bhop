# `bhopc derive`

Listing an interface checks conformance; builds do not generate methods
implicitly (spec 8.3). The self-hosted compiler's explicit `derive` command
writes `Eq`, `Ord`, `Hash`, `Clone`, `Format`, `Encode` and `Decode` as
ordinary BunnyHopper source. `pkg/compiler/derive` uses the compiler parser
and ships in `bhopc`; no Python or source checkout is required. The legacy
Python script is retained for the bootstrap driver only.

```
bhopc derive FILE.bhop [FILE.bhop ...] [--check | --stdout]
```

- For `dir/name.bhop` it writes `dir/name_derived.bhop`, in the same module.
  The header names its input. Do not edit the generated file. An existing
  file without a recognized generator header is never overwritten or removed.
- A method that another file of the module declares by hand
  (`fn Type.format(...)`, `fn Type[T].eq(...)`) is not written, so a type
  can list `Format` and write its own `format` while the rest is derived.
- When nothing is left to write, a stale `name_derived.bhop` is removed.
- `--check` writes nothing and exits 1 when an output is out of date.
  `--stdout` prints the output instead of writing it.
- Errors print as `file:line: message` and exit 1.
- Inputs named `*_derived.bhop` are ignored.

The output imports only what it uses: `std/encoding`, `std/fmt`,
`std/hash`, `std/maps`, `std/seq`, and the input's own imports whose names
it mentions (a field of type `time.Timestamp` brings `import "std/time";`).
Inside `lib/std/<module>` (nested ones too, such as `lib/std/math/detail`)
that module's own names are written unqualified and it is not imported.

Distinct types have no conformance list. A comment `// derive: Eq, Hash`
on the line before `type T = distinct U;` asks for methods that use the
underlying type's: `(self as U).eq(other as U)`.

Tests: `python3 tools/derive/test_derive.py` runs `build/bhopc` (override with
`BHOPC`) with an empty PATH for generation. It checks goldens, syntax,
diagnostics and executable examples. Regenerate the goldens with
`build/bhopc derive tools/derive/testdata/*.bhop` and review the diff.
The large `shapes` fixture tests syntax, not conformance: `Box.new` and float
byte conversions are not pure, and `Plain` alone does not guarantee a zero
value for generic array decoding.

## Record specialization

`RecordLayout.visit_writer` supplies a statically typed traversal. Known
integers, floats, booleans, strings, nested layouts and lists of integers,
strings or derived records use scoped writer operations. An optional emits
one of those operations or `field_none`; a format may omit the null but must
still consume its schema slot. Only records generated in the same file with
no handwritten override can use the direct child layout. Other fields use
`FieldWriter`, preserving their own codec. `visit_fields` remains available
for event-based formats and tagged payloads. Updating a custom `RecordWriter`
requires implementing the new scalar, null, and list operations.

## What it writes

Methods are `pub` when the type is. `eq` and `cmp` are `pure`, `hash`
`hermetic`. Generated helper names start with `derive_` and `DERIVE_`, and
locals with `f_`, `fo_`, `fv_` or `fs_`, so they do not clash with fields.

| Field type | `eq` / `cmp` | `hash` | `clone` | `format` | `encode` / `decode` |
|---|---|---|---|---|---|
| primitive, `str`, declared type, type parameter | `a.eq(b)`, `a.cmp(b)` | `a.hash(mut h)`; a float hashes `to_le_bytes()` | copy for primitives and `Plain` parameters, else `a.clone()` | `a.format(mut f)` | `a.encode[E](mut e)`, `T.decode[D](mut d)` |
| `List[T]`, `[N]T` | `seq.eq`, `seq.cmp`; a loop when `T` is optional, a tuple or a collection | `seq.hash`, or a loop | `seq.from`, or a loop; an array is copied when its elements are, else cloned element by element (`N` written) | `fmt.write_seq`, or a loop | `encoding.encode_seq`, `decode_list`; an array by `decode_into` into `[N]{}`, or, when `T` is not known to be copied and `N` is written, as a sequence of exactly `N` |
| `Map[K, V]` | `maps.eq`; no `cmp` | none | `maps.clone` | `fmt.write_map` | `encoding.encode_map`, `decode_map` |
| `Set[T]` | `maps.set_eq`; no `cmp` | none | `maps.clone_set` | `fmt.write_set` | `encoding.encode_set`, `decode_set` |
| `Deque[T]` | none | none | none | `fmt.write_deque` | none |
| `?T` | `null` first | `0`, or `1` and the value | `if (a == null) null else ...` | the value or `null` | `e.none()`; `d.try_none()` |
| `(A, B)` | element by element | element by element | element by element | `(a, b)` | a sequence (spec 8.8) |
| `Box[T]`, `shared T` | through `*a` | through `*a` | `Box[T].new(...)`; a handle is copied | through `*a` | through `*a`; `Box[T].new`, `share` |
| `@bytes List[u8]` | | | | | `e.bytes`, `d.bytes` |

Structs encode as records (`begin_record` with a `once let` schema built
by `encoding.build_record`, or `build_record_with` when a field has a doc
comment, an alias, `@positional`, a default or an optional type). The
generator binds each canonical field descriptor once and passes it with the
field value and its writer. Decoding reads fields in any order and matches
the index returned by the format against the generated field cases; a missing field takes its default, `null` if
optional, and is otherwise `MissingField` under its encoded name. `@skip`
fields are not encoded and decode to their default.

Enums: `eq` matches variant by variant (a unit-only enum uses `==`);
`cmp` orders by declaration order, then payload (a C-style enum by its
values); `hash` writes the variant's index, then the payload; `format`
prints as docs/std.md 5.1 says (`Name{ a = 1 }`, `Int(5)`, `Unit`).
`encode` calls `e.variant(schema, index)`, then the value or payload
record, then `end_variant`; `decode` the reverse, and `UnknownVariant`
for an index it does not know. The `Variants` schema comes from
`encoding.build_variants`, with the `@tag` name.

## What it rejects

- duplicate encoded names: a field's name after `@key`, its `@alias`
  names and the enum's `@tag` name, among one struct's or one payload's
  fields; variant names and aliases;
- `@skip` on a field with no default;
- `@key`/`@tag` without exactly one string literal, `@alias` without
  string literals, `@skip`/`@positional`/`@bytes` with an argument,
  `@bytes` on anything but `List[u8]`, `@tag` on a struct;
- for `Encode`/`Decode`, fields with no codec: `shared fn` and other
  function types, raw pointers, `dyn`, unions, `Task`, `Deque`;
- `cmp` of a `Map`, `Set` or `Deque`; `hash` of the same; `clone` of a
  `Deque`; `clone` of an array whose elements are not known to be copied
  and whose length is a constant parameter.

Write those methods by hand; the generator then leaves them out.

Codec methods have an own concrete format parameter: `encode[E: encoding.Encoder]`
and `decode[D: encoding.Decoder]`. Every nested codec call passes it explicitly;
collection helpers append it after their value parameters. Generated binder names
avoid all source identifiers, including receiver prefix parameters and field types.
Handwritten generic codec methods suppress derivation just like other methods.
