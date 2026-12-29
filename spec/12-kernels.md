# 12. Kernels and devices

Kernels are an allocation-free, statically specialized subset of BunnyHopper.
A kernel call executes in its calling task; it does not implicitly launch work
or grant mutable access to another task's storage. Ordinary structured tasks can
call kernel helpers on read inputs or private working state (11.2, 11.6).
Device execution is not currently specified (12.4).

## 12.1 Kernel functions

```c
kernel fn saxpy(a: f32, x: f32, y: f32) f32 {
    return a * x + y;
}

kernel fn blur_at(img: []f32, w: usize, i: usize) f32 {
    ...
}
```

`kernel fn` declares a function that obeys the kernel subset. A kernel function
can be called from anywhere. Calls from kernel code may only go to kernel
functions. Whether a function is a kernel is part of its signature, so the check
is local to each function. An `extern kernel fn` declares a separately
implemented helper, not a kernel body or a dispatch entry (see
[12.5](#external-kernel-helpers)).

## 12.2 The kernel subset

Code in a `kernel fn`:

- uses only kernel-compatible types (see [3.1](03-types.md#31-type-kinds)):
  plain types, slices and
  N-dimensional views of kernel-compatible types, and `fn` parameters whose
  parameter and result types are kernel-compatible (see below). Slices,
  views and `fn` values are parameter-only (3.6), so a kernel that works on
  a grid takes it as a view parameter (`out: [rank 2]mut f32`) or as separate
  slice parameters (`xs: []mut f32, ys: []mut f32`), and its caller writes
  the view at the call: `blur(mut data.reshape(h, w))`;
- does not allocate (`Box.new`, `share`, owned collections);
- does not use `shared`, `str`, `dyn`, `Box` or `shared fn`;
- does not use block arguments or block parameters (5.15), so a `for` in
  kernel code is over a range or a built-in sequence: a block argument, or
  a call of a block parameter, in kernel code is `non-kernel-call`, and a
  block type in a kernel function's signature is `non-kernel-type`;
- does not use module-level variables: `var` (which needs `unsafe`),
  `task_local var`, or `once let`; module-level `let` and `const` values can
  be read;
- calls only kernel functions, directly or through `fn` closures
  (see below), and never through function pointers (`extern fn`). A direct
  call to an `extern kernel fn` is allowed; an ordinary `extern fn` is not;
- does not contain inline `asm` (`asm-in-kernel`, 13.7). A call to an
  external helper implemented in assembly is not an `asm` statement;
- is not recursive, directly or through other kernel functions;
- does not use `unsafe`, `defer`, `scope`, `spawn`, `select`, or a blocking
  operation (11.1);
- uses only structured control flow: `if`, `if let`, `match`, `while`,
  `for`, `break`, `continue`, `return`, `catch` and `??`.

Predeclared functions and methods whose parameter and result types are
kernel-compatible, other than `share`, `unshare`, `Box.new` and those with
a function or block parameter, are kernel functions, such as `len` of a slice, the methods of `Range` and `blend`, and
so are `assert` and `panic`, whose message in kernel code is a string
literal. Standard library functions are kernel functions
when they are declared `kernel fn`, as every function of `std/math` is
([std 2](../docs/std.md#module-index)).

Generic kernel functions are allowed when their type parameters are constrained
by `Plain` or an interface that includes it:
`kernel fn scale[T: Number](x: T, k: T) T`.

### Wrapping integer arithmetic and `kernel? fn`

Inside a `kernel fn` (and any function literal written inside it), `+`, `-`,
`*`, unary `-`, and `+=`, `-=`, `*=` on integer and integer-vector types wrap
in two's complement (identical to `+%`, `-%`, `*%`) rather than trapping on
overflow. Division and remainder (`/`, `%`) by zero or `MIN / -1` and
`MIN % -1`, out-of-range shifts (`<<`, `>>`), out-of-range conversions (`as`),
and bounds checks still trap as in ordinary functions; explicit checked
arithmetic inside a kernel can use `math.checked_add`, `math.checked_sub`, and
`math.checked_mul`.

A function declared `kernel? fn` obeys all the kernel subset rules (and may be
called from both ordinary and kernel code), but inherits its integer overflow
mode from its caller: calls from ordinary `fn` code trap on overflow, while
calls from `kernel fn` code wrap (and calls from another `kernel? fn` propagate
that caller's mode). Every function of `std/math` is declared `kernel? pure fn`,
so `math.abs(i32.MIN)` traps when called from ordinary code and wraps when
called from a `kernel fn`.

### Field paths

A function literal of kernel code (see below) reaches the values of the
enclosing scope through *field paths*:
a local variable or parameter of the enclosing scope, `self` included,
followed by zero or more field names or tuple indices, such as `xs`,
`self.xs`, `s.pos` or `sim.state.vel`. Each field name or index is
applied to a struct or tuple held directly: a field path does not
continue through a `Box` (`*b`), a `shared` handle, an optional or an
index. So for `r: shared S` the longest field path in `r.xs[i]` is `r`,
and in `s.rows[0].xs[i]` it is `s.rows`.

Such code *uses* a field path when it uses the path's value other than to
reach a longer field path: when it indexes or slices it, calls a method on
it, passes, binds, copies, reads or writes it as a whole, or reaches
through it a part that does not continue the path (through a `Box`, a
`shared` handle, an optional or an index). The values of the enclosing scope that
the code uses are the field paths it uses, and not the shorter paths they
extend, the variable included. The rules of this section apply to each of
them as to a variable of that type: its type must be kernel-compatible,
or be an array, owned collection or device buffer, accessed as if it were
a slice, whose slice type is kernel-compatible (`non-kernel-type`
otherwise). So with

```c
struct Bodies { name: str; pos: List[f64]; vel: List[f64]; mass: List[f64]; }

kernel fn fold(n: usize, f: fn(usize) f64) f64 {
    var total = 0.0;
    for (i in 0..n) { total += f(i); }
    return total;
}
fn Bodies.position_total(self) f64 {
    return fold(self.pos.len(), fn(i) => self.pos[i]);
}
```

the literal uses `self.pos` as a read slice of `f64`, not `self` as a
whole. Using `self.name`, or the receiver as a whole, would be
`non-kernel-type`. This is a synchronous kernel callback, not a worker capture.

This rule is about types only. The operands that a function literal gives
the call it is given to are the places it names, with their paths, by the
rule of [7.3](07-memory.md#fixing-arguments) and
[7.5](07-memory.md#75-blocks-and-function-literals), and a write through a
field path still needs a mutable place (6.2).

### Closures in kernel code

Kernel code may use `fn` closures (see
[3.7](03-types.md#37-function-types)), and kernel functions may take them as
parameters. A method or associated function declared `kernel fn` is a kernel
function, and what this section says of a kernel function's closure
parameters holds of its closure parameters too:

```c
kernel fn reduce_range(lo: usize, hi: usize, init: f32,
                       f: fn(usize) f32, combine: fn(f32, f32) f32) f32 {
    var acc = init;
    for (i in lo..hi) { acc = combine(acc, f(i)); }
    return acc;
}

kernel fn row_sum(m: []f32, w: usize, row: usize) f32 {
    return reduce_range(0, w, 0.0, fn(i) => m[row * w + i], fn(a, b) => a + b);
}
```

A closure in kernel code is a function literal whose body is kernel code,
the name of a kernel function, or a closure parameter of the enclosing
kernel function. A literal uses the enclosing variables in place (7.5), so
it uses only what kernel code may use: plain values and slices and views of
plain data. An owned collection of the enclosing code is used as a
read-only slice of it. A literal uses the field paths it names (above), so
it can read a collection field without using the whole receiver. This does not
make `pkg/par` a kernel API: that package uses ordinary task functions and stored
callbacks with explicit task-free contexts (11.6).

A closure passed to a closure parameter of a kernel function, from any code,
must be one of these too: its body is checked as kernel code, and it cannot
change a variable it uses: kernel specialization requires read-only captures. From code that is not kernel
code, it is a function literal or the name of a kernel function. Any other
closure, such as a closure parameter of a function that is not a kernel
function, whose body is not known there, or a `shared fn` value, is an
error (`kernel-closure-unknown`).

A kernel function with closure parameters is compiled separately for each
combination of closures passed to it, as a generic function is for each
combination of type arguments, and each closure is called directly. Kernel
code therefore never makes an indirect call. This always terminates: a
`fn` value cannot be stored (a `fn` type is only the type of a parameter,
3.6), so every closure that reaches a kernel
function comes from a literal or a kernel function named in some caller, and
kernel code is not recursive. For recursion, a call in a function literal is
a call from the function the literal is written in, and passing a kernel
function by name to a closure parameter is a call of it from the passing
function. A literal is part of the function it is written in, so passing
one is not a call of its own.

A chain of specializations, each made by a kernel function passing a closure
to the next, is at most 16 deep, on every target: the call that would make
the 17th level is an error (`kernel-specialization-too-deep`). The depth is
counted along the chain, whatever the number of closures passed at each
level.

The number of specializations is bounded too, so that it grows with the
program and not with the product of its calls. A call written in a kernel
function, or in a literal in one, makes one specialization for each
distinct combination of closures it passes in the specializations of the
function it is written in. A call that would make more than 256 is an error
(`kernel-specialization-too-many`), on every target, reported at the call.
So in a chain where each kernel function passes two different literals to
the next, each wrapping its own closure parameter, a call in the 9th
function makes 256 specializations and one in the 10th makes 512. A call
from code that is not kernel code makes one specialization, and is never
this error.

The same rule makes decorators (see
[4.8](04-declarations.md#48-decorators)) usable on kernel functions:

```c
kernel fn guard[T: Plain](i: usize, n: usize, zero: T, body: fn() T) T {
    return if (i < n) body() else zero;
}

@guard(i, n, 0.0)
kernel fn blur_at(img: []f32, n: usize, i: usize) f32 {
    ...
}
```

## 12.3 Target capabilities

CPU kernels use the ordinary numeric and SIMD types of chapter 3. Device target
capability checking is future work, not a current device-launch contract.

## 12.4 Devices

There is no device-dispatch statement or standard device API specified in this
language revision. The former loop device clause was removed with the old
parallel-for loop syntax (CPU data parallelism uses the disjoint-chunk
`parallel` statement or `pkg/par`; see [11.6](11-concurrency.md#116-data-parallel-algorithms-and-parallel)).
A future API must specify immutable inputs, private owned outputs, lifetimes,
cancellation and result publication before exposing device work. It must not
restore writable controller-output loans or a hidden command mailbox.

## 12.5 Workgroup memory and collective operations

Inside a `kernel fn`, three language-level constructs express workgroup-shared
storage, barriers, and subgroup/workgroup collectives across device targets
(with single-lane CPU fallbacks):

```c
// Launch precondition: one 128-invocation workgroup per grid row
// (grid = (128, num_groups), workgroup = (128, 1)) so `local_i` is
// the workgroup-local lane 0..127 and `group_i` is the workgroup index.
kernel fn reduce_tile(src: []f32, out_v: []mut f32, grid: (usize, usize)) {
    let (local_i, group_i) = grid;
    @workgroup var tile: [128]f32;
    tile[local_i] = src[group_i * 128 + local_i] * 2.0;
    workgroup.barrier();
    let mirrored = tile[127 - local_i];
    let total = workgroup.sum(mirrored);
    if (local_i == 0) { out_v[group_i] = total; }
}
```

- **`@workgroup var name: T;`** declares a local variable in workgroup-shared
  memory shared by all invocations of the current workgroup. It is allowed only
  inside a `kernel fn`, requires an explicit `Plain` type, binds one name, and
  omits an initializer.
  - **Initialization and visibility:** On GPU targets (`threadgroup` in MSL,
    shared state space in PTX), contents are indeterminate on entry until
    written by an invocation. A write to `@workgroup` storage becomes visible to
    other invocations in the same workgroup only after a `workgroup.barrier()`
    executed by all active invocations of the workgroup. Unsynchronized
    concurrent accesses to the same `@workgroup` element where at least one is a
    write are a data race with undefined behavior.
- **`workgroup.*`** provides workgroup-wide synchronization and reductions:
  - `workgroup.barrier()` (`void`): workgroup memory and execution fence.
  - `workgroup.sum(x)`, `workgroup.max(x)`, `workgroup.min(x)` (`f32`, `u32`, `i32`).
  - **Uniformity requirement:** `workgroup.barrier()`, `workgroup.{sum,max,min}`,
    and calls to any `kernel fn` that directly or transitively executes one must
    occur in uniform workgroup control flow (not inside a branch or loop whose
    condition depends on per-invocation coordinates or lane-varying values).
    Violating this rule is rejected with `non-uniform-workgroup-op`.
- **`subgroup.*`** provides subgroup (warp / SIMD-group) collectives over the
  currently active invocations of the subgroup:
  - `subgroup.sum(x)` (`f32`, `u32`, `i32`, `f32x4`), `subgroup.max(x)`, `subgroup.min(x)` (`f32`, `u32`, `i32`).
  - `subgroup.broadcast(x, lane: u32)` (`f32`, `u32`, `i32`): reads `x` from
    subgroup lane `lane`. If `lane` is inactive or out of range for the target
    subgroup width, it reads from the lowest-numbered active lane instead.
  - `subgroup.count(cond: bool) u32` and `subgroup.prefix_count(cond: bool) u32`.
  - `subgroup.barrier()` (`void`): subgroup-local execution and `@workgroup`
    memory visibility fence (`bar.warp.sync` on PTX, `simdgroup_barrier` on
    Metal, no-op on single-lane CPU). Must execute in subgroup-uniform control
    flow; violating this rule is rejected with `non-uniform-workgroup-op`.
- **Single-lane CPU semantics:** When a `kernel fn` is called directly on the
  CPU, `@workgroup var` is a zero-initialized local variable,
  `workgroup.barrier()` is a no-op, reductions and `broadcast` return their
  input value, `count(c)` returns `1` if `c` else `0`, and `prefix_count(c)`
  returns `0`. Because single-lane CPU execution zero-initializes the local and
  runs only one invocation, it cannot detect a missing peer write or a
  multi-lane participation error; device tests are required to validate those.
- **Execution geometry**: kernels can query their position and group dimensions
  directly without target-specific packages:
  - `workgroup.id_x()`, `workgroup.id_y()`, `workgroup.id_z()` (`usize`,
    workgroup-uniform): the workgroup's 3D index in the dispatch grid (`0` on
    single-lane CPU).
  - `workgroup.size_x()`, `workgroup.size_y()`, `workgroup.size_z()` (`usize`,
    workgroup-uniform): the workgroup's 3D extent (`1` on single-lane CPU).
  - `workgroup.local_id_x()`, `workgroup.local_id_y()`, `workgroup.local_id_z()`
    (`usize`, lane-varying): the invocation's 3D index within its workgroup (`0`
    on single-lane CPU).
  - `workgroup.local_index()` (`usize`, lane-varying): the invocation's linear
    index within its workgroup (`0` on single-lane CPU).
  - `subgroup.lane()` (lane-varying `u32`), `subgroup.index()` (subgroup-uniform `u32`), and
    `subgroup.size()` (`u32`, workgroup-uniform): the invocation's lane index
    within its subgroup, subgroup index within the workgroup, and subgroup width
    (`0`, `0`, and `1` on single-lane CPU).
  - `workgroup.subgroup_count()` (`u32`, workgroup-uniform) gives the number
    of subgroups containing invocations of this physical workgroup (one on CPU).
    Subgroup indices range from zero to one less than this count. Each invocation
    has a distinct (subgroup index, lane) pair. The mapping to local coordinates
    and the packing of subgroups are target-dependent.
  - Kernels that use explicit execution geometry keep every invocation in the
    launched physical workgroup active (no implicit early-return guard) so edge
    invocations continue participating in cooperative loads, barriers, and
    reductions while predicating their own boundary memory accesses.
- **Workgroup size bounds (`@workgroup_size`)**: a `kernel fn` declaration may
  carry `@workgroup_size(max_threads)` or `@workgroup_size(max_threads, min_blocks)`
  where `max_threads` is a constant integer in `1..1024` and the optional
  `min_blocks` is a constant integer in `1..32`. Placing `@workgroup_size` on a
  non-kernel `fn` is rejected with `misplaced-attribute`; out-of-range or
  non-constant arguments are rejected with `invalid-attribute-argument`.
  - On GPU targets, `max_threads` bounds the maximum number of invocations in a
    launched workgroup (lowering to `.maxntid` on PTX and
    `[[max_total_threads_per_threadgroup]]` on Metal), and `min_blocks` requests
    a minimum concurrent workgroup occupancy per compute unit (`.minnctapersm`
    on PTX) for register allocation. Backends may also use `max_threads` to
    prove static upper bounds on `workgroup.local_index()`, `subgroup.index()`,
    and `workgroup.subgroup_count()`.
  - On CPU targets, `@workgroup_size` has no effect on execution.
- **Explicit device compilation (`@device`)**: a non-generic `kernel fn`
  declaration may carry `@device` or `@device(metal, ptx, ...)` (listing one or
  more of `metal`, `ptx`, `d3d12`, `ane`, `gles`, `vulkan`) to explicitly opt into device code
  generation without duplicating the kernel name in `bhop.manifest`.
  - Bare `@device` selects the target OS's default GPU backend (`metal` on
    macOS, `ptx` on Linux, `d3d12` on Windows). A backend list compiles the
    kernel when any listed backend matches the target OS's default or an
    explicit `--kernel-target` flag; unlisted backends are not emitted.
  - A `kernel fn` without `@device` (and without a manifest `kernel` entry)
    compiles for CPU only.
  - Placing `@device` on an `extern kernel fn`, a non-kernel `fn`, a `kernel? fn`, or a generic
    `kernel fn` is rejected with `misplaced-attribute`; unknown target names
    are rejected with `invalid-attribute-argument`.
- **Typed kernel dispatch (`dispatch`)**: the predeclared builtin
  `dispatch(mut encoder, kernel_fn, groups, workgroup, args...)` statically
  checks and lowers a device kernel launch without magic package names:
  - `encoder` must be a mutable struct implementing
    `encode_dispatch(mut self, name: str, bufs: []B, args: []u8, groups: [3]u32, workgroup: [3]u32)`.
  - `kernel_fn` must be a non-generic `kernel fn` returning `void`.
  - `groups` and `workgroup` must have type `[3]u32`.
  - Each `[]T` / `[]mut T` parameter of `kernel_fn` accepts a raw binding `B`
    or a typed buffer struct implementing `bind(self) B` whose type argument
    matches `T`. Mutable slice parameters (`[]mut T`) require `mut` at the call
    site and obey BunnyHopper's argument overlap rules.
  - Scalar parameters are type-checked in declaration order and automatically
    packed into a naturally aligned `[]u8` argument block matching the device
    kernel ABI before calling `encoder.encode_dispatch(...)`.
- **Loop unrolling (`@unroll`)**: a `for` or `while` statement inside a
  `kernel fn` may carry `@unroll` or `@unroll(N)` where `N` is an integer
  literal in `1..64`:
  - `@unroll` requests full unrolling of a constant-trip loop when the backend
    can statically determine its trip count.
  - `@unroll(N)` with `N >= 2` requests unrolling by factor `N` (full unrolling
    when the static trip count is at most `N`, or partial unrolling by `N` when
    the trip count is divisible by `N`).
  - `@unroll(1)` disables automatic unrolling for that loop.
  - Using `@unroll` outside a `kernel fn` is rejected with
    `kernel-only-operation`; an out-of-range factor is rejected with
    `invalid-attribute-argument`. On CPU targets, `@unroll` has no effect on
    execution semantics.

- **Cooperative matrix tiles (`tile[T, M, N]`)**: a subgroup-owned,
  register-resident distributed matrix tile type for portable hardware matrix
  multiplication (`simdgroup_matrix` on Metal, Tensor Core `mma.sync.aligned`
  on PTX, `wmma`/`mfma` on AMD, `dpas` on Intel, and row-major scalar loops on
  CPU) without exposing target lane or fragment layouts.
  - `T` must be `f16`, `f32`, `i8`, or `i32`, and `M`, `N` must each be `8`,
    `16`, or `32`.
  - **Participation and operand agreement:** Every cooperative tile operation
    (`zero`, `fill`, `load`, `load_t`, `load_or`, `load_t_or`, `load_packed`,
    `load_t_packed`, `store`, `store_bounds`,
    `subgroup.mma`, and all tile row/column/element methods) must execute in
    subgroup-uniform control flow with all lanes of the subgroup participating,
    and every operand (fill/pad/scale values, base slices, offsets, strides,
    bounds, row/column vectors, and tile inputs) must be subgroup-uniform so the
    operation defines one target-independent logical matrix value across the
    subgroup. Violating either rule is rejected with
    `non-uniform-workgroup-op`.
  - **Construction and memory transfer** (slices may refer to device/global
    buffers or `@workgroup` shared storage):
    - `tile[T, M, N].zero()` and `tile[T, M, N].fill(val: T)`.
    - `tile[T, M, N].load(src: []T, offset: usize, stride: usize)`: loads an
      `M × N` row-major tile from `src` starting at `offset` with row stride
      `stride`.
    - `tile[T, M, N].load_t(src: []T, offset: usize, stride: usize)`: transposed
      load of an `M × N` tile from an `N × M` row-major source at `offset` with
      row stride `stride` (element `(r, c)` reads source `(c, r)`).
    - `tile[T, M, N].load_or(src: []T, offset: usize, stride: usize, rows: usize, cols: usize, pad: T)`:
      bounds-checked load that fills out-of-bounds entries (`r >= rows` or
      `c >= cols`) with `pad`.
    - `tile[T, M, N].load_t_or(src: []T, offset: usize, stride: usize, rows: usize, cols: usize, pad: T)`:
      transposed bounds-checked load from a source submatrix of `rows × cols`
      elements at `offset` with row stride `stride` (element `(r, c)` of the
      tile reads source `(c, r)` when `c < rows` and `r < cols`, else `pad`).
    - `tile[i8, M, N].load_packed(src: []u32, offset: usize, stride: usize)` and
      `tile[i8, M, N].load_t_packed(src: []u32, offset: usize, stride: usize)`:
      row-major and transposed loads of an `i8` tile from packed little-endian
      `i8x4` words (`u32`, four signed bytes per word, matching `math.dot_i8x4`
      and `math.pack_s8x4`). `offset` and `stride` are measured in `u32` words
      (`M × (N / 4)` words for `load_packed`, `N × (M / 4)` words for
      `load_t_packed`).
    - `t.store(mut dst: []mut T, offset: usize, stride: usize)` and
      `t.store_bounds(mut dst: []mut T, offset: usize, stride: usize, rows: usize, cols: usize)`.
  - **Matrix multiply-accumulate**:
    - `subgroup.mma(a: tile[Ta, M, K], b: tile[Tb, K, N], acc: tile[Tc, M, N]) -> tile[Tc, M, N]`
      computes `acc + a * b` for `f16 × f16 → f32`, `f32 × f32 → f32`, or
      `i8 × i8 → i32`. Shapes are checked statically.
  - **Logical row, column, and element operations**:
    - On `tile[f32, M, N]`:
      - `t.row_max() -> [M]f32` and `t.row_sum() -> [M]f32`.
      - `t.scale(s: f32) -> tile[f32, M, N]`,
        `t.add(other: tile[f32, M, N]) -> tile[f32, M, N]`,
        `t.sub_rows(v: [M]f32) -> tile[f32, M, N]`,
        `t.mul_rows(v: [M]f32) -> tile[f32, M, N]`,
        `t.mul_cols(v: [N]f32) -> tile[f32, M, N]`,
        `t.mul_rows_slice(src: []f32, offset: usize) -> tile[f32, M, N]`,
        `t.mul_cols_slice(src: []f32, offset: usize) -> tile[f32, M, N]`,
        `t.exp() -> tile[f32, M, N]`.
      - `t.mask_causal(q_row0: usize, k_col0: usize, valid_cols: usize, fill: f32) -> tile[f32, M, N]`:
        replaces element `(r, c)` with `fill` when `k_col0 + c > q_row0 + r` or
        `c >= valid_cols`.
      - `t.cast_f16() -> tile[f16, M, N]`.
    - On `tile[i32, M, N]`:
      - `t.cast_f32() -> tile[f32, M, N]`.

Using `@workgroup var`, `workgroup.*`, `subgroup.*`, or `tile[T, M, N]` operations
outside a `kernel fn` is rejected with `kernel-only-operation`.

### External kernel helpers

```c
extern kernel fn mix32(x: u32, mask: u32) u32;

kernel fn transform(dst: []mut u32, x: u32, i: usize) {
    dst[i] = mix32(x, 3);
}
```

An `extern kernel fn` is a helper, not a launch entry. A direct call from a
`kernel fn`, `kernel? fn` or kernel closure literal does not require `unsafe`.
The declaration has no body and does not permit indirect C calls in kernels.
PTX, Metal and Vulkan resolve providers only for reachable calls after folding
`target.ptx_sm()` and `target.metal_version()` guards for each target. Both
branches must still type-check. Runtime conditions require both providers.
The signature is fixed (no variadics, `mut` or `move` parameter modes):

- Values may be `i8`, `u8`, `i16`, `u16`, `i32`, `u32`, `i64`, `u64`,
  `usize`, `f16`, `bf16`, `f32`, `f64` or vectors of these scalar types.
  The result may also be void. Device support depends on the target.
- `[]T` and `[]mut T` borrow scalar or vector buffers for the duration of a call.
  Normal borrowing rules apply. A provider must not retain pointers, read
  outside the slice, write through a read-only borrow or race other lanes.
  Slices cannot be returned. Counts are in **elements**, not bytes or vector lanes.
- `@subgroup` helpers may also take or return cooperative tiles by value.
  The supported shapes are listed below. A tile represents a subgroup-wide
  matrix, not a per-thread array. Other signatures are `invalid-extern`.

```bhop
extern kernel fn unpack_q4(src: []u8, dst: []mut i32, index: usize, zero: i32);
@workgroup extern kernel fn gather(scratch: []f32, i: usize) f32;
@inline(always) @subgroup
extern kernel fn imma(a: tile[i8, 16, 32], b: tile[i8, 32, 16], acc: tile[i32, 16, 16]) tile[i32, 16, 16];
```

By default a provider executes independently per invocation. `@subgroup`
or `@workgroup` (one, without arguments) requires uniform participation at
that scope, including through kernel helpers. Divergent calls are
`non-uniform-workgroup-op`. Scalar inputs need not agree across lanes.
The declaration is a trust boundary: the provider guarantees equivalent
results, termination, the declared synchronization scope and no undeclared
memory effects. The compiler does not verify provider code.

**Device libraries.** A declaring module's `bhop.manifest` may map several
symbols to one provider file, relative to the manifest:

```text
kernel-lib ptx quant.ptx unpack_q4 dot_q4
kernel-lib ptx:sm_90 quant90.ptx unpack_q4 dot_q4
kernel-lib metal:3.1 quant.metal unpack_q4 dot_q4
kernel-lib vulkan quant.spvasm unpack_q4 dot_q4
```

For each emitted architecture the highest compatible floor wins. An exact
`sm_NNa` requires the same exact target and outranks its numeric floor.
Ties are errors. The file is included once per entry. With no matching
mapping, use the per-symbol files below in the declaring module directory.
Missing required providers are build errors.

**PTX.** `<name>.ptx` defines a same-named `.func` without a module header
or entry point. Flatten parameters in order: scalar bits in `.param .b32`
(or `.b64` for 64-bit values and `usize`), slices as generic address and
count (two `.b64`s, including shared-memory conversion), `vec[f16, 2]`
packed into one word, four-wide `f32`, `i32` or `u32` vectors as four words.
Matrix fragments use the same per-lane register order as `subgroup.mma`:

| Role | Element | Rows × columns | 32-bit words per lane |
|---|---|---|---|
| A | `f16` | 16×16 | 4 |
| A | `i8` | 16×16, 16×32 | 2, 4 |
| B | `f16` | 16×8, 16×16 | 2, 4 |
| B | `i8` | 16×8, 16×16, 32×8, 32×16 | 1, 2, 2, 4 |
| Accumulator | `f32`, `i32` | 16×8, 16×16 | 4, 8 |

Narrow fragments require SM 80 or newer. For a narrow 16×16 parameter,
use A if it is the first narrow tile argument, B otherwise. A narrow square
result uses A. Other shapes determine their own role. B and accumulator
words are ordered by successive eight-column panels. Conflicting roles for
one register fragment are unsupported; use separate loads for A and B.
Tile and four-word vector results use `.param .align 4 .b8` storage of
four bytes per word. Void has no result parameter. For `@inline(always)` use a separate `<name>.ptxi`
instead of a function library: the compiler inserts this scoped body at the
call, with flattened registers `ext_v0`, `ext_v1`, … and output `ext_ret`
or `ext_r0` through `ext_rN` for a tile or four-word vector (N is the
word count minus one). The body must fall through. See the
[FP16 and INT8 inference examples](../tests/driver/extern-mma/).

**Metal.** `<name>.metal` defines a matching MSL function. Slices expand to
a pointer in the actual `device` or `threadgroup` address space and a
`ulong` count. The only external Metal tile is `bhop_tile_f32_16x8`. For
`@inline(always)` supply a function-like macro named after the helper.

**Vulkan.** Provide exactly one `<name>.spvasm` or `<name>.spv` SPIR-V 1.3
library, using `OpCapability Linkage` and `LinkageAttributes "<name>" Export`.
Match signedness and the entry's memory model (`Logical GLSL450` normally,
`Logical Vulkan` for cooperative matrices). Storage slices expand to the
descriptor block pointer, `u32` base element and `u64` count. Shared slices
are not supported. See the [Q4 provider](../tests/driver/extern-packed/unpack_q4.spvasm).

Pass tiles **by value** as `OpTypeCooperativeMatrixKHR` with subgroup scope,
using the same shapes and A/B/accumulator roles as above, not flattened PTX
registers. Use `u32` constants for scope, dimensions and Use (0/1/2).
As with native Vulkan MMA, logical 16×16 INT8 operands use zero-padded
16×32 A and 32×16 B matrices. Providers returning these operands must
preserve the zero padding. The device must support the physical matrix
combination. Changing Use may require staging; see the single-subgroup
[FP16 conversion](../tests/driver/extern-mma/pack_query.spvasm) and the
[INT8 multiply](../tests/driver/extern-mma/imma.spvasm).

Build tools are `spirv-as` for text, `spirv-link`, and `spirv-val` for the
final Vulkan 1.1 shader. Matrix imports additionally use `spirv-opt` to
unify matrix type constants before symbol resolution. Slice calls and
`@inline(always)` use it for inlining; forced inlining rejects residual calls.

CPU execution uses a matching host C ABI symbol (13.4), for example from
`src host.c` in the package manifest. Calling the extern directly outside
kernel code still requires `unsafe`. No host definition is needed if no
host code references it. Inline assembly remains forbidden in kernels.

## 12.6 Numeric semantics on devices

A direct CPU kernel call follows the overflow mode in 12.2 and retains the
specified division, shift, conversion and bounds checks. Its single-lane
collectives and geometry follow 12.5. Launching one logical invocation on a GPU
can still use a physical subgroup wider than one.

Collective value and visibility rules describe successful execution. When a
device dispatch reports a checked failure, its logical outcome is failure.
A failed invocation must not strand its peers at a later barrier in an otherwise
terminating, uniformly participating workgroup. Device packages that stage
outputs for publication on success must withhold those outputs on failure.
This rule grants no rollback of writes to resident device allocations. Floating
point precision and the set of checked operations supported by a device target
remain part of its capability contract.

## 12.7 Kernel output: kprint

Kernel code cannot use `io.print`, which needs `str`, `dyn` and allocation.
It uses the predeclared function `kprint` instead:

```c
kernel fn step(p: Particle, i: usize) Particle {
    if (p.energy < 0) { kprint("particle {} at {}: energy {}\n", i, p.pos, p.energy); }
    ...
}
```

- The format string must be a string literal. It is, with the message of
  `panic` (12.2), the one use of a string literal allowed in kernel code,
  which otherwise excludes `str`: it is never a value at run time. Its placeholders are those of `fmt` strings,
  `{}` or `{:spec}` with a format specification (see
  [std 5.2](../docs/std.md#52-format-specifications)), and `{{` and `}}` print
  a single brace. The compiler checks that the placeholders match the number
  of arguments, and that each specification is valid and applies to its
  argument's type (`invalid-format-spec`): `kprint("{:08.3}\n", x)` for an
  `f32`.
- Each argument must be of a plain type that conforms to `Format`, such as
  a number, a vector, a matrix or a complex number
  (`kprint-argument-not-format`). An optional, an array and a tuple do not
  conform to `Format` (3.3, 8.5), so none is a `kprint` argument. A `str`
  is counted, not plain, so it is not a `kprint` argument, in a kernel or
  not; `io.print` prints one. Printing an argument of a declared type
  calls its `format`, an instantiation where the `kprint` is written (8.4).
  A `shared T` is counted, so it is not a `kprint` argument.
- Output goes to standard error.

`kprint` can be called from any code, not only kernels. It formats and writes
its output immediately to external standard error, with the same behavior when
a kernel is called directly or by a worker. There is no deferred parallel-loop
ring, dropped-message report or implicit output-collection task. Calls in one
task retain program order; output order between independent tasks is unspecified.
This diagnostic I/O is not a mutable application logger or progress-delivery API;
ordinary worker logging returns owned records to its controller (11.4).

## 12.8 Implementation notes

This section is informative.

Direct kernel calls execute on the host. Device packages prepare and dispatch
compiled kernels explicitly. The Metal and PTX packages accept physical
workgroup shapes for explicit-geometry kernels. D3D12 compiles scalar map and indexed f32 slice kernels
for the requested workgroup shape and optional exact wave width. The OpenGL ES package compiles
scalar maps and indexed kernels over slices of 32-bit elements for the requested workgroup shape.
The ANE backend compiles pure elementwise `f32`/`f16` kernel functions directly
from KIR, and `pkg/ane.Graph` composes tensor graphs that can splice those
compiled kernels. These package interfaces and their supported kernel subsets
are implementation contracts. See the [compute package](../pkg/compute/README.md)
for capability discovery and launch.
