"""Compare a deterministic directed-graph vertex churn workload."""
import argparse
import os
from pathlib import Path
import random
import shutil
import statistics
import subprocess
import time

from backends import add_build_options, benchmark_directory, bhop_commands, selected_backends

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOURCE = HERE / "graph"


def expected(case="ring"):
    if case == "hub":
        return 1 + 2 * sum(range(2, 8194)), 1
    # Compute both snapshots directly from the ring geometry, independently
    # of the insertion/removal algorithm used by the timed implementations.
    n = 49152
    def snapshot(restored):
        def value(i):
            if i % 3:
                return i + 1
            return n + i + 1 if restored else 0
        return sum(value(i) * (1 + sum(value((i + d) % n) for d in (1, 17, 257)))
                   for i in range(n))
    return snapshot(False), snapshot(True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_build_options(parser, default="native" if os.name == "nt" else "c")
    suffix = ".exe" if os.name == "nt" else ""
    compiler = "windows-arm64/bhopc.exe" if suffix else "bhopc"
    parser.add_argument("--compiler", type=Path, default=ROOT / "bootstrap/build" / compiler)
    parser.add_argument("--include", action="append", choices=("cpp", "go", "swift"), default=[])
    parser.add_argument("--case", choices=("ring", "hub"), action="append")
    parser.add_argument("--repeats", type=int, default=5)
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    backends = selected_backends(parser, args.backend)
    env = dict(os.environ, BHOPC_STD=str(ROOT / "lib/std"), BHOPC_RUNTIME=str(ROOT / "runtime"))
    with benchmark_directory("graph", args.build_only) as work:
        def exe(name):
            return str(work / (name + suffix))
        commands = bhop_commands(args.compiler.resolve(), SOURCE / "main.bhop", work, backends)
        cc = os.environ.get("CC") or shutil.which("clang") or "cc"
        commands["c"] = [cc, "-O3", "-std=c11", SOURCE / "main.c", "-o", exe("c")]
        commands["rust"] = ["rustc", "-O", SOURCE / "main.rs", "-o", exe("rust")]
        if "cpp" in args.include:
            cxx = os.environ.get("CXX") or shutil.which("clang++") or "c++"
            commands["cpp"] = [cxx, "-O3", "-std=c++17", SOURCE / "main.cpp", "-o", exe("cpp")]
        if "swift" in args.include:
            commands["swift"] = ["swiftc", "-O", SOURCE / "main.swift", "-o", exe("swift")]
        if "go" in args.include:
            commands["go"] = ["go", "build", "-o", exe("go"), SOURCE / "main.go"]
        for name, command in commands.items():
            if not shutil.which(str(command[0])):
                parser.error(f"{name} requires {command[0]}")
            subprocess.run(command, env=env, check=True, cwd=ROOT, timeout=300)
        if args.build_only:
            return

        def measure(name, case, answer):
            start = time.perf_counter_ns()
            output = subprocess.check_output([exe(name), case], text=True, timeout=120)
            elapsed = time.perf_counter_ns() - start
            if tuple(map(int, output.split())) != answer:
                raise ValueError(f"{name}/{case}: expected {answer}, got {output.strip()}")
            return elapsed / 1e6

        rng = random.Random(1796)
        print("case  implementation   median ms   min ms   max ms")
        for case in dict.fromkeys(args.case or ("ring", "hub")):
            answer = expected(case)
            samples = {name: [] for name in commands}
            order = list(commands)
            for name in order:
                measure(name, case, answer)
            for _ in range(args.repeats):
                rng.shuffle(order)
                for name in order:
                    samples[name].append(measure(name, case, answer))
            for name, times in samples.items():
                print(f"{case:5} {name:14} {statistics.median(times):9.2f} {min(times):8.2f} {max(times):8.2f}")


if __name__ == "__main__":
    main()
