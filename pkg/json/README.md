# pkg/json

JSON for the data model of `std/encoding`. The API contract is
[docs/std.md 9.2 and 9.3](../../docs/std.md#9-encoding-and-json); this
file is a map of the implementation.

```c
import "std/encoding";
import "std/io";
import "pkg/json";

struct Person: Encode, Decode { id: u64; name: str; email: ?str; }
// encode and decode are written by tools/derive (docs/std.md 9.1).

pub fn main() void ! Error {
    let p = json.decode[Person](r#"{"id":7,"name":"Ada"}"#, .{})
        catch (e) fail Error.from[encoding.DecodeError](e);
    let text = json.encode[Person](p, .{ omit_null = true })
        catch (e) fail Error.from[encoding.EncodeError](e);
    io.print("{}\n", text);    // {"id":7,"name":"Ada"}
}
```

Both structs and `Value` use `json.encode[T]` and `json.write[T]`, with explicit
concrete T. Written and derived codecs have own E/D format parameters and forward
them explicitly through nested calls; Encode and Decode are static constraints,
not dyn-compatible interfaces. Custom formats implement the required generic `value[V]` operations. Std names
only Model/ModelBuilder interfaces, never this package's concrete Value. Both
Encoder and Decoder are static interfaces.

## Files

| File | Holds |
|---|---|
| `json.bhop` | `Options`, `Unknown`, `FORMAT_ID`, `Raw`, and `decode`, `decode_bytes`, `read`, `encode`, `write` |
| `value.bhop` | the owned `Value` enum, generic whole-value codecs, structural view/builders, equality and iterative drop |
| `scan.bhop` | JSON grammar over validated `str`, shared by `Decoder` and `Tokens`: strings, escapes, numbers, `skip_value`, error locations |
| `decoder.bhop` | `Decoder`: one frame per open container, with the current member's name span for the JSON Pointer and the names seen for duplicates |
| `encoder.bhop` | `Encoder`: checks the order of the data-model events and writes through an `Emitter` |
| `emitter.bhop` | `Emitter`: separators, indentation, escaping, duplicate names |
| `tokens.bhop` | `Tokens`: the pull parser |
| `stream.bhop` | `json.read`'s first step: the text of one value from an `io.Read` |
| `base64.bhop` | bytes as standard base64 with padding |
| `text/text.bhop` | `pkg/json/text`: string escaping and number spellings, importing only `std/fmt` |

## Encoded-value negotiation

`json.FORMAT_ID` is the public string constant `"application/json"`. JSON's
encoder and decoder accept this exact identifier through the shared
`encoded_value(format_id, ...)` hook; case variants, parameters and other
identifiers are declined before validating bytes or checking event order.
Declining leaves input position, output and event context unchanged.

`Raw` requests this identifier to preserve its original JSON spelling. An
accepting decoder appends one valid JSON value to the caller's byte buffer;
`Raw.decode` checks UTF-8 at the byte-to-text boundary but does not reparse
JSON syntax. A declined request falls back through `Value`; an error propagates
without fallback. Other packages may negotiate their own text or binary formats
without adding a format identifier or special case to std.

This is a source compatibility change for custom `encoding.Encoder` and
`encoding.Decoder` implementations: replace `raw_json` with `encoded_value` and
add the `format_id: str` parameter. Implementations without encoded-value support
return `false` without effects. There is no `raw_json` compatibility method.

## Object member order

RFC 8259 treats JSON objects as unordered collections. To retain source order
when decoding dynamic objects, pass `.{ preserve_order = true }`. That order
carries through iteration and re-encoding, including nested objects. Both modes
reject duplicate decoded names before reading the second value. Arrays always
retain their order.

Both modes use process-seeded SipHash-1-3 to check member names as they decode.
The decoder starts with an inline index and moves it to the heap at the 12th
member without hashing those names again. At the first heap resize, the
decoder begins caching full hashes for later resizes and releases them
when the object is complete. Smaller objects finish as compact lists. A
reservation or index rebuild that would exceed 64 probe groups
switches the object to a B+ tree while preserving entry order. If OS entropy
is unavailable, the decoder starts with a list and grows into a B+ tree.

`Value.Object` holds `encoding.Object[Value]`. Use `Object[Value].from_map(map)`
to adopt an existing map and retain its iteration order.

## Input ownership

The decoder core accepts validated `str` and checks JSON syntax and escapes,
not UTF-8 again. `Decoder.from_bytes` consumes `List[u8]` through
`str.from_utf8_owned` and returns `Decoder ! Utf8Error`. `decode_bytes` maps
invalid UTF-8 to `Syntax` at `byte N`, before parsing; valid text keeps the
usual line/column/JSON Pointer errors. Stream input and custom raw-decoder
buffers are also validated and adopted at their byte-to-text boundary.

Plain decoded strings share input storage through safe string slices. They
remain valid after decoder destruction, but retaining a small string can keep
the whole source allocation alive.

The escaped-string fast path in [scan.bhop](scan.bhop) buffers an initial
prefix. It uses `unsafe builtin.from_utf8_unchecked` when the prefix contains
the whole decoded string, or `unsafe StringBuilder.push_utf8_unchecked` to
append the prefix before decoding the rest. The input is a validated `str`,
simple escapes replace ASCII bytes with ASCII bytes, and the scanner finishes
any UTF-8 scalar that straddles the prefix boundary before passing the bytes
to either API. Both APIs are available to ordinary BunnyHopper packages.

## Notes

- Ordinary records predict the next canonical field in schema order and
  compare plain names directly with the input. On a miss, the decoder
  looks up the unescaped name or alias with `RecordInfo.field_index` and
  resumes prediction from the matched index. Both paths check duplicates.
  Tagged records always use the general lookup so the tag can occur anywhere.
- The decoder reuses frame slots across sibling containers, releasing each
  object's schema and duplicate tracking when it closes. Only active frames
  contribute to JSON pointers.
- An enum with `@tag` whose tag member is not first is found by skipping
  the members before it; the members are then read again from the start,
  skipping the tag. Each enclosing such object scans its contents again.
- A tagged enum's value variant must hold a record, whose fields are
  merged with the tag; any other value is `Unsupported` to encode and
  `UnexpectedKind` to decode.
- `Value.encode[E]` passes the whole value to E. JSON chooses Emitter as the
  concrete ModelVisitor and traverses whole containers directly, without per-node
  Encoder frames. `Value.decode[D]` asks D to parse and construct Value through
  ModelBuilder. There is no optional Tree hook or alternate public encode API.
