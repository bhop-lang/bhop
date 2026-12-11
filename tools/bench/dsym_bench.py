#!/usr/bin/env python3
"""On-demand macOS dSYM build-phase benchmark; not a test-suite entry point."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
WRAPPER = r"""import json, os, subprocess, sys, time
real = os.environ["DSYM_BENCH_XCRUN"]
if len(sys.argv) < 2 or sys.argv[1] != "dsymutil":
    os.execv(real, [real, *sys.argv[1:]])
start = time.perf_counter()
result = subprocess.run([real, *sys.argv[1:]])
elapsed = (time.perf_counter() - start) * 1000
with open(os.environ["DSYM_BENCH_LOG"], "a") as log:
    log.write(json.dumps({"ms": elapsed, "exit_code": result.returncode}) + "\n")
sys.exit(result.returncode)
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, default=ROOT / "bootstrap/build/bhopc")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--opt", nargs="+", choices=("1", "2", "3", "debug"), default=["1"])
    parser.add_argument("--json", action="store_true", help="emit metadata and raw samples as JSON")
    args = parser.parse_args()
    if sys.platform != "darwin":
        parser.error("this benchmark requires macOS and xcrun dsymutil")
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    compiler = args.compiler.resolve()
    real_xcrun = shutil.which("xcrun")
    if not real_xcrun:
        parser.error("xcrun is not on PATH")
    env = dict(os.environ)
    env.setdefault("BHOPC_STD", str(ROOT / "lib/std"))
    env.setdefault("BHOPC_RUNTIME", str(ROOT / "runtime"))
    metadata = {
        "compiler": str(compiler),
        "compiler_sha256": hashlib.sha256(compiler.read_bytes()).hexdigest(),
        "host": platform.platform(),
        "std": env["BHOPC_STD"], "runtime": env["BHOPC_RUNTIME"],
        "git_commit": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "git_status": subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT, text=True),
        "xcrun": real_xcrun,
        "dsymutil_version": subprocess.check_output([real_xcrun, "dsymutil", "--version"], text=True).strip(),
    }
    samples = []
    with tempfile.TemporaryDirectory(prefix="bhop-dsym-bench-") as directory:
        tmp = Path(directory)
        bindir = tmp / "bin"
        bindir.mkdir()
        wrapper = bindir / "xcrun"
        wrapper.write_text("#!" + sys.executable + "\n" + WRAPPER)
        wrapper.chmod(0o755)
        log = tmp / "calls.jsonl"
        instrumented_env = dict(env, PATH=str(bindir) + os.pathsep + env.get("PATH", ""),
                                DSYM_BENCH_XCRUN=real_xcrun, DSYM_BENCH_LOG=str(log))
        for fixture in ("levels", "symbols"):
            source = ROOT / "tests/driver" / (fixture + ".bhop")
            for opt in args.opt:
                for mode in ("scratch", "cold-cache", "warm-cache"):
                    cache = tmp / "cache"
                    output = tmp / "program"
                    command = [str(compiler), "build", str(source), "-o", str(output), "--opt=" + opt]
                    if mode != "scratch":
                        command.append("--cache=" + str(cache))

                    def build(build_env):
                        start = time.perf_counter()
                        result = subprocess.run(command, env=build_env, capture_output=True, text=True)
                        elapsed = (time.perf_counter() - start) * 1000
                        if result.returncode:
                            raise RuntimeError(f"build failed: {command!r}\n{result.stdout}{result.stderr}")
                        return elapsed

                    shutil.rmtree(cache, ignore_errors=True)
                    if mode == "warm-cache":
                        build(env)  # Prime once outside every measured interval.
                    for repeat in range(args.repeats):
                        # Alternate ordering to avoid consistently favoring either variant.
                        for instrumented in ((False, True) if repeat % 2 == 0 else (True, False)):
                            if mode == "cold-cache":
                                shutil.rmtree(cache, ignore_errors=True)
                            log.write_text("")
                            wall = build(instrumented_env if instrumented else env)
                            calls = [json.loads(line) for line in log.read_text().splitlines()]
                            if any(call["exit_code"] for call in calls):
                                raise RuntimeError("dsymutil failed")
                            samples.append(dict(fixture=fixture, opt=opt, mode=mode, repeat=repeat,
                                                instrumented=instrumented, wall_ms=wall,
                                                dsym_ms=sum(call["ms"] for call in calls), dsym_calls=len(calls)))
    if hashlib.sha256(compiler.read_bytes()).hexdigest() != metadata["compiler_sha256"]:
        raise RuntimeError("compiler changed during measurement; rerun with a stable binary")
    summary = []
    for fixture in ("levels", "symbols"):
        for opt in args.opt:
            for mode in ("scratch", "cold-cache", "warm-cache"):
                rows = [r for r in samples if (r["fixture"], r["opt"], r["mode"]) == (fixture, opt, mode)]
                baseline = statistics.median(r["wall_ms"] for r in rows if not r["instrumented"])
                timed = [r for r in rows if r["instrumented"]]
                instrumented = statistics.median(r["wall_ms"] for r in timed)
                dsym = statistics.median(r["dsym_ms"] for r in timed)
                summary.append(dict(fixture=fixture, opt=opt, mode=mode, baseline_ms=baseline,
                                    instrumented_ms=instrumented, dsym_ms=dsym,
                                    dsym_fraction_percent=100 * dsym / instrumented,
                                    dsym_calls=[r["dsym_calls"] for r in timed]))
    if args.json:
        print(json.dumps(dict(metadata=metadata, summary=summary, samples=samples), indent=2))
    else:
        print("Median ms: fixture opt mode | normal build | instrumented build | dsymutil (% instrumented) | calls")
        for row in summary:
            print(f"{row['fixture']:7} {row['opt']:5} {row['mode']:10} | {row['baseline_ms']:9.1f} | "
                  f"{row['instrumented_ms']:9.1f} | {row['dsym_ms']:7.1f} ({row['dsym_fraction_percent']:4.1f}%) | "
                  f"{row['dsym_calls']}")
        print("Use --json to retain binary hash, host/tool versions, checkout status, and all raw samples.")


if __name__ == "__main__":
    main()
