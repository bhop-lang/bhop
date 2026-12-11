# kv, writer b: friction log

All 31 tests pass. The compiler accepted every form I wrote as the spec
describes it; no entry below is a compiler crash or miscompile. Most
friction is in `std/fs` and `std/io`, which is where this app lives.

Update (std batch 1 and K1-K3): the app now uses `std/encoding`,
`List.extend_from`, `File.write_all`, `set_len` and `sync`, the
catch-or-fail `if` handler, and `fail if ... else ...`. It still passes
all 31 tests. Each append is one `write` and an `fsync` before `ok`,
`compact` syncs the temporary file before the rename, and a torn tail is
cut with one `ftruncate` (checked with `strace`).

1. **No way to cut a file to a length.** *(std)*

   ```c
   err(.Torn) => {
       ...
       try replace(path, bytes[..at]);          // write <path>.tmp, rename over <path>
       file = try open_log(path);               // the file that replaced it
       break;
   }
   ```

   Recovery must cut the file to `o` bytes. `fs.File` has no `set_len`
   (ftruncate) and `fs.Options` has no way to open at a length, so I copy the
   good prefix to `<path>.tmp` and rename it over the data file, reusing
   compaction's `replace`. That is crash-safe, but it copies the whole file
   to drop a few bytes, and it changes the inode under the append handle,
   so the handle has to be reopened. Expected `f.set_len(at)`, as Rust's
   `File::set_len`.
   Resolved: `File.set_len` (std.md 6). Recovery calls
   `file.set_len(at as u64)` on the append handle, which stays open.

2. **No `math.truncate[u8]`; `as u8` on a wider value traps.** *(std, docs)*

   ```c
   out.push(((v >> (8 * i) as u32) & 0xFF) as u8);   // WORKAROUND: FRICTION 2
   ```

   My first version was `(v >> (8 * i) as u32) as u8`, the C habit, and it
   panicked with `conversion-out-of-range` on the first record. That is the
   spec (5.6), and right, but taking the low byte is the most common
   conversion in binary encoding, and the cheatsheet only says "failed
   `as`" panics without naming the way to keep low bits. Spec 5.6 and
   std.md name `truncate[T](x)` in `std/math`, but `lib/std` has no `math`
   module, so I mask first. Expected: `math.truncate[u8](v >> s)` to exist,
   and the cheatsheet's conversions section to mention it next to "`as`
   traps if out of range".
   Resolved: `math.truncate` exists (std.md 13.3), but `std/encoding`
   (entry 3) made it unnecessary here: the masks are gone with
   `push_u32` and `set_u32`.

3. **No little-endian helpers and no CRC-32.** *(std)*

   ```c
   fn push_u32(out: mut List[u8], v: u32) { ... }
   fn set_u32(dst: []mut u8, v: u32) { ... }
   fn get_u32(b: []u8) u32 { ... }
   fn crc32(bytes: []u8) u32 { ... }        // and a 256-entry table in a `once let`
   ```

   Every binary format needs fixed-width little- and big-endian reads and
   writes; I wrote three loops. Expected something like
   `u32.from_le(b[0..4])` and `u32.to_le(v) [4]u8`, or an
   `encoding.le` module. The brief allows a hand-written CRC-32; a
   `std/hash` or `std/compress` (zlib is already planned for v1) CRC-32
   would be expected in a systems language's library. The table as
   `once let CRC_TABLE: [256]u32 = crc_table();` read well.
   Resolved for the integers: `std/encoding` (std.md 9.4). `push_le`,
   `put_le` and `get_le[u32]` replace `push_u32`, `set_u32` and `get_u32`.
   There is still no CRC-32 in std.

4. **Writing bytes to a `File` goes through `Sink.drain`.** *(std)*

   ```c
   while (done < buf.len()) {                   // more than once only after a short write
       done += self.file.drain([_][]u8{ buf[done..] }, 1)
           catch (e) fail .Io{ path = self.path, err = e };
   }
   ```

   The brief wants each record written with one write call. `File` has no
   `write` or `write_all` of its own: the documented way to write is an
   `io.Writer`, whose `write_all` may split a record across a buffer
   boundary into two writes unless the buffer is sized to the largest
   record (13 + 1024 + 2^20 bytes). So I called the sink's `drain` with a
   one-element array of slices and a `splat` of 1, which is a low-level
   interface meant for `Writer`. Expected `f.write(bytes) usize ! IoError`
   (one write(2)) and `f.write_all(bytes) void ! IoError` on `File`.
   Resolved: `File.write_all` (std.md 6), in `Store.log` and `replace`.

