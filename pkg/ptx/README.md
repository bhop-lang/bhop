# NVIDIA PTX kernels

The bootstrap compiler can embed PTX generated from a BunnyHopper `kernel fn` in a C-hosted or native-hosted executable. A CPU call to the function still executes its ordinary BunnyHopper body. Import `pkg/ptx` to dispatch the embedded version explicitly.

Select entry points in the kernel module's `bhop.manifest`:

```text
kernel ptx affine fill_grid
```

Alternatively, `bhopc build <path> --kernel-target=ptx -o <exe>` selects eligible kernels across modules. An explicit manifest entry reports a build error for an ineligible kernel. Compilation and table lookup work without a CUDA SDK or GPU. On Linux, execution loads `libcuda.so.1` and uses CUDA device ordinal zero. The emitter uses PTX 7.0. Entries target SM 7.5 by default. An entry that uses signed-byte 16×8×16 matrix multiplication targets SM 8.0. Use `CUDA_VISIBLE_DEVICES` to choose a device.

## Dispatch

An entry returns void, takes at least one slice, and ends with a grid index. The index can be a `u32`, a `usize`, or a two- or three-element tuple of those types. Each grid point invokes the body once. Specify extents in x, y, z order with 1 for unused dimensions. A partial final block executes only the requested lanes.

- `ptx.has_kernel(name)` queries the embedded table. `ptx.available()` checks the driver and device.
- `ptx.Buffer.bytes` owns the host bytes of one slice. Supply buffers in slice declaration order. The slice length is the number of whole elements in the buffer. Allocate output storage before dispatch.
- Supply scalar parameters separately in declaration order, using little-endian host layout, natural alignment and final padding to the largest scalar alignment. Supply an empty byte slice for a kernel with no scalar parameters.
- `ptx.dispatch(name, mut buffers, params, threads)` launches a one-dimensional grid. `ptx.dispatch_grid(name, mut buffers, params, grid)` accepts all three extents. Both calls upload buffers, execute synchronously and publish host outputs after successful completion. An out-of-range slice access reports `PtxError.IndexOutOfBounds`.
- The convenience dispatch functions open a fresh context. For repeated launches, open a `ptx.Session` once. It caches the loaded kernels and reuses device allocations. Use `session.upload_static[T](data)` once for persistent weights or lookup tables. Bind the allocation or a checked byte slice in subsequent launches on that session. Its synchronous `launch` also accepts typed host input and write-only output transfers. The caller must keep these slices live until the call returns and ensure the kernel fully initializes every output.

The initial kernel subset includes 32- and 64-bit integer and floating-point scalars, slice indexing and length, arithmetic, comparisons, branches, loops, bitcasts, widening integer conversions, conversion to floating point, and scalar kernel helpers, byte-slice loads and stores, and shifts by in-range constants. Operations requiring unsupported checks, including integer division, are rejected. `ptx.warp_sum_f32` broadcasts a floating-point sum across the live lanes of an x-axis warp. All live lanes must reach the operation in the same control-flow order. The partial final warp includes only dispatched lanes. `warp_max_f32` and `warp_min_u32` use the same participation rules. `warp_quad_max_f32` and `warp_quad_sum_f32` reduce across each 4-lane `(lane & 3)` quad matching `m16n8k8` matrix rows; all 32 lanes of the warp must participate. `ptx.block_sum_f32` broadcasts an f32 sum across the x-axis block. Every dispatched lane in that block must participate in the same control-flow order. Blocks contain up to `ptx.BLOCK_WIDTH` adjacent x indices (128); the last block sums only its dispatched lanes. The implementation uses warp shuffles, block-local shared storage, and barriers. A direct CPU call returns its input. `warp_sum_f32x4` sums each of four floating-point components in the same lane order as the scalar reduction. The four sums share one participation mask.

`ptx.block_gather_i32x4(value, source)` exchanges four 32-bit words per thread. Each thread supplies its own source index within the x-axis block. Multiple threads may read from the same source. If the index is outside the dispatched portion of the block, the calling thread receives its own value. All dispatched threads in the block must reach each call in the same order. Successive calls may reuse the shared storage as soon as the preceding exchange completes. A direct CPU call returns its input.


