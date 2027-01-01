# Checking native loop vectorization

Start with the clearest scalar loop. Keep checked arithmetic and bounds checks;
changing `+=` to `+%=` changes the program. For a `[]u8` input, this is enough
for the native optimizer to recognize a common count:

```c
fn count_below(bytes: []u8, key: u8) i64 {
    var count: i64 = 0;
    for (x in bytes) { if (x < key) { count += 1; } }
    return count;
}
```

A zero-seeded `i64` count incremented at most once per iteration cannot
exceed the length. The proof needs a guarded unit-step induction variable
and no inner cycle that can repeat the update. A different seed, narrower
counter or additional update needs a separate proof. A threshold wider than
a byte must fit before it can be broadcast; otherwise the original scalar
comparison is needed. For multiple slices, use an [equal-length contract](refinement-types.md#equal-lengths-and-native-simd)
only when the API really requires it: an entry check changes when invalid
inputs fail.

## Inspect the result

```sh
build/bhopc build tests/driver/vector-forms.bhop --opt=3 --verify-lir \
    --optimization-report=json --emit-obj build/forms.o 2>build/forms.jsonl
```

On an otherwise quiet successful native build, stderr contains JSON Lines.
Group by `path` and `function`, **not** by source line alone. `line` is the
first available instruction location or the function location. `header` is a
local LIR block number, not a stable source identifier. A whole-prefix helper
can be reported at its call block rather than a loop header.

- `vectorized`: `reason` names a surviving compiler-generated SIMD helper.
- `explicit`: a vector operation from explicit SIMD survived in the loop.
- `scalar`: `reason` describes remaining evidence, such as a checked operation,
  a call or multiple exits. It is not a record of the first failed legality
  check. A scalar row next to a vectorized one can be the expected tail.

The report observes optimized LIR, not instruction counts or runtime speed.
It can miss fully eliminated loops and does not report every instruction the
backend can combine. Other diagnostics also use stderr. Inspect disassembly
and measure the workload before tuning.

## What the regression suite covers

Run `python3 tests/driver/vector-forms.py` with `llvm-objdump` on `PATH`.
Add `--wasm` for the Node-based wasm64-web runtime check, or use
`--baseline --compiler PATH` to observe a pre-report compiler. The default
run checks native results, ARM64 instructions, selected x86-64 unsigned
comparisons, and deterministic reporting without changes to the ARM64 object.

At `--opt=3` targeting ARM64, the original suite went from 5/13 counts and
0/2 searches (`917aa03b`) to 13/13 and 2/2 (`efe38b39`). On the expanded
suite, `efe38b39` vectorized 13/17 counts and 5/5 searches. With mask fusion
all 17 counts and 5 searches vectorize. The interval and complement checks
bring this to 18 counts and 7 searches. These are fixed examples, not a
coverage estimate for arbitrary loops.

The suite covers element, index/element, range and `while` loops, conditional
expressions, an inlined comparison, literal and parameter keys, and a nonzero
starting offset. Runtime checks vary lengths from 0 through 257, all byte keys
and escape positions. Compound cases include all 16 starting alignments,
multiple hits, duplicate keys, overlapping comparisons and two dynamic limits.
A promoted key, a second live sum and a short-circuited access to an empty
slice guard against unsafe substitutions.

For recognized OR chains of up to four equality or unsigned less-than tests
on the same byte, the compiler loads one 16-byte block and unions the masks
before reducing. For example, `x < 32 || x == 9` must count a tab **once**.
Multiple upper bounds collapse to their maximum. Search uses a zero/nonzero
test; counting uses the number of matching lanes. The suite checks the ARM64
load and reduction, and the x86-64 mask union and reduction, not just the
presence of vector instructions.

The same four-comparison budget allows one unsigned interval and up to two
alternative equality keys. Both `x >= lo && x < hi` and `lo <= x && x <= hi`
work, including reversed bounds and an inclusive `hi` of 255. The masks are
intersected before unioning keys, so an overlapping key still counts once.
The two failed comparisons must resume at the same alternative. No call,
second load or potentially trapping operation may be speculated. The matcher
also handles a complemented union such as `x != p && x != q`, and outside
or negated ranges. For complements, subtract the union population from 16;
a search cannot just negate `any`, which would miss partially matching blocks.

## Generated usability corpus

```sh
python3 tests/driver/vector-corpus.py --wasm --json build/vector-results.json
python3 tests/driver/vector-corpus.py --case 'v_nested_call_*' --sources build/vector-src
python3 tests/driver/vector-corpus.py --list
```

The [generator](../tests/driver/vector_cases.py) defines 751 scalar kernels.
The [runner](../tests/driver/vector-corpus.py) compares 57 deterministic inputs
per kernel with independent Python results. It checks every returned component
and every destination byte, including guard bytes. Inputs cover empty slices,
vector boundaries, 16 offsets, repeated keys, alternating hits and late hits.
Numeric tests use small exactly representable values, not a floating-point
accuracy or exceptional-value suite. Use `--baseline --compiler PATH` with a
report-capable compiler to record misses without relaxing correctness checks.

ARM64 `--opt=3` results (functions with at least one reported SIMD prefix):

| Family | Kernels | Before (`c1d80553`) | With intervals and complements |
| --- | ---: | ---: | ---: |
| Counts, five source forms | 100 | 18 | 49 |
| First match, two source forms | 40 | 6 | 30 |
| Inline and out-of-line predicate calls | 40 | 4 | 14 |
| Dependent work, early exits and multiple passes | 64 | 4 | 4 |
| Reverse, strided, gather and other access patterns | 48 | 0 | 0 |
| Two / three live reductions | 66 / 220 | 0 / 0 | 0 / 0 |
| Rectangular, triangular, ragged, tiled and window loops | 72 | 0 | 0 |
| Outer functions calling one- or two-level loops | 24 | 1 | 1 |
| Destination writes and prefix computations | 42 | 0 | 0 |
| Seven non-byte element types | 35 | 0 | 0 |
| **Total** | **751** | **33** | **98** |

The 24 nested-call **helper bodies** went from 4 to 10 with SIMD, counted
separately. A helper body can survive even if a call was inlined. A positive
row for a function does not imply its outer loop or every pass vectorized.
The runner requires SIMD in 42 primary cases and five non-inlined helpers;
the rest are correctness and discovery cases. Missing observations are not
proof of scalar code. The byte-reduction totals above were also cross-checked
against ARM64 `addv`/`umaxv` disassembly. No timing is inferred from them.

## When explicit SIMD still helps

| Task | Existing expression | Remaining limitation |
| --- | --- | --- |
| Byte equality or unsigned less-than count | Checked scalar loop above, or `bitmask(v .< key).count_ones()` for a vector | Automatic matching is not a general predicate or multi-reduction optimizer. |
| First matching byte | Return `i` on a match and `bytes.len()` on a miss | The automatic path checks whole readable 16-byte blocks, then replays the first possible hit and any tail in scalar order. It recognizes a short OR chain over one byte, not arbitrary callbacks or effects. |
| Compound byte classification | Combine masks with `\|\|`, `&&` and `!`, then `any` or `bitmask` | Automatic fusion handles short unions, one interval and whole-mask complements, not arbitrary Boolean expressions or multiple input streams. |
| First set lane | `bitmask(mask).trailing_zeros()` after testing nonempty | Bit zero represents lane zero. There is no need for a new first-lane builtin for this case. |
| Selection and permutation | `blend`, `zip_lo`, `zip_hi`, short swizzles and lane indexing | No general wide byte-table permutation or mask-compress primitive in the vector API. |
| Widening and horizontal arithmetic | Scalar reductions, explicit lane access and casts | The optimizer knows selected reductions such as byte dot products. The public vector API does not express a general widening horizontal reduction directly. |

See the [vector specification](../spec/03-types.md#vectors-vect-n) and the
executable `vector_escape` example in [the fixture](../tests/driver/vector-forms.bhop).
The explicit scan guards `u8x16.load` with `bytes.len() - i >= 16` and keeps
a scalar tail. Mask operators evaluate both sides; do not move a potentially
trapping scalar short-circuit operand into a mask expression.

The automatic scan still replays a hit block. If early hits dominate, compare
it against extracting the first lane from a packed mask. Measure both hit and
miss distributions before choosing an explicit implementation.
