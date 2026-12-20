# The BunnyHopper runtime

The runtime is the C code that runs **inside a compiled BunnyHopper program**.
It provides services that cannot be expressed as ordinary generated C alone:
managed memory, task scheduling, synchronization, error reporting, and parts
of formatting and I/O. It is not a separate server or a tool you launch.

Most BunnyHopper users do not call this C interface directly. They use language
features and the [standard library](../docs/std.md); the compiler generates
calls into the runtime on their behalf. This guide is for understanding
that boundary and finding the code behind it.

## Application ownership boundary

On the hierarchical-concurrency branch, safe applications cannot name public
Channel, Mutex, Atomic, Condvar or Semaphore APIs. Controllers own mutable
resources; workers use immutable inputs and return owned results. The runtime
still uses internal synchronization for scheduling, counts, I/O, cancellation
and publication. Legacy queue/lock C implementations remain internal and are
not exposed by the prelude or compiler intrinsics.

Opaque process identities, used for JSON token provenance, are allocated by
`runtime.unique_id`. Its internal relaxed atomic guarantees non-reuse, not
payload publication; exhaustion panics before wrapping. Callers cannot target,
read or reset the allocator's state.

## How it fits into a build

The working compiler, [`bhopc`](../bootstrap/README.md), translates BunnyHopper
to C. The generated C includes [`bhop_rt.h`](bhop_rt.h), and the C toolchain
compiles and links [`bhop_rt.c`](bhop_rt.c) with the program:

```text
BunnyHopper source -> bhopc -> generated C + runtime -> C compiler -> executable
```

The runtime supports Linux and macOS on x86-64 and AArch64. It uses C11
with GCC/Clang extensions, the C and math libraries, and POSIX threads.
Linux programs also link `libatomic`; macOS uses the compiler runtime for
atomic operations.

The runtime supplies C's process entry point, `main`. Generated code
supplies `bhop_main`, which calls the BunnyHopper program's `main` function.
This lets the runtime initialize program state before BunnyHopper code runs
and complete cleanup afterwards. C tests with their own entry point can
compile the runtime with `BHOP_RT_NO_MAIN` defined.

### Build and test

From the **repository root**:

```sh
make -C bootstrap -j4
```

This builds `bootstrap/build/bhopc` and
`bootstrap/build/runtime/libbhop_rt.a`. The archive checks that the runtime
builds with warnings treated as errors. Normal `bhopc build` commands
compile the runtime from source with the program's options, rather than
always linking that prebuilt archive. This is why a program's sanitizer
and optimization settings also apply to its runtime.

Runtime behavior is tested through BunnyHopper programs. For example:

```sh
python3 tests/run.py tests/conformance/09-errors --jobs 4
python3 tests/run.py tests/conformance/11-concurrency --jobs 4
```

