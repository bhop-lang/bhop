#!/usr/bin/env python3
"""Compile and run host-independent ELF/Mach-O assembly-rewriter unit fixtures.

    python3 tests/driver/dbgmap.py [--cc clang] [--sanitize]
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
    with tempfile.TemporaryDirectory(prefix="bhop dbgmap unit ") as directory:
        binary = Path(directory) / ("dbgmap.exe" if os.name == "nt" else "dbgmap")
        flags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-g"]
        if os.name == "nt":
            flags.append("-D_CRT_SECURE_NO_WARNINGS")
        if args.sanitize:
            flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        cc = [args.cc] if Path(args.cc).is_file() else shlex.split(args.cc)
        subprocess.run(cc + flags + [
            "-I" + str(ROOT / "bootstrap/src"),
            str(ROOT / "tests/driver/dbgmap.c"),
            str(ROOT / "bootstrap/src/dbgmap.c"), "-o", str(binary)],
            check=True, timeout=120)
        subprocess.run([str(binary)], check=True, timeout=60)


if __name__ == "__main__":
    main()