5. **No `fsync`.** *(std)*

   The brief promises that a crash at any point of `compact` leaves the old
   file or the new one, and that a record is in the file before `ok` is
   printed. Neither holds across a power failure without `fsync` of the
   temporary file before the rename (and of the directory after it), and
   `File` has no `sync`/`sync_data`. The app is crash-safe only against a
   process crash. Expected `f.sync() void ! IoError`, and `fs.write` to
   have a variant that syncs.
   Resolved for files: `File.sync` (std.md 6). `Store.log` syncs before
   `ok` is printed, and `replace` opens `<path>.tmp`, writes and syncs it
   before the rename. Syncing the directory after the rename is still not
   specified.

6. **`IoError` prints as a struct dump.** *(std, docs)*

   ```
   kv: nosuch: IoError{ kind = NotFound, op = Open, path = nosuch, os_code = 2, detail = null }
   kv: ro: IoError{ kind = Other, op = Open, path = ro, os_code = 21, detail = null }
   ```

   The brief says the error's text is "whatever the error prints", and
   this is what it prints: the derived `Format`. A user-facing tool wants
   `No such file or directory` (strerror) or `not found`. Expected a
   hand-written `IoError.format` giving something like
   `open nosuch: not found` (and `{:?}` for the struct). Two smaller
   points: `EISDIR` maps to kind `Other`, and the derived `Format` prints
   the `str` field unquoted (`path = nosuch`). std.md 5.1 says so (each
   field in its `{}` form), but the cheatsheet says a derived `Format`
   "prints like a literal", and a literal would be `path = "nosuch"`: the
   cheatsheet's wording misleads for `str` fields (docs).
   Resolved: IoError's message (std.md 4.3), with kinds `IsDirectory` and
   `NotDirectory`: `kv: /tmp: read /tmp: is a directory`. The brief's
   `kv: <path>: ` prefix now repeats the path the message holds (entry 9).

7. **A `catch` handler can't choose between a value and `fail`.** *(language)*

   ```c
   // What I wanted to write: a missing file is an empty store.
   let bytes = fs.read(path) catch (e)
       if (e.kind == .NotFound) List[u8].new() else fail .Io{ path = path, err = e };
   ```

   This is a syntax error: a handler is a block, a `coalesce` or a jump,
   not an `if` expression; and `fail` is not an expression inside an
   `if`'s branches either. A block handler must not complete, so it
   cannot give the value. The same rule rejected
   `fail if (end == b.len()) .Torn else .Corrupt;`, which I wrote as two
   `if` statements. The only way left to handle one error kind and
   propagate the others is a `match` on `ok(..)`/`err(..)` with a
   mutable local, which is heavier than the problem. I sidestepped it by
   creating the file first (`fs.open(path, .{ append = true, create = true })`)
   and then reading it by path, which costs a second open. "Recover
   from `NotFound`, propagate the rest" is the most common error
   handling in file code; it should have a one-line form, e.g. letting a
   handler be an `if` expression whose branches may be jumps. The
   cheatsheet does not say what a handler may be, so I found out from
   the parser and A.5.
   Resolved: jumps in `if` branches and an `if` as a `catch` handler
   (spec 5.12, 9.4). `Store.open` reads the file with
   `fs.read(path) catch (e) if (e.kind == .NotFound) List[u8].new() else fail ...`
   before opening the log, and `decode` says
   `fail if (end == b.len()) .Torn else .Corrupt;`.

8. **No way to read the rest of an open `File`.** *(std)*

   Following 7, I have an open `File` but must call `fs.read(path)`
   again, by path, because reading a whole open file needs an
   `io.Reader` plus `read_to_end` plus `into_inner` (`File.read_all`
   exists but is private). Expected `f.read_to_end(mut out)` on `File`,
   or `fs.read` to be enough on its own (see 7).
   Resolved by entry 7: `fs.read` is enough on its own.

