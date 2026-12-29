#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Run the conformance tests on wasm64-web under Node, against a list of known failures.

    python3 tests/wasm/conformance.py [--compiler build/bhopc] [--opt 3] [--jobs N] [paths...]

known-failures.txt lists the tests that the target cannot pass, such as those
that link C sources or start processes. A test that fails and is not listed is
an error, and so is a listed one that passes.
"""

import argparse
import os
import re
import shlex
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
KNOWN = Path(__file__).resolve().parent / "known-failures.txt"


def known_failures():
    lines = (line.split("#")[0].strip() for line in KNOWN.read_text(encoding="utf-8").splitlines())
    return {line for line in lines if line}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--compiler", type=Path, default=ROOT / "build" / "bhopc")
    ap.add_argument("--opt", default="3")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    ap.add_argument("--pattern", default="*")
    ap.add_argument("paths", nargs="*")
    args = ap.parse_args()
    cmd = [sys.executable, "tests/run.py", "--compiler", "tests/runner/bhopc-wasm64.py", "--opt", args.opt,
           "--jobs", str(args.jobs), "--pattern", args.pattern, "--"] + args.paths
    print(shlex.join(cmd), flush=True)
    env = dict(os.environ, BHOPC=str(args.compiler.resolve()))
    run = subprocess.run(cmd, cwd=ROOT, env=env, stdout=subprocess.PIPE, text=True, errors="replace")
    failed = set(re.findall(r"^FAIL  (\S+?):", run.stdout, re.MULTILINE))
    if run.returncode != 0 and not failed:
        sys.stdout.write(run.stdout)
        return run.returncode
    known = known_failures()
    unexpected = failed - known
    # Only a full run shows which listed tests now pass.
    fixed = known - failed if not args.paths and args.pattern == "*" else set()
    if unexpected:
        sys.stdout.write(run.stdout)
        print("\nnot in known-failures.txt:", *sorted(unexpected), sep="\n  ")
    else:
        print((run.stdout.strip().splitlines() or ["no output"])[-1])
    if fixed:
        print("\nlisted in known-failures.txt but passing:", *sorted(fixed), sep="\n  ")
    print("%d known failures, %d unexpected" % (len(failed & known), len(unexpected)))
    return 1 if unexpected or fixed else 0


if __name__ == "__main__":
    sys.exit(main())
