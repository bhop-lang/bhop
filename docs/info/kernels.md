# Kernels, views, and SIMD

Kernels mark compute-focused functions that can run in data-parallel loops or
be lowered to GPU/accelerator targets.

## Key rules

- `kernel fn` uses wrapping integer arithmetic (`+`, `-`, `*` wrap instead of
  trapping on overflow) and restricts allocations and side effects.
- `kernel? fn` is polymorphic over caller mode: it traps when called from
  normal code and wraps when called from a `kernel fn`.
- `extern kernel fn` declares a separately implemented scalar helper called
  directly by kernel code. Inline `asm` is still forbidden. Supply the host
  C ABI symbol for CPU calls and a matching `.ptx`, `.metal`, `.spvasm` or
  `.spv` file for the selected device (spec 12.5).
- Multi-dimensional parameter-only views: `[rank 2]T`, `[rank 2]mut T` (up to
  rank 8) pass strided/shaped views into functions without allocation. Like
  `[]T`, they are parameter-only types and cannot be stored in locals or fields.
- Standard GPU/tensor packages: see `bhopc info pkg/metal`, `bhopc info pkg/ptx`,
  `bhopc info pkg/d3d12`, `bhopc info pkg/gles`, `bhopc info pkg/linalg`, `bhopc info pkg/tensor`.
- Full specification: [spec/12-kernels.md](../../spec/12-kernels.md).