9. **Path context on every I/O error.** *(language, std)*

   ```c
   fs.write(tmp, bytes) catch (e) fail .Io{ path = tmp, err = e };
   fs.rename(tmp, path) catch (e) fail .Io{ path = tmp, err = e };
   ```

   Seven call sites wrap the error to attach the path the message needs.
   `@from Io(io.IoError)` would let `try` wrap it but would lose the path.
   `IoError` has a `path` field, but whether to rely on it is unclear:
   `fs.read`, `fs.open` and `fs.write` set it, `File.drain` leaves it
   `null`, and `rename` has two paths. I kept my own path in the
   `Failure.Io` variant. Unsure which is idiomatic; a
   `catch (e) fail e.context(path)` like `Error`'s would be the short
   form, but it would make my error type `Error` and lose the exhaustive
   `match` in `Failure.format`.
   Partly resolved: a `File` keeps its path and its errors name it
   (std.md 6). The wrapping stays, because the brief's message names the
   path first and a rename's error names only one of its two paths.

10. **Appending a slice to a `List[u8]`.** *(std)*

    ```c
    fn push_bytes(out: mut List[u8], bytes: []u8) {
        for (b in bytes) { out.push(b); }
    }
    ```

    `List.extend` takes `move List[T]`, so appending a `[]u8` needs a loop
    or `out.extend(List.from(key.bytes()))`, which allocates a copy. Expected
    `extend_from(self, xs: []T)` for `T: Clone`, or `extend` to accept
    anything that converts to a slice, as `List.from` does.
    Resolved: `List.extend_from` (std.md 3); `push_bytes` is deleted.

11. **Splitting off a command name.** *(docs)*

    ```c
    let parts = line.cut(" ");
    let name = parts?.0 ?? line;
    let operands = parts?.1;                     // null when there is no space
    ```

    This reads well, but I guessed that `?.0` works on an optional tuple;
    the cheatsheet shows `?.field` and `?[i]` only. My first idea,
    `let (name, rest) = line.cut(" ") ?? (line, null);`, does not type,
    because `(str, str)` and `(str, null)` differ.

12. **Match on strings with a shared fall-through.** *(docs; unsure which form)*

    ```c
    match (name) {
        "put" => { ... return .Put{ ... }; }
        "get" => return .Get(try key_operand(operands, "usage: get <key>"));
        "list" => if (operands == null) { return .List; }
        ...
        _ => fail fmt.str("unknown command '{}'", name);
    }
    fail fmt.str("usage: {}", name);             // a command without operands got some
    ```

    String literal patterns work, but the cheatsheet only shows integer,
    range and enum patterns, so I checked spec 6.6 first. I was unsure
    between this fall-through after the `match` and a helper
    `no_operands(operands, .List, "usage: list")` per arm. The fall-through
    is shorter but makes the reader notice that some arms do not return.

13. **A `str` as the error type.** *(docs; unsure)*

    `fn parse(line: str) Command ! str` fails with the message itself
    (`fail "empty key";`). Spec 9.1 allows any named type, and it is the
    simplest thing here, but none of the docs' examples uses a `str` error,
    so I don't know whether an error enum would be the expected style. With
    `try check_key(key)` inside `parse`, the `str` error passes through
    unchanged, which is convenient.

14. **`os.args()` can fail.** *(std)*

    ```c
    let args = os.args() catch List[str].new();
    ```

    A non-UTF-8 argument fails `os.args()`; I map that to "wrong number of
    arguments" so it prints the usage, which is slightly dishonest. The
    data file is a path, so a real tool might want `os.args_bytes()`, but
    then every `fs` call needs a `str`. Expected nothing different, but a
    note in the docs on what a tool taking file names should do.

15. **Blank lines: no "only these bytes" test.** *(std, minor)*

    `trim()` uses Unicode whitespace, so "only spaces and tabs" needs a
    hand loop (`is_blank`). A `trim_matches`/`all(pred)` on `[]u8` would
    do, but iterators have no adapters by design, so the loop is fine.

16. **`main` returning a status.** *(none; noting the form)*

    ```c
    run(args[1], args[2]) catch (e) {
        io.eprint("kv: {}\n", e);
        return 1;
    };
    return 0;
    ```

    `void ! Error` from `main` prints `error: ...` and exits 1, which does
    not fit the brief's `kv: ...` messages or status 2, so `main` returns
    `i32` and `run` returns `void ! Failure` with a hand-written `Format`.
    This felt natural.
