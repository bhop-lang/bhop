#!/usr/bin/env python3
"""Matched BunnyHopper pkg/digest vs production Rust crates benchmark (1 MiB per solve)."""
import argparse
import hashlib
import hmac as py_hmac
import os
from pathlib import Path
import random
import statistics
import subprocess
import sys

from backends import add_build_options, benchmark_directory, bhop_commands, selected_backends

ROOT = Path(__file__).resolve().parents[2]
CASES = ("md5", "sha256", "sha512", "sha3-256", "blake2b", "blake2s", "blake3", "hmac-sha256")


def expected_digests():
    chunk = bytes(((i * 31 + 17) & 0xff) for i in range(4096))
    msg = chunk * 256
    return {
        "md5": hashlib.md5(msg).hexdigest(),
        "sha256": hashlib.sha256(msg).hexdigest(),
        "sha512": hashlib.sha512(msg).hexdigest(),
        "sha3-256": hashlib.sha3_256(msg).hexdigest(),
        "blake2b": hashlib.blake2b(msg).hexdigest(),
        "blake2s": hashlib.blake2s(msg).hexdigest(),
        "hmac-sha256": py_hmac.new(b"bunnyhopper-hmac-benchmark-key-32", msg, hashlib.sha256).hexdigest(),
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    windows = os.name == "nt"
    exe_suffix = ".exe" if windows else ""
    bootstrap = "windows-arm64/bhopc.exe" if windows else "bhopc"
    ap.add_argument("--compiler", type=Path, default=ROOT / "bootstrap/build" / bootstrap)
    add_build_options(ap, default="native" if windows else "both")
    ap.add_argument("--repeats", type=int, default=5)
    ap.add_argument("--seed", type=int, default=1796)
    ap.add_argument("--case", action="append", help="select a workload (repeatable)")
    args = ap.parse_args()
    if args.repeats < 1:
        ap.error("--repeats must be positive")
    backends = selected_backends(ap, args.backend)
    cases = list(dict.fromkeys(args.case or CASES))
    for case in cases:
        if case not in CASES:
            ap.error(f"unknown workload {case!r}; choose from {', '.join(CASES)}")

    compiler = args.compiler.resolve()
    env = dict(os.environ)
    env.setdefault("BHOPC_STD", str(ROOT / "lib/std"))
    env.setdefault("BHOPC_RUNTIME", str(ROOT / "runtime"))

    with benchmark_directory("digest", args.build_only) as work:
        env["CARGO_TARGET_DIR"] = str(work / "rust-target")
        rust_root = Path(__file__).with_name("rust_digest_bench")
        bhop_builds = bhop_commands(compiler, Path(__file__).with_name("digest_bench"), work, backends)
        for command in bhop_builds.values():
            subprocess.run(command, env=env, check=True, timeout=300)
        print("Building Rust digest benchmark (md-5, sha2, sha3, blake2, blake3, hmac)...",
              file=sys.stderr, flush=True)
        cargo_cmd = ["cargo", "build", "--release", "--manifest-path", str(rust_root / "Cargo.toml")]
        if (rust_root / "Cargo.lock").exists():
            cargo_cmd.insert(2, "--locked")
        subprocess.run(cargo_cmd, env=env, check=True, timeout=300)

        if args.build_only is not None:
            return

        rust_exe = work / ("rust-target/release/rust-digest-bench" + exe_suffix)
        exes = {"rust": rust_exe}
        for name in bhop_builds:
            exes[name] = work / (name + exe_suffix)

        expected = expected_digests()

        def invoke(case, impl):
            out = subprocess.check_output([exes[impl], case], text=True, timeout=60, env=env)
            digest_hex, ns_str = out.split()
            ns = int(ns_str)
            if ns <= 0:
                raise ValueError(f"{impl}/{case}: non-positive duration {ns}")
            if case in expected and digest_hex != expected[case]:
                raise ValueError(f"{impl}/{case}: expected {expected[case]}, got {digest_hex}")
            return digest_hex, ns

        samples = {case: {impl: [] for impl in exes} for case in cases}
        cells = [(case, impl) for case in cases for impl in exes]
        seen_hex = {}
        for case, impl in cells:
            h, _ = invoke(case, impl)
            if case in seen_hex and seen_hex[case] != h:
                raise ValueError(f"mismatch on {case}: {impl} got {h}, previous got {seen_hex[case]}")
            seen_hex[case] = h
        rng = random.Random(args.seed)
        for _ in range(args.repeats):
            rng.shuffle(cells)
            for case, impl in cells:
                _, ns = invoke(case, impl)
                samples[case][impl].append(ns)

        print("Median milliseconds per 1 MiB (lower is better; >1 ratio means Rust crate is faster)")
        print(f"{'workload':14}" + "".join(f"{name:>13}" for name in exes) + "   native/rust")
        for case, row in samples.items():
            meds = {k: statistics.median(v) / 1e6 for k, v in row.items()}
            ratio = f"{meds['bhop-native'] / meds['rust']:10.2f}x" if "bhop-native" in meds else ""
            print(f"{case:14}" + "".join(f"{meds[k]:13.3f}" for k in exes) + "   " + ratio)


if __name__ == "__main__":
    main()
