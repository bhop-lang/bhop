# Multithreaded NEON Gram matrix

The two programs treat 129 channels of 515 signed samples as a matrix X.
Each computes the complete Gram matrix G = X Xᵀ in both single and double
precision. Entry (r, c) is the inner product of two channels. BunnyHopper calls
the packed GEMM kernels in pkg/linalg, which divide the output into disjoint
32-row chunks. C++ uses four threads and computes row-pair dot products
directly with AArch64 NEON intrinsics. The odd dimensions exercise partial
tiles, a partial depth panel and the C++ scalar tails.

Run from the repository root on AArch64 with a C++17 compiler. The programs
write one integer per entry in row-major order, equal to 64 times its value.

```sh
work=$(mktemp -d)
make -C bootstrap -j4
bootstrap/build/bhopc build samples/neon-gram/main.bhop --opt=3 -o "$work/gram-bhop"
c++ -O3 -std=c++17 -pthread samples/neon-gram/gram.cpp -o "$work/gram-cpp"
"$work/gram-bhop" > "$work/bhop.txt"
"$work/gram-cpp" > "$work/cpp.txt"
python3 samples/neon-gram/check.py "$work/bhop.txt" "$work/cpp.txt"
```

Each program checks that its two precisions agree and that scaling gives an
integer. The Python checker recomputes all 16,641 entries with integer
arithmetic. Each input is an integer in [-30, 30] divided by eight, so the
absolute sum of product numerators is bounded by 515 × 30² = 463,500.
Every partial sum fits within the 24 significant bits of single precision.
This makes exact equality valid even across different accumulation orders.

On macOS, inspect the compiled loops with `otool -tvV "$work/gram-bhop"` and
`otool -tvV "$work/gram-cpp"`. Look for four-lane single-precision and
two-lane double-precision arithmetic in the GEMM microkernels and C++ dot
products. The programs use different work partitioning and print the full
matrix, so whole-process timings include different overheads.
