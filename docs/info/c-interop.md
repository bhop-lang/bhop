# C interop and unsafe

BunnyHopper calls C libraries directly through `extern fn` declarations and `unsafe`
blocks.

## Core pieces

- `extern fn name(a: i32, p: *const u8) i32;` declares a C symbol; calling it
  requires an `unsafe { ... }` block.
- Raw pointers: `*const T` and `*mut T`. Dereferencing, pointer arithmetic,
  and `bitcast` require `unsafe`.
- C strings: `cstr` is a NUL-terminated string handle (`bhopc info cstr`).
  Convert to a validated BunnyHopper `str` with `c.to_str()` or `str.from_utf8(raw_slice(p, n))`.
- Building slices from raw pointers: `raw_slice(p, len)` produces a temporary
  `[]T` slice — keep it scoped to the call that consumes it.
- Native C/Objective-C sources and link flags are declared in `bhop.manifest`.
- Full specification: [spec/13-c-interop.md](../../spec/13-c-interop.md).
