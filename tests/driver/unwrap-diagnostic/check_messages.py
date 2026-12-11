#!/usr/bin/env python3
"""Developer UX regression, not a conformance message contract.

The .bhop annotations check normative slugs. This separate check tests the
requested explanatory wording while allowing wording variations.
Run: python3 check_messages.py /path/to/bootstrap/build/bhopc
"""
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
compiler = sys.argv[1]

def check_file(name, locations):
    result = subprocess.run([compiler, "check", str(ROOT / name), "--diagnostics=json"],
                            text=True, capture_output=True, timeout=30)
    assert result.returncode == 1, (result.returncode, result.stderr)
    assert result.stdout == "", result.stdout
    records = [json.loads(line) for line in result.stderr.splitlines()]
    assert [(d["severity"], d["slug"], d["line"], d["col"],
             d.get("end_line"), d.get("end_col")) for d in records] == [
        ("error", "unwrap-non-optional", *location) for location in locations], records
    return [d["message"] for d in records]

# Preserve ordinary-value and error-union guidance from the pre-change baseline.
controls = check_file("controls.bhop", [(3, 30, 3, 36), (4, 35, 4, 41)])
assert controls == [
    "`!` unwraps an optional, and `u8` is not one",
    "`!` unwraps an optional, and `u8 ! bool` is not one; reach the value of an error union with `try` or `catch`",
], controls
message, = check_file("callee.bhop", [(5, 5, 5, 14)])
assert "io.print" in message, "diagnostic must identify the written callee: " + message
assert "optional" in message and "!" in message, message
assert re.search(r"before.{0,80}(call|invok)|(?:call|invok).{0,80}after", message, re.I), (
    "diagnostic must explain that ! applies to the function before the call: " + message)
print("unwrap diagnostic wording and locations ok")
