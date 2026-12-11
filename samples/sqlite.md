# SQLite event log

A small, deterministic in-memory database app, written in BunnyHopper against the
real SQLite C library. The part of the C API it uses is declared in the sample
with `extern fn`, opaque types and constants (spec 13.4); no header is read.
There is no application C shim, server, network access or persistent database
file.

## Run

You need a C compiler, Python 3.10+, `pkg-config`, and SQLite's library with
its `pkg-config` file (the development package). For example:

- Debian/Ubuntu: `libsqlite3-dev`, `pkg-config` (plus the compiler prerequisites).
- Homebrew: `brew install sqlite pkg-config` (the helper locates keg-only SQLite).

From the repository root:

```sh
make -C bootstrap -j4
python3 samples/sqlite.py
python3 samples/sqlite.py --check
python3 samples/sqlite.py --sanitize --check
```

The helper builds in a temporary directory and removes the executable afterwards.
Use `-o /tmp/sqlite-demo` to keep it, or `--compiler /path/to/bhopc` to use a
private compiler without rebuilding the checkout's binary. Relative output and
compiler paths are relative to your working directory; the helper itself can be
invoked from any directory.

For a custom SQLite installation, set `PKG_CONFIG_PATH` to its `lib/pkgconfig`
directory. `CC` selects the C backend as usual (for example `CC=gcc`). The helper
uses `pkg-config` to supply include paths and link flags, and an rpath for custom
library directories on Linux/macOS. It never installs dependencies.

**Why a Python helper?** The bootstrap driver does not yet implement the package
manifests described by spec 13.4. Its `CC` setting is prepended to each C compiler
invocation, which puts `-lsqlite3` too early for some linkers. The helper supplies
a temporary C compiler wrapper that places the library flags after the generated
objects. It changes no compiler code or global
settings. This workaround can go away when manifest support lands.

Verified on Linux with GCC, both normally and under ASan/UBSan, before the
port to the core redesign (`import c` became `extern fn` declarations). The
ported `sqlite.bhop` and `sqlite2/` build and match `sqlite.expected` on macOS
with Clang. The local
Clang backend currently rejects octal escapes in bhopc's generated layout-assert
messages (`invalid escape sequence` in `_Static_assert`); use `CC=gcc` if you hit
that compiler issue. No generated-C rewriting or compiler workaround is hidden
in this sample.

## What the app does

- Creates an events table with a primary key and a severity `CHECK` constraint.
- Reuses one prepared insert statement to load seven events in a transaction.
  Every event value is a bound parameter, never interpolated SQL.
- Registers `severity_rank(text)`, a C-callable BunnyHopper function, and uses it to
  order the severity report. An invalid argument becomes a SQLite error through
  `sqlite3_result_error`, not a BunnyHopper error crossing the C ABI.
- Prints counts by severity/source, with explicit ordering, and recent errors.
- Tries a batch whose first insert succeeds and whose second violates the
  constraint. `errdefer` rolls the entire batch back; the row count remains seven.
- Checks preservation of UTF-8, an empty string (not SQL NULL), and embedded NUL
  bytes. A source name containing a quote also goes through a bound parameter.
- Reads a string, finalizes its statement, then prints the saved BunnyHopper copy.
- Closes with `sqlite3_close`, which would report `SQLITE_BUSY` if statements had
  leaked. A deferred `sqlite3_close_v2` covers error exits.

## Ownership at the C boundary

The raw-pointer helpers are explicitly `unsafe`: they are local sample plumbing,
not a general safe database wrapper. The caller keeps the database open until all
statements are finalized, and reads columns only while positioned on a row.

`bind_text` copies each BunnyHopper string into a `sqlite3_malloc64` allocation, passing
an explicit byte length and the exported BunnyHopper `free_text` destructor callback.
SQLite owns the allocation from that call, including on bind failure for these
non-null, non-negative-length arguments. Reset/clear/finalize release the bindings;
C never retains a pointer into a BunnyHopper string. The binding in `sqlite2/` uses
`SQLITE_TRANSIENT` instead, written as a `bitcast` of -1 (spec 13.4), so that
SQLite copies the text.

Column text is copied and UTF-8 validated **before** the next step/reset/finalize,
from a `raw_slice` that lives only during that call.
Neither callback retains a BunnyHopper object or lets a BunnyHopper error escape into C.
Cleanup ignores reset/finalize status because an earlier failed step can be
reported again there; the original error has already been copied and propagated.
Rollback is best-effort during error unwinding, and closing is the final fallback.

## Regression check

`--check` requires exit status zero, empty stderr, and stdout byte-for-byte equal
to [`sqlite.expected`](sqlite.expected). It checks successful output as well as
the expected constraint and callback failures, rollback, and text lifetime edges.
The app also validates the rollback count and the special text values internally.

`--sanitize` instruments the generated BunnyHopper C and runtime with ASan/UBSan; it
links the installed SQLite library, which is not itself rebuilt with sanitizers.
This optional external-dependency sample is not part of the default conformance
suite. Run the commands above explicitly when changing C interop.
