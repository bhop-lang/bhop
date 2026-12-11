# kv

A key-value store kept in one append-only log file, which survives a
crash at any point. It shows binary encoding into owned buffers, a
checksum, the error paths of real file I/O, recovery when the file is
opened, and replacing a file atomically.

## Usage

```
kv <data-file> <script>
```

- With fewer or more than two arguments, it writes
  `usage: kv <data-file> <script>` and a line feed to standard error and
  exits with status 2.
- It reads the whole script first. When the script can't be read or is
  not UTF-8, it writes `kv: `, the error and a line feed to standard
  error, and exits with status 1. The error's text is whatever the error
  prints, which names the path.
- Then it opens the data file and recovers it (below). A missing data
  file is created empty.
- Then it runs the script's commands in order, writing their output to
  standard output, and exits with status 0.

When the data file, or the temporary file of `compact`, can't be opened,
read, written or renamed, at any point, kv writes `kv: `, the error and
a line feed to standard error, and exits with status 1. Paths in
messages are as given on the command line, with `.tmp` appended for the
temporary file.

## The data file

The file is a sequence of records with nothing before, between or after
them. All integers are unsigned and little-endian.

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | CRC-32 of bytes 4 to the end of the record |
| 4 | 1 | kind: 1 for a put, 2 for a delete |
| 5 | 4 | key length *K*, 1 to 1024 |
| 9 | 4 | value length *V*, at most 1048576 (2^20); 0 for a delete |
| 13 | *K* | key, UTF-8 |
| 13 + *K* | *V* | value, UTF-8 |

The checksum is the CRC-32 of zlib, gzip and Ethernet: the reflected
polynomial 0xEDB88320, initial value 0xFFFFFFFF, and the result
complemented. The CRC-32 of the ASCII bytes `123456789` is 0xCBF43926.
If the standard library has no CRC-32, the app writes its own.

A put of key `k` with value `v` is the 15 bytes

```
d2 b0 f8 b1 01 01 00 00 00 01 00 00 00 6b 76
```

and a delete of `k` the 14 bytes

```
d8 14 64 2a 02 01 00 00 00 00 00 00 00 6b
```

The store's contents are what the records give when they are applied in
file order: a put sets the key to the value, and a delete removes the key
(a delete of an absent key changes nothing).

## Recovery

Opening reads the records from offset 0. At each record's offset *o*,
with *R* bytes left in the file, the first of these that applies decides:

1. *R* < 13: the record is **torn**.
2. The kind is not 1 or 2, *K* is 0 or above 1024, *V* is above 1048576,
   or a delete has *V* ≠ 0: the file is **corrupt** at *o*.
3. 13 + *K* + *V* > *R*: the record is **torn**.
4. The CRC-32 does not match: the record is **torn** when it ends exactly
   at the end of the file (13 + *K* + *V* = *R*), and otherwise the file is
   **corrupt** at *o*.
5. The key or the value is not valid UTF-8: the file is **corrupt** at *o*.
6. Otherwise the record is applied, and the next one starts after it.

A torn record is what a crash in the middle of the last append leaves.
The file is cut to *o* bytes, so that it ends with the last good record,
and `kv: <data-file>: dropped a torn record at offset <o> (<R> bytes)` and
a line feed are written to standard error. Then the script runs as usual;
the status is unaffected.

A corrupt file is damage that a crash can't cause. `kv: <data-file>:
corrupt record at offset <o>` and a line feed are written to standard
error, and kv exits with status 1 without running any command and
without changing the file.

## Scripts

The script is UTF-8 text. Lines end with a line feed, and one `\r` before
it is removed. The last line may lack the line feed. Lines are numbered
from 1, counting every line. A line that is empty, only spaces and tabs,
or starts with `#` is skipped.

The command is the line up to its first space, or the whole line. Its
operands are split at single spaces, so two spaces in a row make an empty
operand:

| Command | Effect | Output |
|---|---|---|
| `put <key> <value>` | appends a put record and sets the key | `ok` |
| `get <key>` | nothing | `<key> = <value>`, or `<key> not found` |
| `del <key>` | when the key is present, appends a delete record and removes it | `deleted`, or `<key> not found` |
| `list` | nothing | a line `<key> = <value>` for each key, in byte order of the key; nothing for an empty store |
| `count` | nothing | the number of keys, in decimal |
| `size` | nothing | `<n> bytes`, the data file's length |
| `compact` | rewrites the data file (below) | `compacted <old> -> <new> bytes`, the file's length before and after |

Every output is followed by a line feed. In a `put`, the key is the text
between the first and second spaces, and the value is everything after
the second space, unchanged, spaces included; it may be empty
(`put k ` with a trailing space sets `k` to the empty string). `put` always
appends, even when the key already has that value.

A record is in the file before its command's output is written, so a
crash after `ok` never loses the put. Each record is written with one
write call.

`compact` writes one put record for each key, in byte order of the key,
to `<data-file>.tmp`, created or truncated, and then renames it over the
data file. A crash at any point leaves either the old file or the new
one. Later commands append to the new file. No `.tmp` file is left
behind.

### Script errors

A line that is not a valid command stops kv: it writes
`kv: <script>:<line>: <message>` and a line feed to standard error and
exits with status 1. The output and records of the lines before it stay.
The first check that fails, in this order, gives the message:

1. The command is not one of those above: `unknown command '<command>'`.
2. The operands are not exactly as in the table: `usage: put <key> <value>`
   for a `put` without a second space, `usage: get <key>` or
   `usage: del <key>` for a `get` or `del` without exactly one operand,
   and `usage: list`, `usage: count`, `usage: size` or `usage: compact`
   for one of these with anything after the command (even one space).
3. The key is empty: `empty key`.
4. The key is longer than 1024 bytes: `key too long`.
5. The value is longer than 1048576 bytes: `value too long`.

## Expected output

Each test is `tests/<name>.script`, plus `tests/<name>.before.hex`, the
data file before the run, when the data file exists. A test runs in an
empty directory holding the script as `script.txt` and the data file, if
any, as `data.kv`, with the arguments `data.kv script.txt`, or the lines
of `tests/<name>.args` when that file exists. Standard output must be
`<name>.stdout`, standard error `<name>.stderr`, the exit status the
number in `<name>.status`, and the data file afterwards the bytes of
`<name>.after.hex`, all exactly; the data file must not exist when there
is no `.after.hex`. No other file may be left in the directory. A `.hex`
file holds the bytes in hexadecimal, with whitespace between them ignored.

`python3 tests.py check <command>...` runs every test that way, for
example `python3 tests.py check ./kv`, and `python3 tests.py gen`
regenerates them from the cases listed in `tests.py` and `reference.py`,
which implements this brief. The tests cover new and reopened
stores, CRLF and UTF-8 scripts, torn tails of every kind (in the header,
in the body, a bad checksum on the last record, a lone torn record),
corruption in the middle and in headers, compaction (also after recovery
and of an empty store), and every script error.
