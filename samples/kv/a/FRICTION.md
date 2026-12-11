# kv, writer a: friction log

The app passes all 31 tests. It compiled on the first `bhopc check`, so
there is no `// WORKAROUND:` in the code. The entries below are about std
gaps, guesses the cheatsheet left me to make, and places where I was
unsure which form is idiomatic.

Update (std batch 1 and K1-K3): the app now uses `std/encoding`,
`List.extend_from`, `File.write_all`, `set_len` and `sync`, and the
catch-or-fail `if` handler. It still passes all 31 tests. Each append is
one `write` and an `fsync` before `ok`, and `compact` syncs the
temporary file before the rename (checked with `strace`).

1. **`IoError` prints as a struct dump, not a message.** [std]

   ```c
   io.eprint("kv: {}\n", e);   // e: KvError.Io, which prints e.err
   ```

   gives
   `kv: nosuch.txt: IoError{ kind = NotFound, op = Open, path = nosuch.txt, os_code = 2, detail = null }`.
   `IoError` derives `Format`, so every program that reports an I/O error
   prints this. I expected a hand-written `format` that gives something like
   `open: no such file or directory` (strerror for `os_code`, `detail`
   when it is set). The derived form also prints the `?str` path unquoted,
   although derived `Format` is supposed to print like a literal.
   Resolved: IoError's message (std.md 4.3):
   `kv: nosuch.txt: open nosuch.txt: no such file or directory`. See
   entry 2 for the path that now appears twice.

