#!/usr/bin/env python3
"""Checks the leak report of BHOP_REPORT_LEAKS (docs/test-contract.md,
section 2.5).

    python3 tests/leaks/run.py [--compiler PATH] [--sanitize]

Each tests/leaks/<name>.bhop has the directive `// expect-leaks: N`, and
optionally `// expect-exit: N` and `// detect-leaks: 1`. The program is
built, run with BHOP_REPORT_LEAKS=1, and passes when its exit status is
as expected and the last line of standard error is `leak: N counted objects
alive at exit`, or, for N = 0, when no line of standard error starts with
`leak:`. With --sanitize, programs leak on purpose and run with
LeakSanitizer off, except those with `// detect-leaks: 1`, which must free
everything: they run with it on, so a leak fails them. The report is a
debugging aid, not a rule of the language, so these programs are not
conformance tests.
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
DEFAULT_COMPILER = os.path.join(ROOT, "bootstrap", "build", "bhopc")
DIRECTIVE = re.compile(r"^// (expect-leaks|expect-exit|detect-leaks): *(\d+) *$")
RUN_TIMEOUT = 10
COMPILE_TIMEOUT = 60


def directives(path):
    found = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            m = DIRECTIVE.match(line.rstrip("\n"))
            if m:
                found[m.group(1)] = int(m.group(2))
    return found


def check(path, compiler, sanitize, workdir):
    d = directives(path)
    if "expect-leaks" not in d:
        return "no // expect-leaks: directive"
    leaks, status = d["expect-leaks"], d.get("expect-exit", 0)
    exe = os.path.join(workdir, os.path.basename(path)[:-4])
    cmd = [compiler, "build", path, "-o", exe]
    if sanitize:
        cmd.append("--sanitize")
    try:
        b = subprocess.run(cmd, capture_output=True, text=True,
                           timeout=COMPILE_TIMEOUT)
    except subprocess.TimeoutExpired:
        return "bhopc build timed out"
    if b.returncode != 0:
        return "bhopc build exited %d: %s" % (b.returncode, b.stderr.strip())
    env = dict(os.environ, BHOP_REPORT_LEAKS="1")
    if sanitize:
        # Most of these programs leak on purpose; those marked
        # `// detect-leaks: 1` must not leak at all.
        lsan = "detect_leaks=1" if d.get("detect-leaks") == 1 else "detect_leaks=0"
        opts = env.get("ASAN_OPTIONS", "")
        env["ASAN_OPTIONS"] = (opts + ":" if opts else "") + lsan
    try:
        r = subprocess.run([exe], capture_output=True, env=env,
                           stdin=subprocess.DEVNULL, timeout=RUN_TIMEOUT)
    except subprocess.TimeoutExpired:
        return "program killed after %d seconds" % RUN_TIMEOUT
    problems = []
    if r.returncode != status:
        problems.append("exit status %d, expected %d" % (r.returncode, status))
    lines = r.stderr.decode("utf-8", "replace").splitlines()
    if leaks == 0:
        bad = [l for l in lines if l.startswith("leak:")]
        if bad:
            problems.append("unexpected %r" % bad[0])
    else:
        want = "leak: %d counted objects alive at exit" % leaks
        got = lines[-1] if lines else None
        if got != want:
            problems.append("last line of stderr %r, expected %r" % (got, want))
    return "; ".join(problems) or None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", default=DEFAULT_COMPILER)
    ap.add_argument("--sanitize", action="store_true")
    a = ap.parse_args()
    tests = sorted(f for f in os.listdir(HERE) if f.endswith(".bhop"))
    failed = 0
    with tempfile.TemporaryDirectory(prefix="bhop-leaks-") as w:
        for t in tests:
            why = check(os.path.join(HERE, t), a.compiler, a.sanitize, w)
            if why:
                failed += 1
                print("FAIL %s: %s" % (t, why))
    print("%d passed, %d failed" % (len(tests) - failed, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
