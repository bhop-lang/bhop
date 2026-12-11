# What lib/std needs from bhopc

The library was rewritten for the core redesign (K5 of
bootstrap/REDESIGN-STATUS.md) before bhopc implements it, so it relies on
things bhopc does not do yet, or does differently. Each item names the
files that depend on it.

## Builtins and hooks

- `builtin.buf_slice(b, n)` and `builtin.buf_slice_mut(b, n)` are view
  expressions, as `raw_slice` and `raw_slice_mut` are (spec 13.1): written
  as an argument (the second with `mut`), a receiver, a `for` operand, or
  indexed, never bound by `let`. Indexing one, `buf_slice_mut(b, 1)[0]`,
  is a place, which may be the receiver of a `mut` method or a `mut`
  argument. map.bhop reaches its table only this way.
  `builtin.str_bytes(s)` is a view expression too (str.bhop, hash.bhop).
- `s.bytes()` on a `str` is bhopc's own, a view expression (std.md 3);
  str.bhop no longer declares `Str.bytes`.
- The prelude's private hooks changed: `List.spare` and `List.grow_len`
  are replaced by the public `unsafe fn List.fill_spare(mut self, body:
  do([]mut T, mut usize))` (std.md 4.1); `List.extend_from` (a constrained method) by the private
  `List.clone_from(xs: []T)`, called only from functions that have
  `T: Clone`, so its `buf_clone_from` is checked at those instances;
  `List.swap_at` is the public `List.swap`. `ListTake`, `ArrayLoop`,
  `loop_take`, `from_array`, `split_off` and the `Map` hooks
  (`find`, `add`, `discard`, `insert_new`, `insert_unique`,
  `replace_value_at`) are kept; `Map.hasher`, `Set.hasher` and
  `Set.with_hasher` are new and public.
  `MapTake`, `SetTake` and `DequeTake` are gone: a consuming loop over a
  declared type calls `each_move` (spec 6.5), so bhopc's consuming loop
  hooks remain only for `List` and arrays.
- Bodies of `builtin.pending()` that bhopc must write (intrinsics):
  - prelude/task.bhop: `Mutex.lock`, `lock_poisoned` and `lock_when` now take
    a block (`do(mut T)`) instead of a `fn`, and return `void ! LockError`;
    `Mutex.into_inner` is new. `Task.join_op`, `Channel.recv_op` and
    `Channel.send_op` are back, returning `sync.Op[...]` (spec 11.5);
    `sync.Op` is a plain struct again, with the old fields, and bhopc must
    report `op-outside-select` for it.
  - std/sync: `Condvar.wait` is gone (`Mutex.lock_when` replaces it).
  - prelude/error.bhop: `Err.downcast[E: Clone](self) ?E`, new.
  - std/testing: `allocations() u64`, new.
  - std/sort: `slice_swap[T]`, as before.
- The std-only unsafe `builtin.str_take_bytes(mut bytes)` adopts a `List[u8]`
  allocation into a counted string and clears its buffer/length/capacity.
  `str.from_utf8_owned` validates before calling it; consuming
  `StringBuilder.finish` relies on the builder's valid-text invariant.
- `builtin.fmt_str` and `builtin.fmt_append` are called with a spread pack
  (`..args`) where they forward one (fmt.bhop).

## Language features the library uses before bhopc has them

- Blocks (K4): `do(...)` parameters, block arguments, `for` over a
  declared type calling `each`, `each_mut` and `each_move`. Every
  collection's access and iteration, `str.split`/`lines`/`fields`,
  `Mutex.lock`, std/sort's comparison.
- Methods of a generic type written without constraints,
  `fn Map[K, V].len`, which may use the constraints of the type's
  declaration (`struct Map[K: Eq + Hash, V]`), including `MapTable`'s.
- No `Send` interface: it is gone from spec 8.5, so the library lists it
  nowhere. bhopc's universe and conformance lists must drop it.
- Conformance by listing only (8.3): the prelude's error enums
  (`ChannelError`, `LockError`, `SpawnError`) and `Panic` now write their
  `format`; `Panic` lists `Format`.
- `Box[T]`: box.bhop no longer declares `format`; `*b` is bhopc's.
- Platform files (spec 10.7): std/target declares its constants in
  `os_<name>.bhop` and `arch_<name>.bhop`; bhopc must select files by
  suffix.
- `import "std/hash" as hashing;` in std/seq, which declares a function
  `hash`.

## From the other modules

- C shims: `lib/std/fs/shim.c` and `lib/std/os/shim.c` must be compiled
  and linked with their modules (std has no manifest to name them). The
  runtime must export `bhop_argc`, `bhop_argv`, `bhop_os_exit`,
  `bhop_fd_read`, `bhop_fd_write`, `bhop_wait_fds`, `bhop_child_watch`,
  `bhop_child_wait`, `bhop_child_kill`, `bhop_child_end` and
  `bhop_child_release`, which os.bhop declares with `extern fn`.
- No std module uses another's private items: what they share is public
  (`IoError.of`, `IoError.os`, `File.from_raw_fd`, `File.raw_fd`,
  `List.fill_spare`). bhopc's rule that std modules see the prelude's
  private items (bootstrap/DESIGN.md 7.14) can go. The `builtin.`
  intrinsics stay visible to every std module (json calls
  `builtin.str_from_bytes`).
- `io.StringWriter` accumulates arbitrary bytes (std.md 4.1); `StringBuilder`
  does not conform to `io.Write`. Converting the writer into a string or
  builder validates the complete byte buffer. Builder bulk appends validate
  byte inputs or check the boundaries of an existing string range. There is
  no intrinsic that turns borrowed bytes into an owning-looking string.
- Also used, unchecked: `shared DirFd` with a `drop`; `var (a, b) =
  tuple`; `ptr_of(mut st)` to an `extern fn`; a `shared Atomic[u64]` in
  a `once let` (json token ids); `x == null` on an optional of a type
  parameter; `K.decode(mut d)` on a type parameter; `enum as u8`;
  `match` on `T ! E` with `ok(p)` and `err(p)`; kernel functions that
  panic (encoding `put_le`); a function ending in a `match` whose arms
  all return.
- `time.after` and `wall_ns`.
- Public `@track_caller` and std-only `builtin.caller_panic("kind", msg)`:
  a panic of that kind reported at the call of the tracked function.
  `runtime.invalid_argument` exposes the safe argument-checking boundary
  to ordinary packages; the raw builtin remains std-only.
