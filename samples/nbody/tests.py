#!/usr/bin/env python3
"""Generates and checks nbody's tests (samples/nbody/BRIEF.md).

    python3 tests.py gen            rewrites tests/ from the cases below and reference.py
    python3 tests.py check CMD...   runs CMD (e.g. ./nbody) on every test
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TESTS = os.path.join(HERE, "tests")

CASES = {
    "two": ["2", "1000", "100", "1"],
    "five": ["5", "2000", "250", "42"],
    "no-steps": ["3", "0", "1", "7"],
    "uneven": ["16", "50", "20", "2026"],
    "hundreds": ["300", "20", "5", "9"],
    "max-seed": ["4", "10", "10", "18446744073709551615"],
    "zero-seed": ["2", "3", "1", "0"],
    "blocks": ["1100", "2", "1", "77"],
    "scale": ["4500", "5", "1", "12345"],
    "usage": [],
    "usage-extra": ["2", "1", "1", "1", "1"],
    "one-body": ["1", "10", "1", "1"],
    "bad-steps": ["2", "ten", "1", "1"],
    "signed": ["2", "+10", "1", "1"],
    "every-zero": ["2", "10", "0", "1"],
    "seed-too-big": ["2", "10", "1", "18446744073709551616"],
    "first-bad-wins": ["0", "x", "0", "-1"],
}


def run(cmd, args):
    p = subprocess.run(cmd + args, capture_output=True)
    return p.stdout, p.stderr, p.returncode


def gen():
    ref = [sys.executable, os.path.join(HERE, "reference.py")]
    os.makedirs(TESTS, exist_ok=True)
    want = {f"{n}.{e}" for n in CASES for e in ("args", "stdout", "stderr", "status")}
    stale = sorted(set(os.listdir(TESTS)) - want)
    if stale:
        sys.exit(f"tests/ holds files no case makes; delete them first: {', '.join(stale)}")
    for name, args in CASES.items():
        out, err, status = run(ref, args)
        if len(out) < 100_000:
            assert run(ref, args) == (out, err, status), name
        base = os.path.join(TESTS, name)
        for ext, b in (("args", "".join(a + "\n" for a in args).encode()), ("stdout", out),
                       ("stderr", err), ("status", f"{status}\n".encode())):
            with open(f"{base}.{ext}", "wb") as f:
                f.write(b)
        print(f"{name}: status {status}")


def check(cmd):
    names = sorted(n[:-5] for n in os.listdir(TESTS) if n.endswith(".args"))
    failed = 0
    for name in names:
        base = os.path.join(TESTS, name)
        args = open(base + ".args").read().split("\n")[:-1]
        out, err, status = run(cmd, args)
        problems = []
        if out != open(base + ".stdout", "rb").read():
            problems.append("stdout")
        if err != open(base + ".stderr", "rb").read():
            problems.append("stderr")
        if f"{status}\n" != open(base + ".status").read():
            problems.append(f"status {status}")
        print(f"{name}: {'ok' if not problems else 'FAIL ' + ', '.join(problems)}")
        failed += bool(problems)
    print(f"{len(names) - failed} of {len(names)} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    if sys.argv[1:2] == ["gen"]:
        gen()
    elif sys.argv[1:2] == ["check"] and len(sys.argv) > 2:
        check(sys.argv[2:])
    else:
        sys.exit(__doc__)
