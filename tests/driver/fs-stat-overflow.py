#!/usr/bin/env python3
"""Check filesystem timestamp conversion at the POSIX syscall boundary.

    python3 tests/driver/fs-stat-overflow.py [--cc clang] [--sanitize]
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="bhop fs stat ") as directory:
        binary = Path(directory) / "fs-stat-overflow"
        flags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-g"]
        if args.sanitize:
            flags += ["-fsanitize=undefined", "-fno-sanitize-recover=all"]
        subprocess.run(shlex.split(args.cc) + flags + [
            str(ROOT / "tests/driver/fs-stat-overflow.c"), "-o", str(binary)],
            check=True, timeout=120)
        subprocess.run([str(binary)], check=True, timeout=60)


if __name__ == "__main__":
    main()
