# YAML-with-sanity (`pkg/yaml`)

**One document in, one data tree out.** This is a deliberately small configuration
language for files people edit, including Railgun skill frontmatter. It is not a
full YAML 1.2 loader. The contract is the profile below, not “whatever another
YAML parser accepts.”

`yaml.decode_value(text)` returns a `pkg/json.Value` or a string error. It runs
entirely in Bhop and needs neither Ruby nor libyaml.

```yaml
name: check-docs
release: 2026-12-11  # a string, not a date
checks:
  - examples
  - links
options: {"strict": true}
description: >-
  Compare changed examples
  with the public API.
```

| Feature | Profile rule |
| --- | --- |
| Document | UTF-8; empty input means null. One optional opening `---` line; no end marker or document stream. At most 1 MiB of input. |
| Block collections | Use spaces for indentation, `key: value` for a mapping, and `- value` for a sequence. Nest a collection on a separate, more-indented line. Block nesting is limited to 64 levels. |
| Keys | Strings only; duplicate keys are errors. Quote a typed-looking key such as `"true"` to make it a string. |
| Inline collections | Single-line JSON syntax: `["one", "two"]` and `{"enabled": true}`. Unquoted flow keys and trailing commas are not supported. |
| Scalar types | JSON numbers, lowercase `true`, `false`, `null`, and `~` have typed values. An omitted value is null. Plain `yes`, `0123`, and `2026-12-11` are strings. |
| Strings and comments | Single-line plain strings; single quotes with doubled `''`; or JSON double-quoted strings and escapes. A separated `#` starts a comment outside a string; `issue#42` stays intact. |
| Multiline values | Use `key: \|` for literal lines or `key: >` for folded prose. Both allow `-` (strip) and `+` (keep) chomping. No explicit indentation indicator. |

**Non-goals:** anchors, aliases, merge semantics, custom tags, complex keys,
directives, multiple documents, implicit timestamps, and round-tripping comments
or formatting. Multiline plain/quoted strings and compact block collections
(`- key: value`) are outside this profile. Use a separate indented mapping
under `-` instead. If an input needs graph identity or custom types, choose a
different loader rather than expecting this decoder to approximate it.
