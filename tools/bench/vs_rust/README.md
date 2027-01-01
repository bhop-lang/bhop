# BunnyHopper vs Rust: external workloads

This standalone comparison follows [Makto94/blood-vs-rust at c21f8d1](https://github.com/Makto94/blood-vs-rust/tree/c21f8d142718f80f76fc11010c8fa6c100eb090d).
It uses the original Rust sources, generator, Cargo lockfile and wrk Lua reporter.
No Blood compiler or programs are built or timed. These are local comparisons,
not published TechEmpower results or measurements of language speed in isolation.

```sh
# From the repository root:
QUICK=1 tools/bench/vs_rust/run.sh             # same data, fewer samples
tools/bench/vs_rust/run.sh                     # full comparison
ROUNDS=3 SECS=2 tools/bench/vs_rust/run.sh     # shorter web rounds only
```

Requires Git, Bash, OpenSSL and a local Docker engine with Linux ARM64 or
x86-64, CPU IDs 0–5 available, about 8 GiB RAM and 15 GiB free disk. Allow
network access for the initial source, image and Cargo downloads on each run.
The script builds the compiler from **committed HEAD** and reads the benchmark
files from this directory. Builds and data live in disposable containers.
Logs, per-round CSVs and raw JSON outputs go to `build/bench/vs_rust/`
(override `RESULTS`). Use a different directory to keep multiple runs.

- **1BRC**: the pinned generator creates 100 million measurements. Compare
  complete sorted outputs (including stations with commas) before measuring
  process wall time on one and four CPUs, alternating order for seven rounds.
  `brrr` is portable; the upstream `rust` and `rust-checked` entries require
  AVX2 and are automatically added on those CPUs. The unranked, mismatching
  entry from the original study is not included. The BunnyHopper scanner is
  for the generator's fixed station set and row format, not arbitrary files.
- **JSON**: run the pinned `serde_json` and `simd-json` benchmark with and
  without overflow checks. Compare `pkg/json` DOM and typed codecs on Canada,
  CITM Catalog and Twitter. Report median MB/s across three rounds, best of
  256 trials each, measuring input bytes for parse and output bytes for write.
  Before **each** write trial, both sides reserve a fresh empty destination
  with capacity for the input byte count (`StringBuilder` vs `Vec<u8>`).
  Serialization and any further growth are timed; final buffer destruction
  is not. Neither side uses a previous output's size to reserve space.
  This differs from older BunnyHopper runs that timed allocation of a new
  `str`. Parsing excludes destruction of the result on both sides. BunnyHopper
  decodes validated `str` and can share string slices; Rust reads bytes.
  The Rust harness has no simd-json typed writer. Typed string IDs and colors are
  strings rather than Rust's specialized types. Round trips allow f32 rounding
  and additional null-valued optional fields. Both JSON and web models use
  `build/bhopc derive` directly, with no postprocessing of generated code.
- **Web**: `pkg/http` vs unmodified Axum. Two application CPUs (0–1), two
  PostgreSQL 18 CPUs (2–3), two wrk CPUs (4–5). Five rotated rounds of fresh
  processes, one-second warmup, five seconds per test; pipelining depth 16
  only for plaintext. `pkg/http` uses two workers for stateless routes and
  eight for DB routes with one blocking libpq connection per worker. Axum uses
  tokio-postgres with pipelining or a pool. Each multiple-query request reads
  one world per statement; updates then issue one batched write. The runner
  checks greetings, HTML equality, JSON shapes, ranges and row counts including
  `q` clamping. It rejects wrk errors rather than ranking failed runs. Ignore
  latency for pipelined plaintext. RSS is measured on the server process only.

`QUICK=1` runs two 1BRC rounds, one four-trial JSON round and one one-second
web round. It is a smoke test, not a basis for performance conclusions.
