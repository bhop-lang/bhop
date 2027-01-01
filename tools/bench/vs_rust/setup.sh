#!/usr/bin/env bash
# Runs inside a disposable Rust/Linux container.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y --no-install-recommends clang libpq-dev wrk python3 >/dev/null
mkdir -p /w/{bin,src}
cd /w

# Same revisions as Makto94/blood-vs-rust/run/setup.sh. Only retrieve the
# generator and Rust source from the repository that hosts the AVX2 entry.
raw() { curl --retry 3 -fsSL "https://raw.githubusercontent.com/$1/$2/$3" -o "$4"; }
checkout() {
    git init -q "src/$1"
    git -C "src/$1" fetch -q --depth=1 "https://github.com/$2.git" "$3"
    git -C "src/$1" checkout -q FETCH_HEAD
}
ref=c21f8d142718f80f76fc11010c8fa6c100eb090d
brc=c3b7430d145ebedb7248e0b92a86780d14c8c211
checkout json serde-rs/json-benchmark 17b13dd2d7a5e5fdd5594e847077932f955b5e2b
checkout tfb TechEmpower/FrameworkBenchmarks 57d92fbec6f8fd7431bc77326dd0484e60c96e20
checkout brrr jonhoo/brrr 935fd02697990b36e00b57ee9fe5c2dc7a06be82
raw Makto94/blood-vs-rust "$ref" run/json-benchmark.Cargo.lock src/json/Cargo.lock
raw Makto94/blood-vs-rust "$ref" run/report.lua report.lua
raw anomalyco/blood "$brc" bench/1brc/gen_1brc.c gen.c
clang -O3 gen.c -o /tmp/gen -lpthread -lm
/tmp/gen 100000000 /tmp/measurements.txt

export RUSTFLAGS='-C target-cpu=native' CARGO_TARGET_DIR=/target
export CARGO_PROFILE_RELEASE_LTO=fat CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1
export RUSTUP_TOOLCHAIN=$(rustup default | cut -d' ' -f1)
RUSTC_BOOTSTRAP=1 cargo build --manifest-path src/brrr/Cargo.toml --release --locked
cp /target/release/brrr bin/
if rustc --print cfg -C target-cpu=native | grep -q 'target_feature="avx2"'; then
    raw anomalyco/blood "$brc" bench/1brc/rust_1brc.rs rust_1brc.rs
    for variant in rust rust-checked; do
        flags=()
        if [[ $variant == rust-checked ]]; then flags=(-C overflow-checks=yes); fi
        rustc -C opt-level=3 -C lto=thin -C codegen-units=1 -C target-cpu=native \
            -C panic=abort "${flags[@]}" rust_1brc.rs -o "bin/$variant"
    done
fi
for program in json-benchmark json-checked; do
    flags=$RUSTFLAGS
    if [[ $program == json-checked ]]; then flags+=' -C overflow-checks=yes'; fi
    RUSTFLAGS="$flags" cargo build --manifest-path src/json/Cargo.toml --release --locked \
        --no-default-features --features performance,all-files,lib-serde,lib-simd-json
    cp /target/release/json-benchmark "bin/$program"
done
(cd src/tfb/frameworks/Rust/axum && cargo build --release --locked --bin axum --bin axum-pg --bin axum-pg-pool)
cp /target/release/{axum,axum-pg,axum-pg-pool} bin/

cd /repo
make -j4 compiler
# Derive each benchmark as a separate module outside the read-only mount.
for model in json web; do
    mkdir -p "/tmp/$model"
    cp "/bench/$model.bhop" "/tmp/$model/"
    if [[ $model == json ]]; then
        cp /bench/json_models.bhop /tmp/json/
        build/bhopc derive /tmp/json/json_models.bhop
    else
        build/bhopc derive "/tmp/$model/$model.bhop"
    fi
done
build/bhopc build --opt=3 /bench/brc.bhop -o /w/bin/brc
build/bhopc build --opt=3 /tmp/json -o /w/bin/json
build/bhopc build --opt=3 /tmp/web /bench/pg.c -l pq -o /w/bin/web