For stable warp compaction, `warp_prefix_count(predicate)` gives each selected lane its zero-based position among selected lanes and `warp_count_true(predicate)` gives the total. Both operate on the live x-axis lanes, including a partial final warp. `warp_sum_u32` broadcasts the unsigned sum modulo 2³². All live lanes must reach these collectives in the same order.

A buffer can contain fixed-size arrays or naturally aligned structures of supported scalar types. Array subscripts are bounds checked at each dimension. PTX kernels can load signed bytes and widen binary16 or bfloat16 values to f32 directly.

`ptx.warp_mma_f16(a0, a1, a2, a3, b0, b1, c)` computes a 16-by-8 tile of A × B + C with an inner dimension of eight. Each of the 32 lanes supplies four row-major A elements, two column-major B elements, and four f32 accumulators. The instruction rounds A and B to binary16 and returns four f32 accumulators per lane. Launch a multiple of 32 x-axis lanes and have every lane in a warp reach the same call. Pad missing matrix elements at the tile edges. A direct CPU call models lane zero with the other lanes' inputs zero. [NVIDIA PTX fragment layout](https://docs.nvidia.com/cuda/parallel-thread-execution/#matrix-fragments-for-mma-m16n8k8)

When multiplicands already reside in binary16 storage, `ptx.warp_mma_f16x2(a01, a23, b01, c)` accepts three `f16x2` vectors in the same lane order. Each vector occupies one 32-bit register. A slice of these vectors can therefore feed an MMA operand with one aligned load per lane. `ptx.warp_mma_f16x2_k16(a01, a23, a45, a67, b01, b23, c)` extends this to `m16n8k16` on SM 8.0+. `ptx.decode_e4m3x2(packed)` decodes two E4M3FN FP8 bytes into an `f16x2` pair via hardware `cvt.rn.f16x2.e4m3x2` on SM 8.9+. `ptx.smem_store_f16x2`, `ptx.smem_load_f16x2`, and `ptx.block_barrier` provide a block-local 8 KiB shared-memory tile (2,048 `f16x2` slots) for cooperative tiling.

`ptx.block_mma_f16x2(a01, a23, b0, b1, b2, b3, c)` multiplies a 16-by-32 tile by a 32-by-32 tile. Each warp contributes an eight-column slice of A and owns eight output columns. Its four B fragments cover the inner dimension in order. All 128 lanes must reach the operation, including lanes padding the edges of a matrix. The compiler stages A in 1 KiB of block-local storage and uses four warp matrix instructions per warp. A direct CPU call models lane zero with the other inputs zero.