The [bootstrap guide](../bootstrap/README.md#running-tests) explains the
runner and the difference between sanitizing the compiler and sanitizing
a program. The [scale tests](../tests/scale/README.md) measure how resource
use grows; they serve a different purpose from these correctness tests.

## The main concepts

### Values, references, and generated cleanup

Some BunnyHopper values own resources and must release them when they leave
scope. Others refer to counted objects: a `shared T` is a handle to an
immutable object on the heap, with an atomic count, that may be shared
between tasks. A `str` is immutable text whose slices may share a
reference-counted byte buffer.

The compiler generates small helper functions for each type that needs
them. These are often called **glue**: they tell the runtime how to destroy
a value, release its parts, or visit the handles it contains, without
needing to know each user-defined type's C layout.

Destruction is more than calling `free`. The last release of an object
runs its `drop` and destroys its parts depth-first, without deep C
recursion. A panic ends the process without running pending destructors.

### Tasks run on native threads

Each spawn starts a pthread. A scope tracks its children and waits for completion. A blocked task waits on its own thread; a condition variable wakes it when its result is ready, it is cancelled or its deadline passes. A separate native helper handles descriptor readiness. No runtime worker schedules or migrates tasks. See [Concurrency](../spec/11-concurrency.md).

The stack check reads a thread-local limit. On macOS, generated code
can read the slot directly because a task stays on its native thread.
The compiler can reuse the slot address within a function, including
across blocking calls. The runtime still sets the limit when a thread
attaches and clears it before reporting an overflow. A failed check
with a nonzero limit cannot resume, which lets the C compiler combine
redundant checks after inlining.

### Errors, panics, and cancellation

These have different roles and must not be conflated:

- **Errors** are values returned through error unions. They can carry
  context and a return trace. An unhandled error returned from `main`
  is reported on standard error and exits with status `1`.
- **Panics** report failed runtime checks or explicit `panic` calls and end
  the process with status `101`, including when a worker panics.
- **Cancellation** asks operations in a scope to stop. Blocking operations
  follow their specified cancellation behavior; it is not an arbitrary
  asynchronous exception at any instruction.

The exact observable output is defined by
[the test contract](../docs/test-contract.md#2-program-behavior), and panic
names are listed in [the diagnostics reference](../docs/diagnostics.md).

### Formatting, operating-system I/O, and C calls

Formatting helpers back `io.print`, `std/fmt`, and the diagnostic `kprint`
operation. `kprint` writes to standard error; inside a parallel loop it
uses a bounded message ring that is flushed when the loop completes.
The shared format-specification parser is in [`bhop_spec.h`](bhop_spec.h),
so compile-time checks and runtime formatting use the same syntax.

The runtime also connects standard-library streams, files, and child
processes to native readiness notifications. Blocking C calls execute on the task’s own thread. Exported BunnyHopper functions called
from a foreign C thread attach that thread to runtime task state for the
call. See [the C interoperability rules](../spec/13-c-interop.md) before
changing either boundary.

## Runtime settings

These variables affect a **running BunnyHopper program**, not the compiler's
parallel C compilation:

| Variable | Meaning |
|---|---|
| `BHOP_REPORT_LEAKS=1` | Report counted objects still alive at exit, excluding objects reachable from initialized `once let` values. This is not a report of every kind of heap allocation. |
| `ASAN_OPTIONS` | Overrides AddressSanitizer settings in an ASan-instrumented program. The runtime enables stack-use-after-return detection by default. |
| `LSAN_OPTIONS` | Overrides LeakSanitizer settings where supported. The runtime enables unaligned pointer scanning for `@packed` ownership graphs by default. |

The separate `BHOPC_JOBS`
setting controls missing C-file compiles during a cached compiler build.

## Finding the implementation

[`bhop_rt.h`](bhop_rt.h) is the declaration and layout reference for the
compiler/runtime C interface. These are implementation interfaces, not
replacements for the public BunnyHopper library API. Start with the header's
comments, then find the definitions in [`bhop_rt.c`](bhop_rt.c):

| Area | Names to look for |
|---|---|
| Entry, process exit, panics | `bhop_main`, `bhop_exit`, `bhop_panic*` |
| Errors and return traces | `bhop_error*`, `bhop_trace_push`, `bhop_main_error*` |
| Text and formatting | `bhop_str*`, `bhop_fmt*`, `bhop_kbuf*` |
| Numeric representations and conversions | `bhop_f16`, `bhop_bf16`, conversion helpers in the header |
| Counted objects | `bhop_type`, `bhop_share_new`, `bhop_ref*` |
| Task state, scopes, scheduling | `bhop_tstate`, `bhop_task*`, `bhop_park`, `bhop_unpark` |
| Synchronization | `bhop_chan*`, `bhop_mutex*`, `bhop_condvar*`, `bhop_sem*`, `bhop_once*` |
| Streams and processes | `bhop_stream*`, `bhop_child*` |
| Container storage and multidimensional views | `bhop_buf*`, `bhop_view*` |

[`bhop_case.h`](bhop_case.h) contains generated Unicode case tables;
[`gen_case.py`](gen_case.py) explains how to regenerate them. Regeneration
uses Python's Unicode database, so it is a deliberate data update, not a
normal build step.

### Before changing the C interface

Read the relevant section of [the implementation design](../bootstrap/DESIGN.md#7-runtime)
and the compiler's [C emitter](../bootstrap/src/cgen.c) together. In particular:

- Keep layouts, ownership transfers, and generated glue in agreement.
- Do not cache thread-local addresses across an operation that can park a task.
- Preserve the scheduler's lock order; do not hold runtime locks across a park.
- A helper marked `BHOP_NOTHROW` must not unwind through its caller. Stopped-task
  reclamation depends on correct unwind and cleanup information, including
  compilation with `-fexceptions`.
- Keep task-local initialization images distinct from mutable task instances;
  sanitizer treatment of the images must not disable checks on the instances.

Tests should assert language behavior through the existing conformance
runner where possible. See [the test contract](../docs/test-contract.md)
for panic output, cancellation results, worker settings, and resource bounds.

## Distribution

Choose MIT or Apache 2.0 for first-party runtime code. The runtime exception
permits distribution of compiled programs without the first-party runtime
notices covered by the exception. Include the Unicode notice with
distributions that contain the Unicode case data.
[Project license](../LICENSE) · [Runtime exception](LICENSE-EXCEPTION) ·
[Unicode license](LICENSE-UNICODE)

Generate a notice file with the same version of `bhopc` you used to build
the program, then include it in the documentation shipped with the executable.

```sh
bhopc runtime-notices > BHOP-NOTICES.txt
```

The command prints project credits, the full license texts for BunnyHopper's
first-party runtime and libraries, the runtime exception, and the Unicode
and GGML notices. It emits the complete set for the compiler's bundled
libraries regardless of which modules the program uses. Include notices for
any other dependencies alongside this file.