2. **Attaching the path to an I/O error is spelled out at every call.** [std, language]

   ```c
   let f = fs.open(path, .{ append = true, create = true }) catch (e) fail .Io{ path = path, err = e };
   self.log.write_all(rec) catch (e) fail .Io{ path = self.path, err = e };
   self.log.flush() catch (e) fail .Io{ path = self.path, err = e };
   ```

   The brief wants `kv: <path>: <error>`, so `KvError.Io` holds the path,
   and the conversion is written seven times. `@from Io(io.IoError)` with
   plain `try` cannot work, because the errors of a `File` (through
   `drain`, and so through `io.Writer`) have `path = null`: a `File` does
   not remember its path. `e.context(...)` exists only on `Error`, and
   using `Error` would give up the typed `match` in `main`. Expected: a
   `File` that keeps its path for its errors, so `@from` plus `try` is
   enough; or a context mechanism for typed errors.
   Partly resolved: a `File` keeps its path (std.md 6), so every
   `IoError` names its file. The conversions stay, because the brief
   wants `kv: <path>: <error>` and the error's own path is not always the
   one the brief names (a rename's error names the source, `data.kv.tmp`).
   With the new message the path now appears twice:
   `kv: data.kv: read data.kv: is a directory`. Either the brief's prefix
   or the message is redundant now; the brief is the place to change.

3. **`File` has no `set_len` (ftruncate), so a torn tail is cut by rewriting the whole file.** [std]

   ```c
   Torn(t) => {
       try replace_file(path, data[..t.at]);   // write <path>.tmp, rename it over <path>
   ```

   The brief says "the file is cut to *o* bytes". Without
   `File.set_len(n)` (or `fs.truncate(path, n)`) the program copies every
   good record to a temporary file. That is crash-safe but costs O(file) on
   every recovery, and an error in it names `data.kv.tmp`, which the user
   never asked for. Expected `f.set_len(at)` on a file opened for writing.
   Resolved: `File.set_len` (std.md 6). `Store.open` opens the log first
   and cuts a torn tail with `log.set_len(t.at as u64)`.

4. **No `fsync`.** [std]

   ```c
   fs.write(tmp, bytes) catch (e) fail .Io{ path = tmp, err = e };
   fs.rename(tmp, path) catch (e) fail .Io{ path = path, err = e };
   ```

   The brief says that a crash at any point during `compact` leaves either
   the old file or the new one. That holds for a process crash. After a
   power loss, the rename can reach the disk before the data does, leaving
   an empty or partial new file. The same applies to an append that was
   already reported `ok`. std.md lists neither `File.sync()` nor
   `fs.sync_dir`. Expected `f.sync() void ! IoError` (fsync), and a way to
   sync the directory after a rename.
   Resolved for files: `File.sync` (std.md 6). `Store.append` syncs before
   `ok` is printed, and `replace_file` syncs `<path>.tmp` before the
   rename. Syncing the directory after the rename is still not specified.

5. **`File` has no `write`; one write per record goes through `io.Writer` sizing.** [std]

   ```c
   log: io.Writer[fs.File];                    // appends; holds one whole record
   return io.Writer.new(f, MAX_RECORD);
   ...
   self.log.write_all(rec) catch ...;
   self.log.flush() catch ...;
   ```

   The brief requires each record to be written with one write call. The
   only public write on a `File` is `Sink.drain(parts, splat)`, which is
   a buffer-draining hook rather than a user API. So the log is an
   `io.Writer` whose buffer holds the largest record (1 MiB + 1037 bytes,
   allocated at every open and after every compaction), and the one-write
   property follows from how `Writer` drains, not from anything the code
   states. Expected `File.write_all(bytes)` (a loop of `write(2)` that is
   one call unless the write is short), or `File.write(bytes) usize`.
   Resolved: `File.write_all` (std.md 6). The log is a plain `fs.File`, and
   `MAX_RECORD` and the 1 MiB buffer are gone.

6. **No way to append a slice to a `List`.** [std]

   ```c
   fn append(out: mut List[u8], bytes: []u8) {
       out.reserve(bytes.len());
       for (b in bytes) { out.push(b); }
   }
   ```

   `List.extend` takes `move List[T]`, so appending `key.bytes()` would
   allocate a temporary list (`out.extend(List.from(key.bytes()))`).
   Expected `out.extend_from(bytes: []T)` for `T: Clone`, or `extend`
   accepting anything that converts to a slice. `StringBuilder` is a
   `Write`, but it holds text, not bytes.
   Resolved: `List.extend_from` (std.md 3); `append` is deleted.

7. **No fixed-width integer encoding helpers.** [std]

   ```c
   fn le_bytes(n: u32) [4]u8 {
       return [4]u8{ (n & 0xFF) as u8, ((n >> 8) & 0xFF) as u8, ((n >> 16) & 0xFF) as u8, (n >> 24) as u8 };
   }
   fn le_u32(b: []u8) u32 {
       return b[0] as u32 | (b[1] as u32) << 8 | (b[2] as u32) << 16 | (b[3] as u32) << 24;
   }
   ```

   Every binary format needs these. Because `as u8` traps when the value is
   out of range (rightly), each byte needs its own mask; `math.truncate[u8]`
   is longer still. Expected `n.to_le_bytes() [4]u8` and
   `u32.from_le_bytes(b) u32`, or a little `std/encoding/binary` (Go's
   `binary.LittleEndian.PutUint32`).
   Resolved: `std/encoding` (std.md 9.4). `encode` uses `push_le` and
   `put_le`, `replay` uses `get_le[u32]`, and `le_bytes` and `le_u32` are
   deleted.

8. **No CRC-32 in std.** [std]

   ```c
   once let CRC_TABLE: [256]u32 = crc_table();
   ```

   The brief expected this. The table and the loop are 25 lines. CRC-32 is
   in zlib-ng, which `std/compress` would wrap, but that module is v1-tier.
   `std/hash` (core) would be a natural home: `hash.crc32(bytes) u32` and
   an incremental form. The `once let` table was pleasant to write: a
   plain `[256]u32` is allowed, and the spec's own example is a CRC table.

9. **`fail` and `return` are expressions only after `??` and `catch`, so a conditional `catch` needs a `match`.** [language]

   Treating a missing file as empty is the first thing a store does:

   ```c
   let data = match (fs.read(path)) {
       ok(d) => d,
       err(e) if (e.kind == .NotFound) => List[u8].new(),
       err(e) => fail .Io{ path = path, err = e },
   };
   ```

   I first wrote
   `fs.read(path) catch (e) if (e.kind == .NotFound) List[u8].new() else fail .Io{ ... }`,
   which is `syntax-error: expected an expression, found 'if'` (a
   `catch` operand is level 13 and `if` is level 15). With parentheses it
   becomes `expected an expression, found 'fail'`: `fail` is not an
   expression inside an `if` branch. A `catch (e) { ... }` block must not
   complete, so it cannot give the empty list either. The `match` reads
   well, so this may be fine. But the `catch` form is what a C or Swift
   programmer reaches for first, and neither error says what to do instead.
   Resolved: jumps in `if` branches and an `if` as a `catch` handler
   (spec 5.12, 9.4). `Store.open` reads
   `fs.read(path) catch (e) if (e.kind == .NotFound) List[u8].new() else fail .Io{ ... }`.

10. **Guesses that the cheatsheet left me to make, all of which worked.** [docs]

    - `match` on string literals: `"put" => ...`, `_ => fail ...`. The
      cheatsheet's match examples use only integers and enums. I found it
      in spec 6.6 ("a literal pattern is a constant expression of the
      operand's type"). Any command-line tool or interpreter needs it, so
      one line of it in the cheatsheet would help.
    - `if let (value = m.get(key)) { ... } else { ... }`. The cheatsheet
      never shows `else` after `if let`.
    - A tuple element through an optional chain: `let name = cut?.0 ?? line;`
      on a `?(str, str)`.
    - A guard on an `err(...)` arm of a match expression (entry 9).
    - `for (_ in 0..8)`.

11. **Listing `Format` next to a hand-written `format`: generate or check?** [docs]

    ```c
    enum KvError: Format { ... }
    fn KvError.format(self, f: mut Formatter) { ... }
    ```

    The cheatsheet says that listing `Format` *generates* the method, so I
    first left `: Format` off, assuming the listing would conflict with my
    method. Spec 8.3 says that the compiler generates only the methods
    that the type does not declare, and checks the ones it does declare. So
    listing it is right, and the compiler accepts both forms silently. The
    cheatsheet should say "generates those methods unless you write them".

12. **`str` as an error type.** [docs, idiom]

    ```c
    fn parse(line: str) Command ! str {
        ...
        fail "usage: put <key> <value>";
    ```

    The parser's only error content is the message, so `! str` is the
    shortest form, and spec 9.1 allows any named type. I was not sure
    whether this is idiomatic or whether a reader expects
    `enum ScriptError: Format { ... }`. The second writer's choice will
    tell. If `! str` is fine, the cheatsheet could say so; if it is not,
    the spec allows it anyway.

13. **Commands without operands fall through to a shared `fail`.** [idiom]

    ```c
    "list" => if (args == null) { return .List; }
    "count" => if (args == null) { return .Count; }
    ...
    _ => fail fmt.str("unknown command '{}'", name);
    }
    fail fmt.str("usage: {}", name);            // a command without operands had some
    ```

    This is compact, but control flow falls out of the `match`. The
    alternative,
    `"list" => return if (args == null) .List else fail "usage: list";`,
    is not valid (entry 9). A helper `no_operands(args, "list")` adds a
    function for one comparison. I could not find an obviously better
    form.
    Resolved: jumps in `if` branches (spec 5.12). Each arm is now
    `"list" => return if (args == null) .List else fail "usage: list";`.

14. **`io.print` is buffered until exit, not written once per call.** [compiler]

    ```c
    pub fn main() { io.print("one\n"); io.print("two\n"); panic("boom"); }
    ```

    Under `strace`, with standard output redirected to a file, this makes
    one `write(1, "one\ntwo\n", 8)` before the panic message. kv's whole
    standard output is likewise one write at exit. std.md 4.4 says that
    each `io.print` is written with one drain, atomically. Nothing is lost:
    the buffer is flushed at the panic, and `io.eprint` keeps the order
    under `2>&1`. Still, a long-running tool would show no progress, and a
    reader of a log file sees nothing until the process exits. Either the
    runtime or the doc is wrong.
    Resolved: std.md 4.4 now specifies C's buffering (block-buffered
    when not a terminal, flushed before standard error is written) and
    adds `io.flush()`; kv needs no flush.

15. **`main` returns `i32` because of the brief's message format.** [docs, idiom]

    ```c
    pub fn main() i32 {
        ...
        kv(args[1], args[2]) catch (e) {
            io.eprint("kv: {}\n", e);
            return 1;
        };
        return 0;
    }
    ```

    `main() void ! Error` prints `error: <e>` and a return trace, which
    does not fit the `kv: ` prefix that every Unix tool uses. So every real
    tool will write this `catch` in `main`. If that is the intended
    pattern, the cheatsheet could show it. Otherwise a way to choose the
    prefix (the program name) would let `void ! E` serve tools.

16. **Positive: `SortedMap`, `errdefer` and `?.` read well.** [none]

    `collections.SortedMap[str, str]` made `list` and `compact` one loop
    each, in byte order without sorting. `errdefer _ = fs.remove(tmp);`
    expresses "leave no `.tmp` behind on failure" in one line. And
    `args?.cut(" ") ?? fail "usage: ..."` parses an operand in one line.

## On the brief

- "When the data file, or the temporary file of `compact`, can't be ...
  renamed": a rename involves both paths, and the brief does not say
  which one the message names. I used the data file.
- The crash-safety promise of `compact` ("a crash at any point leaves
  either the old file or the new one") needs an fsync before the rename
  to hold against power loss; std has no fsync (entry 4).
- Arguments that are not UTF-8 are unspecified. `os.args()` fails on
  them, and kv prints the usage message.
