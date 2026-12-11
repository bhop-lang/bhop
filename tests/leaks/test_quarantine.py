#!/usr/bin/env python3
"""Verify containment quarantine roots without disabling genuine leak detection.

Run: python3 tests/leaks/test_quarantine.py
The native control uses the same runtime abandonment entry point as frame glue.
The conformance suite separately exercises its stopped-task ownership boundary.
"""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def main():
    if sys.platform == "darwin":
        print("SKIP: Apple AddressSanitizer has no LeakSanitizer")
        return 125
    with tempfile.TemporaryDirectory(prefix="bhop-quarantine-") as tmp:
        exe = Path(tmp) / "control"
        command = shlex.split(os.environ.get("CC", "cc")) + [
            "-std=c11", "-O1", "-g", "-fsanitize=address,undefined",
            "-fno-omit-frame-pointer", "-DBHOP_RT_NO_MAIN", "-I" + str(ROOT / "runtime"),
            str(ROOT / "tests/leaks/quarantine-control.c"),
            str(ROOT / "runtime/bhop_rt.c"), "-pthread", "-lm", "-latomic", "-o", str(exe),
        ]
        subprocess.run(command, check=True, timeout=90)
        env = dict(os.environ)
        opts = env.get("ASAN_OPTIONS", "")
        env["ASAN_OPTIONS"] = (opts + ":" if opts else "") + "detect_leaks=1"
        retained = subprocess.run([str(exe)], env=env, capture_output=True, text=True, timeout=15)
        if retained.returncode or retained.stderr:
            raise AssertionError("quarantine control failed: " + retained.stderr)
        lost = subprocess.run([str(exe), "lost"], env=env, capture_output=True, text=True, timeout=15)
        if not lost.returncode or "73 byte(s) leaked in 1 allocation(s)" not in lost.stderr:
            raise AssertionError("genuine leak was not detected: " + lost.stderr)
        print("PASS: abandoned root retained; unrelated 73-byte leak still detected")
    return 0


if __name__ == "__main__":
    sys.exit(main())
