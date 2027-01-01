# Third-party notices

Keep the upstream copyright and license text with imported or derived data.
Record the upstream revision when known and identify local changes to the
data. When distributing binaries that contain this data, include the
applicable notices in the accompanying documentation or materials.

## Żmij floating-point formatting

`lib/std/fmt/shortest.bhop` adapts candidate selection and packed decimal
conversion from David Tolnay's [Rust zmij 1.0.23](https://github.com/dtolnay/zmij/tree/1.0.23),
a port of Victor Zverovich's Żmij. BunnyHopper generates the power tables
independently, uses portable integer lanes, supports two half formats, and
retains its own output notation. The upstream `LICENSE-MIT` contains the
same permission and warranty text as [LICENSE-MIT](LICENSE-MIT) without
the BunnyHopper copyright line.

## Gonum linear algebra fixtures

The BLAS fixtures in `tests/packages/linalg/{blas1,blas2,blas3}.bhop` are
identified in their headers as adaptations from Gonum's BLAS test suite.
The factorization and SVD fixtures in `factor.bhop` and `svd.bhop` credit Gonum's
LAPACK tests and classical test matrices. The import commits do not record
a Gonum revision. The full BSD-3-Clause text accompanies the adapted tests.
[BLAS test suite][gonum-blas] · [LAPACK test suite][gonum-lapack] ·
[Retained Gonum license](tests/packages/linalg/LICENSE-GONUM)

## Rust regex and Fowler fixtures

The 16 TOML fixtures in `tests/packages/re/testdata/` match the Rust regex
test data at revision `eb950f65e660a45c7e123f3c6fba9f2c86b4a256` byte for byte.
The Rust Project Developers' MIT and Apache 2.0 license texts accompany
the fixture set. [Upstream test data][regex-testdata] ·
[MIT](tests/packages/re/testdata/LICENSE-MIT) ·
[Apache 2.0](tests/packages/re/testdata/LICENSE-APACHE)

The three files in `testdata/fowler/` are TOML conversions of Glenn Fowler's
AT&T `testregex` data, via the adapted Go/RE2 tests and the Rust regex project.
The original AT&T notice accompanies these files alongside the Rust project
notices. [Upstream conversion provenance][fowler-readme] ·
[Retained AT&T notice](tests/packages/re/testdata/fowler/LICENSE)

## Unicode tables

`runtime/bhop_case.h` and `pkg/re/unicode_tables.bhop` contain tables generated
from Unicode Character Database 17.0.0 through Python. The generators are
`runtime/gen_case.py` and `tools/re/gen_unicode.py`. The Unicode data is
covered by Unicode License v3. [Unicode 17.0.0 data][unicode-ucd] ·
[Retained Unicode license](runtime/LICENSE-UNICODE)

## GGML quantization tables

`pkg/quant/tables.bhop` contains GGML's IQ2 signs, IQ2 and IQ3 grids, and
IQ4_NL and FP4 values. The IQ1_S table repacks the upstream byte entries
into nibbles. These data match `src/ggml-common.h` at the linked revision.
[Upstream tables][ggml-tables] · [Retained GGML MIT license](pkg/quant/LICENSE-GGML)

## Removed DeltaBlue samples

Earlier revisions carried BunnyHopper and C versions of the AWFY Python DeltaBlue
benchmark. The samples were removed because a redistribution grant for the
AWFY-derived ports could not be verified. The agreement linked by AWFY limits
its grant to internal, noncommercial use and restricts redistribution of the
Sun release. [AWFY license overview][awfy-license] · [Archived Sun agreement][sun-deltablue]

[gonum-blas]: https://github.com/gonum/gonum/tree/v0.17.0/blas/testblas
[gonum-lapack]: https://github.com/gonum/gonum/tree/v0.17.0/lapack/testlapack
[regex-testdata]: https://github.com/rust-lang/regex/tree/eb950f65e660a45c7e123f3c6fba9f2c86b4a256/testdata
[fowler-readme]: https://github.com/rust-lang/regex/blob/eb950f65e660a45c7e123f3c6fba9f2c86b4a256/testdata/fowler/dat/README
[unicode-ucd]: https://www.unicode.org/Public/17.0.0/ucd/ReadMe.txt
[ggml-tables]: https://github.com/ggml-org/ggml/blob/d2df1bc10134a636dbe4ed5b6c72dc0ab4585815/src/ggml-common.h
[awfy-license]: https://github.com/smarr/are-we-fast-yet/blob/74306fec151070fd07157cefeacf19e7e0bcdc89/LICENSE.md
[sun-deltablue]: https://web.archive.org/web/20050825101121id_/http://www.sunlabs.com/people/mario/java_benchmarking/download2.html
