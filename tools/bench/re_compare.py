#!/usr/bin/env python3
"""Matched BunnyHopper pkg/re vs Rust regex crate comparison benchmark."""
import argparse
import json
import math
import os
from pathlib import Path
import random
import statistics
import subprocess
import sys

from backends import styled_source, add_build_options, benchmark_directory, bhop_commands, selected_backends

ROOT = Path(__file__).resolve().parents[2]


def build_fixtures(work: Path):
    prose_para = (
        "In the fog of Baker Street, Sherlock Holmes examined the brass key while "
        "Dr. Watson took notes beside the hearth. Inspector Lestrade arrived late, "
        "whispering of Professor Moriarty and the missing ledger from 1891-11-26.\n"
    )
    prose = prose_para * 450  # ~96 KiB
    log_lines = []
    for i in range(1500):
        lvl = ("INFO", "WARN", "ERROR")[i % 3]
        day = (i % 28) + 1
        code = f"worker_task_{i % 32}"
        log_lines.append(f"2026-11-{day:02d} {lvl}: {code} processed batch={i} status=ok\n")
    logs = "".join(log_lines)  # ~95 KiB

    (work / "prose.txt").write_bytes(prose.encode("utf-8"))
    (work / "logs.txt").write_bytes(logs.encode("utf-8"))
    (work / "redos.txt").write_text("a" * 25, "utf-8")

    return [
        ("literal", "find_all", "Sherlock", work / "prose.txt"),
        ("prefix", "find_all", "ERROR: [a-z0-9_]+", work / "logs.txt"),
        ("dates", "find_all", "[0-9]{4}-[0-9]{2}-[0-9]{2}", work / "logs.txt"),
        ("alt", "find_all", "Holmes|Watson|Moriarty|Lestrade", work / "prose.txt"),
        ("captures", "captures_all", "([0-9]{4}-[0-9]{2}-[0-9]{2}) (INFO|WARN|ERROR): ([a-z0-9_]+)", work / "logs.txt"),
        ("pathological", "is_match", "a?" * 25 + "a" * 25, work / "redos.txt"),
    ]


def main():
    ap = argparse.ArgumentParser()
    windows = os.name == "nt"
    exe = "bhopc.exe" if windows else "bhopc"
    ap.add_argument("--compiler", type=Path, default=ROOT / "build" / exe)
    ap.add_argument("--repeats", type=int, default=5)
    ap.add_argument("--batch-ms", type=float, default=250)
    ap.add_argument("--rust-captures", choices=("reuse", "iterator"), default="reuse",
                    help="reuse capture slots per search (default) or use the original captures_iter baseline")
    add_build_options(ap, default="native")
    args = ap.parse_args()
    backends = selected_backends(ap, args.backend)

    if args.repeats < 1 or not math.isfinite(args.batch_ms) or args.batch_ms <= 0:
        ap.error("repeats and batch-ms must be positive and finite")
    compiler = args.compiler.resolve()
    env = dict(os.environ)
    env.setdefault("BHOPC_STD", str(ROOT / "lib/std"))
    env.setdefault("BHOPC_RUNTIME", str(ROOT / "runtime"))

    with benchmark_directory("regex", args.build_only) as work:
        env["CARGO_TARGET_DIR"] = str(work / "rust-target")
        rust_root = Path(__file__).with_name("rust_regex_bench")
        bhop_builds = bhop_commands(compiler, styled_source("regex", Path(__file__).with_name("re_bench"), args.style), work, backends)
        for command in bhop_builds.values():
            subprocess.run(command, env=env, check=True)
        print("Building Rust regex benchmark...", file=sys.stderr, flush=True)
        subprocess.run(
            ["cargo", "build", "--locked", "--release", "--manifest-path", str(rust_root / "Cargo.toml")],
            env=env, check=True,
        )
        if args.build_only is not None:
            return

        rust_exe = work / ("rust-target/release/rust-regex-bench.exe" if windows else "rust-target/release/rust-regex-bench")
        exes = {name: work / (name + ".exe" if windows else name) for name in bhop_builds}
        exes["rust"] = rust_exe
        cases = build_fixtures(work)

        def invoke(lang, mode, pat, path, iters, *, iterator=False):
            if lang == "rust" and mode == "captures_all" and not iterator and args.rust_captures == "reuse":
                mode = "captures_reuse"
            p = subprocess.run(
                [str(exes[lang]), mode, pat, str(path), str(iters)],
                env=env, check=True, capture_output=True, text=True, timeout=60,
            )
            return json.loads(p.stdout)

        # Verify identical checksums and calibrate iteration counts.
        iters = {}
        checksums = {}
        target_ns = args.batch_ms * 1e6
        for name, mode, pat, path in cases:
            probes = {lang: invoke(lang, mode, pat, path, 1) for lang in exes}
            checksums[name] = probes["rust"]["checksum"]
            if mode == "captures_all" and args.rust_captures == "reuse":
                reference = invoke("rust", mode, pat, path, 1, iterator=True)
                if reference["checksum"] != checksums[name]:
                    raise ValueError("Rust capture APIs disagree")
            for lang, probe in probes.items():
                if probe["checksum"] != checksums[name]:
                    raise ValueError(f"{lang}/{name}: checksum mismatch")
                # Each process warms once. Measure a batch
                # at the proposed size before accepting its duration.
                n = 1
                while probe["elapsed_ns"] < 0.9 * target_ns:
                    elapsed = probe["elapsed_ns"]
                    if elapsed <= 0 and n >= 2**31 - 1:
                        raise ValueError(f"{lang}/{name}: clock did not advance")
                    estimate = n * min(32.0, target_ns / max(1, elapsed))
                    larger = min(2**31 - 1, max(n + 1, round(estimate)))
                    if larger == n:
                        break
                    n = larger
                    probe = invoke(lang, mode, pat, path, n)
                    if probe["checksum"] != checksums[name] * n:
                        raise ValueError(f"{lang}/{name}: calibration checksum mismatch")
                iters[lang, name] = n

        samples = {(lang, name): [] for lang in exes for name, _, _, _ in cases}
        rng = random.Random(1796)
        for rep in range(args.repeats):
            print(f"Repeat {rep + 1}/{args.repeats}...", file=sys.stderr, flush=True)
            order = [(lang, c) for lang in exes for c in cases]
            rng.shuffle(order)
            for lang, (name, mode, pat, path) in order:
                n = iters[lang, name]
                d = invoke(lang, mode, pat, path, n)
                if d["checksum"] != checksums[name] * n:
                    raise ValueError(f"{lang}/{name}: timed checksum mismatch")
                samples[lang, name].append(d["elapsed_ns"] / n / 1e6)

        print(f"Rust capture storage: {args.rust_captures}")
        print("Milliseconds/search, medians. >1 ratio means Rust regex is faster.")
        print("backend       case           mode          BunnyHopper ms     Rust ms  BunnyHopper/Rust")
        for name, mode, _, _ in cases:
            rm = statistics.median(samples["rust", name])
            for lang in bhop_builds:
                km = statistics.median(samples[lang, name])
                print(f"{lang:13} {name:14} {mode:13} {km:11.6f} {rm:10.6f} {km / rm:12.2f}x")


if __name__ == "__main__":
    main()
