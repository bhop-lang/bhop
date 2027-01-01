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

At `--opt=3` targeting ARM64, the baseline (`917aa03b`) emitted SIMD for 5 of
13 count variants and neither search. The revised compiler emits SIMD for all
13 counts and both searches. These are forms in a fixed suite, not a coverage
estimate for arbitrary loops. It includes element, index/element, range and
`while` loops, conditional expressions, an inlined comparison, literal and
parameter keys, and a nonzero starting offset. Runtime checks vary lengths
from 0 through 257, all byte keys and escape positions. A promoted key and a
second live sum exercise cases where substituting a byte count alone is wrong.

## When explicit SIMD still helps

| Task | Existing expression | Remaining limitation |
| --- | --- | --- |
| Byte equality or unsigned less-than count | Checked scalar loop above, or `bitmask(v .< key).count_ones()` for a vector | Automatic matching is not a general predicate or multi-reduction optimizer. |
| First matching byte | Return `i` on a match and `bytes.len()` on a miss | The automatic path checks whole readable 16-byte blocks, then replays the first possible hit and any tail in scalar order. It recognizes a short OR chain over one byte, not arbitrary callbacks or effects. |
| Compound byte classification | Combine masks with `\|\|`, `&&` and `!`, then `any` or `bitmask` | The automatic search currently counts individual predicates separately. An explicit combined mask can do less work. |
| First set lane | `bitmask(mask).trailing_zeros()` after testing nonempty | Bit zero represents lane zero. There is no need for a new first-lane builtin for this case. |
| Selection and permutation | `blend`, `zip_lo`, `zip_hi`, short swizzles and lane indexing | No general wide byte-table permutation or mask-compress primitive in the vector API. |
| Widening and horizontal arithmetic | Scalar reductions, explicit lane access and casts | The optimizer knows selected reductions such as byte dot products. The public vector API does not express a general widening horizontal reduction directly. |

See the [vector specification](../spec/03-types.md#vectors-vect-n) and the
executable `vector_escape` example in [the fixture](../tests/driver/vector-forms.bhop).
The explicit scan guards `u8x16.load` with `bytes.len() - i >= 16` and keeps
a scalar tail. Mask operators evaluate both sides; do not move a potentially
trapping scalar short-circuit operand into a mask expression.

For this suite, the first opportunity is to combine byte predicates into a
single vector mask before reducing it, not to add syntax. Evaluate wider
permutations, compression or widening reductions against separate workloads
before proposing new language primitives.
