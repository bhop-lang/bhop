#!/usr/bin/env python3
"""Independent developer UX tests; not conformance wording requirements.
Run: python3 check_messages.py /path/to/bhopc
No builds: invokes only check --stop-after=parse --diagnostics=json.
"""
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
compiler = sys.argv[1]

def parse(name):
    p = subprocess.run([compiler, "check", str(ROOT / name),
                        "--stop-after=parse", "--diagnostics=json"],
                       text=True, capture_output=True, timeout=30)
    assert not p.stdout, (name, p.stdout)
    return p, [json.loads(line) for line in p.stderr.splitlines()]

for case in json.loads((ROOT / "cases.json").read_text()):
    p, ds = parse(case["file"])
    assert p.returncode == 1, (case, p.returncode, p.stderr)
    # Test the primary parse failure; do not freeze parser recovery cascades.
    d = ds[0]
    assert (d["severity"], d["slug"], d["line"], d["col"]) == (
        "error", "syntax-error", case["line"], case["col"]), (case, ds)
    message = d["message"]
    generic_hint = re.search(r"(?:generic|type)[ -]+arguments?", message, re.I)
    if case["hint"]:
        assert generic_hint, (case, "must identify type arguments", message)
        assert "square bracket" in message.lower(), (case, message)
        assert case["hint"] in message, (case, "must show replacement bracket", message)
        assert re.search(r"use|replace|instead|expected|write", message, re.I), (case, message)
    else:
        assert not generic_hint, (case, "unrelated delimiter error got generic hint", message)

p, ds = parse("valid-controls.bhop")
assert p.returncode == 0 and not ds, (p.returncode, ds)
print("generic bracket diagnostic UX checks passed")