`ptx.warp_mma_i8(a0, a1, b, c)` computes a 16-by-8 output tile with an inner dimension of sixteen. Each packed u32 carries four signed bytes in increasing K order, least significant byte first. Lane L supplies A rows L/4 and L/4+8 and B column L/4, starting at K = 4×(L%4). Its four i32 accumulators cover those two rows and columns 2×(L%4) and 2×(L%4)+1 in row-major order. Accumulation wraps on overflow. All 32 lanes must participate. `ptx.warp_mma_i8_k32(a0, a1, a2, a3, b0, b1, c)` extends the same operation to 32 K elements. The second A pair and second B word hold the upper 16 K elements. [NVIDIA PTX fragment layout](https://docs.nvidia.com/cuda/parallel-thread-execution/#matrix-fragments-for-mma-m16n8k32)

`ptx.pack_s8x4(a, b, c, d)` rounds four f32 values to signed bytes with ties away from zero, clamps them to the signed byte range and packs them into a u32, least significant byte first. NaN maps to zero. `ptx.dot_i8x4(a, b)` returns the i32 dot product of two such packed words.

Within a PTX entry, a supported `@inline kernel fn` expands at the call site. Helpers can take scalar and slice arguments, pass and return four-register matrix fragments (`i32x4` or `f32x4`), return void, nest calls and return early. A direct helper call runs within the caller's launch. Separate commands in a `Batch` remain separate launches with ordered device execution.

The [dispatch test](../../tests/packages/ptx/dispatch/main.bhop) shows buffer packing, 1D/2D/3D launches, and error handling. To require a real device when running it:

```sh
make -j4 CC=clang
CC=clang bootstrap/build/bhopc build tests/packages/ptx/dispatch -o /tmp/ptx-dispatch
/tmp/ptx-dispatch --require-device
```

## Dependent launches

`Session.submit` takes a list of prepared launches. Host inputs are uploaded before the first launch, kernels execute in order in the same CUDA stream, and host outputs are published after the entire submission succeeds. Use `ptx.workspace(id, byte_count)` for a device-only intermediate. Use `ptx.workspace_input[T](id, slice)` to initialize one from the host. IDs are local to the submission and start at zero. The session reuses the underlying allocations for subsequent submissions. A workspace read must be preceded by initialization of the bytes it reads. Host storage referenced by a prepared launch must stay valid through submission.

## FFT and Inkling-2

On Linux, `fft.PlanF32.transform_split_ptx` and `fft.PlanF64.transform_split_ptx` accept a `ptx.Session`, mutable real and imaginary slices, and an inverse flag. The inverse includes normalization by the transform length. Each Stockham stage runs on the GPU and transfers its results to host scratch storage.

`inkling2.Model.open_ptx` loads an Inkling-2 GGUF and uses PTX for the F32, BF16, Q8_0 and NVFP4 matrix-vector products, including selected MoE experts and the vocabulary projection. Opening the PTX model uploads the GGUF and lookup tables to device memory. If the upload fails, the open call returns the CUDA error. The resident chat path uses `Model.resident_ptx_state` and `Model.predict_ptx`. Weights, activations, convolution history and the KV cache stay on the GPU through prefill and decode. The host tokenizes text, encodes one ordered GPU submission per microbatch and receives the greedy token ID. `Model.logits_ptx` requests vocabulary logits explicitly. A state owns its device memory and tracks its append position. The resident path currently supports Q8_0 embeddings, an F32 router, F32 controllers, and Q8_0 or NVFP4 experts. Model or allocation errors propagate to the caller. The chat example uses batches of up to 512 prompt tokens. With a resident F32 router and Q8_0 or NVFP4 expert projections, the router projection, top-k selection, gate/up projection, SITU activation, down projection and weighted mixing execute in a single submission. The expert block consumes and produces device activations inside that submission. Both prefill and decode preserve the original top-k accumulation order. Convolution and attention update the recurrent caches in prompt order. The example reserves room for up to 64 greedy reply tokens within the model's declared context limit.

The chat example selects `Model.open_ptx_with_precision(path, .Q8Projections)`. This quantizes inputs to resident Q8_0 projections and NVFP4 experts in groups of 32 using one f32 scale per group. Wide routed batches use signed integer matrix instructions on SM 8.0 and newer GPUs. Small batches and SM 7.5 devices use packed integer dot products. `Model.open_ptx_with_precision(path, .Q8)` limits activation quantization to NVFP4 experts. `Model.open_ptx(path)` retains full activation precision.

For lower-precision prefill attention, pass `inkling2.PtxOptions{activation_precision = .Q8Projections, f16_prefill_attention = true}` to `Model.open_ptx_with_options`. On SM 8.0 and newer GPUs, batches of at least 16 queries with head widths divisible by eight use FP16 tensor-core operands and FP32 accumulation for both attention matrix products. Softmax, the relative bias and KV storage remain FP32. Rounding can change the generated tokens. Query tiles reuse the expert output workspace, with room for at least 16 query rows. In sliding-window layers each tile visits the union of the keys visible to its queries. Single-query decode uses FP32 attention.

Set `mixed_kv_cache = true` in `PtxOptions` to keep each layer’s newest 1,024 key and value rows in FP16. As rows age out, global attention reads them as signed E4M3FN FP8. Layers with a sliding window of at most 1,024 discard expired rows. Each query in a prefill batch uses its own age boundary. This option requires SM 8.0 or newer and a head width divisible by eight. Batched attention uses FP16 tensor-core operands and FP32 accumulation. Single-token decode accumulates weighted values in parallel across key ranges, using the same FP16 probabilities and FP32 accumulation.

From the worktree root on Linux:

```sh
make -j4
mkdir -p build
CC=clang bootstrap/build/bhopc build --opt=2 samples/inkling2_ptx.bhop -o build/inkling2_ptx
build/inkling2_ptx ~/src/llama.cpp/Inkling-2-Mini-UD-Q4_K_XL.gguf 'What is 2 + 2?'
```

To run the hardware checks:

```sh
CC=clang bootstrap/build/bhopc build --opt=2 tests/packages/fft/ptx_transform.bhop -o /tmp/ptx-fft
/tmp/ptx-fft --require-device
CC=clang bootstrap/build/bhopc build --opt=2 tests/packages/inkling2/ptx_q8_experts.bhop -o /tmp/ptx-q8-experts
/tmp/ptx-q8-experts
CC=clang bootstrap/build/bhopc build --opt=2 tests/packages/inkling2/ptx_logits.bhop -o /tmp/ptx-logits
/tmp/ptx-logits ~/src/llama.cpp/Inkling-2-Mini-UD-Q4_K_XL.gguf
```

## Design proposal for structured device phases

BunnyHopper's disjoint-chunk `parallel` statement already describes the dependency between two stages. Every chunk of the first statement finishes before the second statement can read its output. The FFT uses this property between passes. Within a statement, each worker owns its output chunks and can read shared inputs. The language currently assigns these statements to a CPU pool. Kernel calls run in their calling task, and the PTX entry ABI starts one independent invocation per logical grid point. See [parallel statements](../../spec/11-concurrency.md#disjoint-chunk-parallel-statement) and [kernel functions](../../spec/12-kernels.md).

For device execution, designate a sequence of such statements explicitly for compilation as one device operation. Keep the existing chunk ownership and overlap checks. Initially admit only a straight-line sequence with device-compatible captures and kernel-compatible phase bodies. The controller supplies validated shapes and owns publication of results. An unsupported body should get a source diagnostic during explicit device compilation. Ordinary CPU statements retain their specified scheduling and failure behavior.

At each statement boundary, completed writes to device buffers must be visible to all readers in the next statement. That gives three possible implementations:

| Dependency between stages | Valid implementation |
|---|---|
| A consumer reads only values produced by the same logical invocation | Call both helpers from one invocation and keep private intermediates in registers where possible. |
| Each consumer needs values produced within one physical block | Keep the producer and consumer in that block, then synchronize participating threads at a uniform boundary with the required memory ordering. |
| A consumer may read any producer's output | Enqueue ordered kernels in one stream. A fused implementation can instead use a cooperatively launched resident grid and a grid-wide synchronization point. |

The compiler should default to the last row when it cannot prove a narrower dependency. In a cooperative implementation the runtime must query support and occupancy for the compiled entry and block size, cap the physical grid accordingly, and distribute logical chunks across those blocks in strides. Eligibility and profitability are separate decisions. The ordered implementation works when a cooperative launch is unavailable or fusion costs too much parallelism. See [CUDA grid synchronization](https://docs.nvidia.com/cuda/cuda-programming-guide/05-appendices/device-callable-apis.html).

The compiler must generate the synchronization outside the user body. A lane with no work in a partial block still participates. The current PTX entry returns immediately for excess lanes and after a bounds error. A fused entry needs a common epilogue for every physical participant. On a bounds error, record failure, reconverge, make failure visible to the entire grid, and uniformly skip dependent phases. Keep intermediate buffers private and publish host outputs only on success. A fence alone cannot establish completion of other blocks.

The dispatch fixture compares two CPU `parallel` statements with two explicitly submitted GPU phases. The consumer reads the producer's output in reverse order across blocks, including a partial final block. A second case checks failed output publication. These exercise the ordered implementation. Before enabling automatic fusion, run the same cases against the fused entry, including zero chunks, unequal phase sizes, several waves of logical work per physical block and an error in the first phase. Compare actual GPU execution time and memory traffic for both FFT and Inkling at prefill and decode shapes.
