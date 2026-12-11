#!/usr/bin/env python3
"""Ensure std cannot revive the removed borrowed-string intrinsic.

    python3 tests/driver/str-view-removed.py [--compiler PATH]

The compiler reserves `builtin` for standard-library code. A user-module
rejection would therefore not prove the intrinsic was removed. This test
copies std, first checks that copy unmodified, then injects a private
prelude function that attempts the old call, with and without `unsafe`.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path,
                        default=ROOT / "bootstrap/build/bhopc")
    args = parser.parse_args()
    compiler = str(args.compiler.resolve())
    with tempfile.TemporaryDirectory(prefix="bhop removed intrinsic ") as directory:
        cwd = Path(directory)
        std = cwd / "std"
        shutil.copytree(ROOT / "lib/std", std)
        env = os.environ.copy()
        env["BHOPC_STD"] = str(std)
        (cwd / "main.bhop").write_text("pub fn main() {}\n", encoding="utf-8")

        def check():
            return subprocess.run(
                [compiler, "check", "main.bhop", "--diagnostics=json"],
                cwd=cwd, env=env, capture_output=True, text=True, timeout=60)

        baseline = check()
        assert baseline.returncode == 0, (
            "Unmodified temporary std must check successfully:\n"
            + baseline.stdout + baseline.stderr)

        probe = std / "prelude/removed_str_view_probe.bhop"
        for unsafe in (False, True):
            call = "return builtin.str_view(b);"
            body = "unsafe { " + call + " }" if unsafe else call
            probe.write_text(
                "fn removed_str_view_probe(b: []u8) str { " + body + " }\n",
                encoding="utf-8")
            result = check()
            assert result.returncode == 1, (
                f"Removed intrinsic accepted (unsafe={unsafe}):\n"
                + result.stdout + result.stderr)
            records = [json.loads(line) for line in result.stderr.splitlines()]
            assert any(record.get("severity") == "error"
                       and Path(record.get("file", "")).name == probe.name
                       and record.get("line") == 1
                       for record in records), result.stderr
    print("PASS: std cannot call str_view, including inside unsafe")


if __name__ == "__main__":
    main()
