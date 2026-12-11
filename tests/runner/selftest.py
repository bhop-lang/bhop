#!/usr/bin/env python3
"""Tests the conformance runner tests/run.py against docs/test-contract.md.

Each entry of cases/verdicts.json runs

    python3 tests/run.py <case> --compiler tests/runner/fake_bhopc.py [args]

where fake_bhopc.py replays the compiler behavior scripted next to the test.
An entry with "runner": "build" runs tests/build/run.py on a scenario
instead, with fake_build_bhopc.py, which replays the fake.json of each
step's program tree.
A "pass" verdict requires the runner to exit 0. A "fail" verdict requires a
nonzero exit and an output line that names the failing test (the case, or
"failing" inside it) together with every item of "reason": a number must
appear as a whole number, a word as a case-insensitive substring, and a list
means any one of its items. The reasons ask only for what section 4 says a
failure line carries, so any faithful runner wording passes.

Exits 0 only if the runner gave every verdict expected.
"""

import json
import os
import re
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
RUNNER = os.path.join("tests", "run.py")
FAKE = os.path.join("tests", "runner", "fake_bhopc.py")
# Entries with "runner": "build" test the build test runner (contract
# section 7) with a fake compiler that keeps a cache and writes a log.
BUILD_RUNNER = os.path.join("tests", "build", "run.py")
BUILD_FAKE = os.path.join("tests", "runner", "fake_build_bhopc.py")
CASES = os.path.join("tests", "runner", "cases")

# The timeout cases need the runner's 10 seconds; anything far beyond that
# means the runner itself hangs.
RUNNER_TIMEOUT = 60


def mentions(line, item):
    if isinstance(item, list):
        return any(mentions(line, i) for i in item)
    if item.isdigit():
        return re.search(r"(?<!\d)%s(?!\d)" % item, line) is not None
    return item.lower() in line.lower()


def test_name(path):
    name = os.path.basename(path.rstrip("/"))
    return name[:-len(".bhop")] if name.endswith(".bhop") else name


def judge(entry, proc):
    """Returns None if the runner's verdict is the expected one, else why not."""
    out = proc.stdout + proc.stderr
    if "Traceback (most recent call last)" in out:
        return "the runner crashed:\n" + out
    if entry["verdict"] == "pass":
        if proc.returncode != 0:
            return "expected the test to pass, runner exited %d:\n%s" % (
                proc.returncode, out)
        return None
    if proc.returncode == 0:
        return "expected the test to fail, runner exited 0:\n" + out
    name = test_name(entry.get("failing", entry["case"]))
    reason = entry.get("reason", [])
    for line in out.splitlines():
        if name in line and all(mentions(line, r) for r in reason):
            return None
    return ("expected a line naming %s and mentioning %s; runner printed:\n%s"
            % (name, reason, out))


def run(entry):
    if entry.get("runner") == "build":
        runner, fake = BUILD_RUNNER, BUILD_FAKE
    else:
        runner, fake = RUNNER, FAKE
    cmd = [sys.executable, runner, os.path.join(CASES, entry["case"]),
           "--compiler", fake] + entry.get("args", [])
    start = time.monotonic()
    try:
        proc = subprocess.run(cmd, cwd=ROOT, stdin=subprocess.DEVNULL,
                              capture_output=True, text=True,
                              timeout=RUNNER_TIMEOUT)
    except subprocess.TimeoutExpired:
        return "the runner did not finish in %d seconds" % RUNNER_TIMEOUT, 0
    return judge(entry, proc), time.monotonic() - start


def describe(entry):
    return " ".join([entry["case"]] + entry.get("args", []))


def main():
    if not os.path.exists(os.path.join(ROOT, RUNNER)):
        print("selftest: %s does not exist yet, so no case can run" % RUNNER)
        return 1
    with open(os.path.join(ROOT, CASES, "verdicts.json"),
              encoding="utf-8") as f:
        entries = json.load(f)
    for e in entries:
        if not os.path.exists(os.path.join(ROOT, CASES, e["case"])):
            print("selftest: verdicts.json names a missing case %s" % e["case"])
            return 1
    with ThreadPoolExecutor(max_workers=8) as pool:
        results = list(pool.map(run, entries))
    bad = 0
    for entry, (problem, secs) in zip(entries, results):
        if problem is None:
            print("ok        %-45s %5.1fs" % (describe(entry), secs))
        else:
            bad += 1
            print("MISMATCH  %s (%s): %s" % (describe(entry), entry["cites"],
                                             problem.rstrip()))
            print("          this case catches "
                  + entry["catches"])
    print("\n%d of %d runner cases gave the expected verdict"
          % (len(entries) - bad, len(entries)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
