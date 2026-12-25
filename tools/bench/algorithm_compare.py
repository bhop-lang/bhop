"""Compare deterministic algorithm workloads across Rust and bhopc backends."""
import argparse
import json
import os
from pathlib import Path
import platform
import random
import statistics
import subprocess

from algorithms.reference import answers
from backends import styled_source, add_build_options, benchmark_directory, selected_backends
from json_compare import sha256

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "algorithms"
ROOT = HERE.parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    windows = os.name == "nt"
    exe_suffix = ".exe" if windows else ""
    parser.add_argument("--compiler", type=Path, default=ROOT / "build" / ("bhopc" + exe_suffix))
    add_build_options(parser, default="native")
    parser.add_argument("--repeats", type=int, default=9)
    parser.add_argument("--seed", type=int, default=1796, help="measurement order")
    parser.add_argument("--case", action="append", help="select a workload (repeatable)")
    parser.add_argument("--json", action="store_true", help="emit samples and build metadata")
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    backends = selected_backends(parser, args.backend)
    if args.build_only is None:
        expected = answers()
        cases = list(dict.fromkeys(args.case or expected))
        for case in cases:
            if case not in expected:
                parser.error(f"unknown workload {case!r}; choose from {', '.join(expected)}")
    selected = styled_source("algorithms", SOURCE / "main.bhop", args.style)
    compiler = args.compiler.resolve()
    env = dict(os.environ, BHOPC_STD=str(ROOT / "lib/std"), BHOPC_RUNTIME=str(ROOT / "runtime"))
    with benchmark_directory("algorithms", args.build_only) as work:
        builds = {"rust": ["rustc", "--edition=2021", "-C", "opt-level=3", str(SOURCE / "main.rs"),
                           "-o", str(work / ("rust" + exe_suffix))]}
        for backend in backends:
            builds[backend] = [str(compiler), "build", str(selected),
                               "--opt=3", f"--backend={backend}", "-o", str(work / (backend + exe_suffix))]
        for command in builds.values():
            subprocess.run(command, check=True, env=env, timeout=300)

        if args.build_only is not None:
            return

        def invoke(case, backend):
            out = subprocess.check_output([work / (backend + exe_suffix), case], text=True, timeout=60, env=env)
            result, ns = map(int, out.split())
            if result != expected[case] or ns <= 0:
                raise ValueError(f"{backend}/{case}: expected {expected[case]}, got {result} in {ns} ns")
            return ns

        samples = {case: {backend: [] for backend in builds} for case in cases}
        cells = [(case, backend) for case in cases for backend in builds]
        for case, backend in cells:
            invoke(case, backend)
        rng = random.Random(args.seed)
        for _ in range(args.repeats):
            rng.shuffle(cells)
            for case, backend in cells:
                samples[case][backend].append(invoke(case, backend))
        if args.json:
            def version(command):
                return subprocess.check_output(command, text=True).strip()
            print(json.dumps({
                "samples_ns": samples, "answers": {k: expected[k] for k in cases},
                "seed": args.seed, "repeats": args.repeats, "platform": platform.platform(),
                "style": args.style, "builds": builds, "compiler_sha256": sha256(compiler),
                "source_sha256": {p.name: sha256(p) for p in (selected, SOURCE / "main.rs")},
                "rustc": version(["rustc", "-vV"]), "cc": version([env.get("CC", "clang" if windows else "cc"), "--version"]),
            }, indent=2))
        else:
            print("Median milliseconds per solve")
            print(f"{'workload':16}" + "".join(f"{name:>11}" for name in builds))
            for case, row in samples.items():
                print(f"{case:16}" + "".join(f"{statistics.median(s)/1e6:11.3f}" for s in row.values()))


if __name__ == "__main__":
    main()
