# Appendix B. Library declarations the language names

Most of the standard library is ordinary code: written in BunnyHopper, checked
by the rules of this specification like any other module, and replaceable
by a module that declares the same things. A few of its declarations are
named by the rules of the chapters, which give them properties no
declaration written in a program can have, or rely on properties of them.
This appendix lists each of them, with those properties, and where the
rules that use them are. A compiler knows these declarations by their
module and name, and nothing else in the standard library. Their full API
is in the [standard library documentation](../docs/std.md).

The predeclared interfaces of 8.5, `Plain`, `Number`, `Integer`, `Float`,
`Eq`, `Ord`, `Hash`, `Clone`, `Format`, `Len`, `Contains[T]`, `Cancel`,
`Encode` and `Decode`, are part of the language, defined by 8.5 itself;
`Contains[T]` is the one with a type parameter. The built-in types and
functions of chapters 3, 5 and 13 (`str` as a type, `cstr`, `Range[T]`,
`take`, `replace`, `swap`, `share`, `unshare`, `ptr_of`, `bitcast`,
`raw_slice` and the others) are not library declarations.

## B.1 Strings

| Declaration | Properties the language relies on | Rules |
|---|---|---|
| `str` methods `len`, `find`, `contains`, `starts_with` | `pure`; `len` makes `str` conform to `Len`, `contains` to `Contains[str]` | 8.3, 8.5, 14.1 |
| `s.as_bytes()` | a view expression giving the `[]u8` of the bytes, read-only | 3.6, 6.5 |
| `s.chars()`, `Chars` | a value of the library type `Chars`, whose `each(self, body: do(char))` a `for` calls | 3.6, 6.5 |
| `str.from_utf8`, `Utf8Error` | `Utf8Error` is predeclared: `struct Utf8Error: Eq, Format { pub valid_up_to: usize; }` | 8.5 |
| the byte methods of `[]u8` | built-in methods of the slice type, declared for `[]u8` only | 8.3 |
| `StringBuilder` | owned; sliced as bytes (`b[i..j]`), a view expression; its zero value is empty | 3.6, 4.1, 5.7 |

## B.2 Collections and boxes

| Declaration | Properties the language relies on | Rules |
|---|---|---|
| `List[T]` | owned; a built-in sequence: `xs[i]` is a place, `xs[a..b]` a view expression, it converts to `[]T` as an argument and to `[]mut T` as a `mut` argument of a mutable place, a `for` over it runs by index, and its elements are one place for the overlap rule; `len` is `pure`, `push` `hermetic`, `new` `pure`; its zero value is empty | 3.10, 5.7, 6.5, 7.3, 14.1 |
| `Map[K: Eq + Hash, V]`, `Set[T: Eq + Hash]` | owned; zero values empty; `len` and `contains` `pure`, so they conform to `Len`; the order in which they destroy their entries; a `Map` with string or integer keys is the data model's map. A `for` over them calls their `each` or `each_mut` as over any declared type, which is no special property | 4.1, 6.5, 7.8, 8.8 |
| `Deque[T]` | owned; destroys elements from back to front; zero value empty | 4.1, 7.8 |
| `Box[T]`, `Box[dyn I]` | owned; `Box[T].new(v)` and `.new(v)`; `*b` is the boxed value, a place with `b`'s mutability, the only way to it; `Box[T]` converts to `Box[dyn I]`; a type may contain itself through a box; no zero value | 3.4, 3.10, 4.4, 5.10, 8.6 |

Which standard library types have a zero value is listed in
[std 3](../docs/std.md#zero-values); no other std type has one (4.1).
Package collections use ordinary structural zero values and declared block
methods; they have no additional compiler associations. Their documented
destruction order is still implemented by ordinary drop methods (7.8).

## B.3 Errors, formatting and encoding

| Declaration | Properties the language relies on | Rules |
|---|---|---|
| `Error` | predeclared; counted; the members of 9.5, all `pure` but `format`; conforms to `Format` and `Cancel`; `Error.from[E: Format]` | 9.5, 9.11, 14.1 |
| `Ordering` | predeclared `enum Ordering: Eq, Ord, Hash, Format { Less; Equal; Greater; }`, the result of `cmp` | 8.5 |
| `AllocError` | predeclared error type of fallible allocation, with no fields | 5.10, 8.5 |
| `Formatter` | predeclared; the parameter of `format`, `fn format(self, f: mut Formatter)`, through which `Format` writes | 8.5 |
| `io.print`, `io.eprint`, `fmt.str`, `Formatter.print` and the other functions std 5 lists as taking a format string | a literal format string with an unbalanced brace is `invalid-format-spec`; the arguments are an argument pack `..dyn Format` | 4.2, 12.7, std 5 |
| `hash.Hasher` (`std/hash`) | the parameter of `hash`, `fn hash(self, h: mut hash.Hasher)`; its `write` and `write_u64` are `hermetic` | 8.5 |
| `Encoder`, `Decoder`, `EncodeError`, `DecodeError` (`std/encoding`) | predeclared with `Encode` and `Decode`; `Encoder` and `Decoder` are dyn-compatible, with one method per shape of the data model | 8.5, 8.8 |
| `encoding.Number` | the data model's number | 8.8 |
| `IoError`, `runtime.Cancelled` | conform to `Cancel`, with `cancelled()` giving their cancelled value | 8.5, 11.3, 11.5 |
| `runtime.Location` | `struct Location: Eq, Format { pub file: str; pub line: u32; pub col: u32; }`, the entries of an error return trace | 9.5, 9.8 |

## B.4 Tasks and synchronization

| Declaration | Properties the language relies on | Rules |
|---|---|---|
| `Scope` | parameter-only; bound by `scope (s)` and named by `spawn (s)`; `cancel`, `is_cancelled`, `first_error` | 3.6, 11.2, 11.3 |
| `Task[R]` | owned; the type of `spawn`'s result; `join(move self) R` | 11.2, 9.10 |
| the operation functions `Task.join_op`, `time.after`, and those std adds | called only as the head of a `select` arm, with the result types of 11.5's table | 11.5 |
| `runtime.yield`, `runtime.is_cancelled` | the scheduling and cancellation queries of chapter 11 | 9.10, 11.1, 11.3 |
| `time.sleep` | a blocking operation, cancelled with its scope | 11.3 |

## B.5 Conversions, the target and the program

| Declaration | Properties the language relies on | Rules |
|---|---|---|
| `math.truncate[T](x)`, `math.try_as[T](x)` | built-in conversions: the target `T` is the only type argument, the source type is `x`'s | 5.6, 8.2 |
| `math.fma` | the fused multiply-add, which the compiler never forms itself from `a * b + c` | 5.3 |
| `target.OS`, `target.ARCH`, `target.ENDIAN`, `target.POINTER_BITS` | constants, whose branches the compiler removes | 10.7 |
| `os.args`, `os.args_bytes` | the program's arguments | 10.6 |

## B.6 Attributes the library uses

`@track_caller` (4.7) is an attribute any function may carry. The standard
library uses it on functions that panic on a bad argument, such as
`seq.zip`, so that the panic is reported at the program's call.
