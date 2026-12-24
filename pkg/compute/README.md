# Hardware-configured compute

`pkg/compute` defines a physical workgroup shape and an optional exact subgroup
width. Zero leaves width selection to the kernel compiler. A device capability
range can rule out a request. Only the prepared pipeline or a backend with a
fixed warp width can establish that a specific kernel satisfies it.

A specialization can also require an exact number of full subgroups. The
request includes a width and succeeds only when the backend guarantees the
packing. CUDA guarantees dense warps. The current Metal and D3D12 adapters
conservatively reject this request. D3D12 synthesizes subgroup numbering at
uniform shader entry with shared memory when the kernel uses those queries.
The reported `subgroup_numbering` exposes that cost to variant selection.

- D3D12: open a hardware adapter by index. Query its shader model, wave support
  and width range, native 16-bit operations, and 64-bit integer operations.
  Prepare an embedded scalar map with a physical workgroup and an absolute path
  to the host-architecture Windows SDK's `dxcompiler.dll`. Preparation compiles
  the group's three extents into HLSL and creates the pipeline on that device.
  An exact width uses the Shader Model 6.6 WaveSize attribute. A rejected
  configuration returns an error to the caller.
- Metal: query the compiled pipeline's execution width, maximum threads, and
  device axis and shared-memory limits. Pass that pipeline and a matching
  configuration to `CommandBatch.dispatch_configured`.
- CUDA PTX: `Session.capabilities()` queries CUDA driver attributes.
  `Session.kernel_capabilities(name)` returns the loaded function's thread limit
  including any compiler scratch-space constraint.
  `Session.launch_groups` accepts physical group counts and shape for a kernel
  using explicit geometry. It checks the device, loaded CUDA function and
  compiler scratch-space limits. Legacy thread-count dispatch keeps its
  original 128-wide x blocking.
- OpenGL ES 3.1: `gles.Device.open` needs no window, and `Device.from_current_context`
  uses the context a program draws with. The workgroup shape is compiled into
  the kernel by `Device.prepare`. There are no subgroup operations. See the
  [OpenGL ES kernel guide](../gles/README.md).
- ANE compiles tensor graphs. Its operations have tensor shapes and element
  types, and its API has no GPU workgroup geometry.

## D3D12 scalar maps

Use a manifest directive such as `kernel d3d12 affine` for a named kernel.
The current compiler accepts straight-line scalar maps from u32 to u32 and
f32 to f32. It supports add, subtract, multiply, integer bitwise operations,
geometry queries, and wave and workgroup sum/min/max within that subset. Explicit manifest
requests for unsupported operations fail during the build.

Upload an array with `Device.upload_u32` or `Device.upload_f32`, prepare the
matching map, and dispatch onto the resident buffer. Read back explicitly.
One invocation owns one element in workgroup-major order, with x varying
fastest within both the group grid and the local group. The buffer must have
exactly as many elements as the physical launch. The application owns padding,
shape selection and fallback decisions. Dispatch is synchronous and reuses the
prepared pipeline and the buffer's command allocator.

The hardware integration test is `tests/packages/gpu/d3d12-map`. Set
`BHOP_DXCOMPILER` to an absolute DLL path and run
`bhopc run tests/packages/gpu/d3d12-map` on a Shader Model 6.6+ hardware
adapter with wave support. The test requests a width and reads the actual
lane geometry back from the GPU.

## D3D12 indexed f32 kernels

An indexed kernel accepts up to eight f32 slice bindings, followed by up to
twelve scalar `f32` or `usize` parameters and a final logical invocation index. This
ABI supports independent per-invocation branches, indexed arithmetic, and
f32 math including square root, trigonometry, and exponential. Checked
float-to-i32 and i32-to-usize conversions report `InvalidConversion`. It requires the adapter's
`shader_int64` capability. The application chooses the physical workgroup
shape and the logical invocation count. Partial final groups skip padding.
Each stage binds distinct resident buffers in parameter order. The caller
must ensure that simultaneous invocations can safely access those buffers.
A batch runs synchronously, with a UAV barrier between stages. A failed
slice bounds check returns `IndexOutOfBounds` after submission.

On Windows, `fft.prepare_d3d12_f32` prepares the Stockham butterfly once.
Pass it to `PlanF32.transform_split_d3d12` for split-complex forward and
normalized inverse transforms. Stages alternate between resident buffer
pairs. Run `bhopc run tests/packages/fft/d3d12_transform.bhop` with
`BHOP_DXCOMPILER` set to compare the hardware result with the CPU FFT.
