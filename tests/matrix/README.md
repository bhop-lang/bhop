# Generated spec conformance tests

Run from the checkout root. The matrix reads the normative Markdown, not
compiler source or compiler output. `--compare` runs a second compiler against
**the same expectations**. Agreement between compilers is not a pass criterion.

```sh
make test-matrix-spec             # full generation and harness validation, no compiler
make test-matrix                  # default grid against an existing build/bhopc
python3 tests/matrix/matrix.py --full --compare bootstrap/build/bhopc --batch 32
python3 tests/matrix/matrix.py --full --only reject --match implicit/
python3 tests/matrix/matrix.py --case 'comparisons/float-first/literal/let/>' --batch 1
python3 tests/matrix/matrix.py --case 'comparison-result/1.0/>/2' --keep
```

`--only` accepts `accept`, `reject`, `check` (both of those) or `runtime`.
`--match` is a substring; `--case` is exact. Use `--full` again when replaying
full-only IDs. `--generate` leaves the files under `build/matrix-*` without
compiling. Successful runs clean up unless `--keep` is given. Failed runs
exit nonzero and retain the programs and `primary.json` / `comparison.json`
for the failing compilers. Each report gives the batch name, case IDs and the
original harness explanation. Non-localized failures list the whole batch.
Rerun a single ID before diagnosing silent acceptance: a missing diagnostic
in a batch can also mean an earlier error prevented further checking.

## What the grids cover

- `cases.py`: same-type operators and compound assignments, constructor
  boundaries, aliases, matrix products, integer methods and parameter modes.
  The default uses the smallest dimensions for the operator and parameter
  products. `--full` includes every legal numeric shape, plus methods and
  inferred and explicit generic calls. Open-ended types use representatives
  (including records, enums, generic instances, distinct types and wrappers).
- `conversions.py`: ordered scalar pairs, C-style enums, nominal identity,
  optional injection, same- and different-length vectors and mixed operands.
  An explicit `as` being valid does **not** make an implicit conversion valid.
  Test binding and all three call modes separately. `--full` adds remaining
  mixed binary operators and assignment, return, composite, callback and
  generic contexts. The six numeric comparisons distinguish two untyped
  constants from typed values on either side (§2.7).
- `constants.py`: exact boundaries for concrete types and generic bounds,
  including imported and computed constants. `--full` extends concrete
  boundaries to all use contexts. The arithmetic oracle uses rational values
  and target precision, not a compiler's floating-point conversion. Runtime
  tests check individual rounding bits after specialization, parameter
  forwarding and the results of mixed literal comparisons.

Each negative case expects a specific diagnostic on its source line. Cases
of different polarities are never batched together. `tests/run.py` checks
missing, extra, duplicate and wrong diagnostics and actual runtime output.
CI validates full generation and runs the explicit and implicit conversion
suites against both compilers. The wider compiler matrix is a separate,
strict command while operator and constant discrepancies remain open.

## Editing the tables

Keep each marked table between `<!-- matrix:name -->` and `<!-- /matrix -->`,
with its header as declared in `spec.py`. Use one Markdown line per row,
space-separated inventory lists and escaped pipes even inside code spans.
Only the structured columns are executable; descriptive prose explains the
rules. Add fixtures for new families, constructor forms or parameter kinds.
Extraction rejects unrecognized, missing and duplicate tables, malformed
rows, unknown families and operator drift from Appendix A. Validation checks
case IDs and required products before filtering and loads each generated
file through the conformance harness. Syntax and semantics of the generated
BunnyHopper programs still require a compiler run.
