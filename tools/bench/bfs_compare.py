#!/usr/bin/env python3
"""Compare breadth-first search on an 11x9 maze across Rust and BunnyHopper."""
import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import statistics
import subprocess

from backends import add_build_options, benchmark_directory, bhop_commands, selected_backends

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOURCE = HERE / "bfs"
EXPECTED_PATH_LEN = 31


def maze_input(solves):
    text = (SOURCE / "maze.txt").read_text(encoding="utf-8")
    first, rest = text.split("\n", 1)
    cells, start, goal, _ = first.split()
    return f"{cells} {start} {goal} {solves}\n{rest}".encode("utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    windows = os.name == "nt"
    suffix = ".exe" if windows else ""
    compiler = "windows-arm64/bhopc.exe" if windows else "bhopc"
    parser.add_argument("--compiler", type=Path, default=ROOT / "bootstrap/build" / compiler)
    add_build_options(parser, default="native" if windows else "both")
    parser.add_argument("--repeats", type=int, default=12, help="measured samples per implementation")
    parser.add_argument("--warmups", type=int, default=2, help="discarded warm-up rounds")
    parser.add_argument("--solves", type=int, default=250_000, help="BFS solves per sample")
    parser.add_argument("--json", action="store_true", help="emit samples and metadata as JSON")
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    if args.warmups < 0:
        parser.error("--warmups must be non-negative")
    if args.solves < 1:
        parser.error("--solves must be positive")

    backends = selected_backends(parser, args.backend)
    env = dict(os.environ)
    env.setdefault("BHOPC_STD", str(ROOT / "lib/std"))
    env.setdefault("BHOPC_RUNTIME", str(ROOT / "runtime"))

    with benchmark_directory("bfs", args.build_only) as work:
        commands = {
            "rust": ["rustc", "--edition=2021", "-C", "opt-level=3",
                     str(SOURCE / "main.rs"), "-o", str(work / ("rust" + suffix))],
        }
        commands.update(bhop_commands(args.compiler.resolve(), SOURCE / "main.bhop", work, backends))
        for name, command in commands.items():
            if not shutil.which(str(command[0])):
                parser.error(f"{name} requires {command[0]}")
            subprocess.run(command, env=env, check=True, cwd=ROOT, timeout=300)
        if args.build_only is not None:
            return

        data = maze_input(args.solves)
        expected_total = EXPECTED_PATH_LEN * args.solves
        labels = list(commands)
        samples_ns = {label: [] for label in labels}

        prefix = []
        if shutil.which("taskset") and hasattr(os, "sched_getaffinity"):
            cpus = os.sched_getaffinity(0)
            cpu = str(3 if 3 in cpus else min(cpus))
            prefix = ["taskset", "-c", cpu]

        trace = None
        for k in range(args.warmups + args.repeats):
            order = labels[::-1] if k % 2 else labels
            for label in order:
                out = subprocess.check_output(
                    prefix + [str(work / (label + suffix))],
                    input=data, timeout=60, env=env,
                ).decode("utf-8").strip().splitlines()
                if trace is None:
                    trace = out[:-1]
                elif out[:-1] != trace:
                    raise SystemExit(f"BFS traces do not match for {label}")
                total, secs, subsec_ns = map(int, out[-1].split())
                if total != expected_total:
                    raise SystemExit(f"Wrong path length for {label}: {total} (expected {expected_total})")
                ns = secs * 10**9 + subsec_ns
                if ns <= 0:
                    raise SystemExit(f"Non-positive duration for {label}: {ns}")
                if k >= args.warmups:
                    samples_ns[label].append(ns)

        if args.json:
            print(json.dumps({
                "solves": args.solves,
                "warmups": args.warmups,
                "repeats": args.repeats,
                "cells_checked": len(trace) - 1,
                "moves": EXPECTED_PATH_LEN - 1,
                "platform": platform.platform(),
                "samples_ns": samples_ns,
                "medians_ms": {k: round(statistics.median(v) / 1e6, 4) for k, v in samples_ns.items()},
            }, indent=2))
            return

        print(f"Identical traces: {len(trace) - 1} cells checked, {EXPECTED_PATH_LEN - 1} moves.")
        print(f"Batch of {args.solves:,} solves over {args.repeats} samples (discarded {args.warmups} warm-ups):")
        print(f"{'implementation':16} {'median ms':>10} {'min ms':>10} {'max ms':>10} {'vs rust':>9}")
        rust_med = statistics.median(samples_ns["rust"])
        for label in labels:
            ms = [ns / 1e6 for ns in samples_ns[label]]
            med = statistics.median(ms)
            ratio = f"{(statistics.median(samples_ns[label]) / rust_med):.2f}x"
            print(f"{label:16} {med:10.2f} {min(ms):10.2f} {max(ms):10.2f} {ratio:>9}")


if __name__ == "__main__":
    main()
