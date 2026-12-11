#!/usr/bin/env python3
"""A scripted stand-in for bhopc, used to test tests/run.py.

It implements the command line of docs/test-contract.md section 1, but
instead of compiling it replays a script kept next to the test: for
`x.bhop` (or a directory test `x/`) the script is `x.fake.json`:

    {
      "check": {"diagnostics": [...], "exit": N},
      "parse": {"diagnostics": [...]},
      "build": {"diagnostics": [...],
                "program": {"stdout": "...", "stderr": "...",
                            "exit": 0, "sleep": 0, "memory": 0}}
    }

"check" answers `bhopc check`, "parse" answers `bhopc check
--stop-after=parse`, and "build" answers `bhopc build`. A "build" with
"sanitize" ("none", "address" for `--sanitize`, or "thread" for
`--sanitize=thread`) answers only a build in that mode, and one with "opt"
(a level, or "none" when `--opt` is not given) only a build at that level.
An invocation the script leaves out is answered as an internal compiler
error (exit 2), so a runner that picks the wrong mode fails the test
instead of passing it by luck.

A diagnostic is {"severity", "slug", "line", "col"?, "file"?, "end_line"?,
"end_col"?, "message"?}; "file" is the file's path inside a directory test,
and the range fields are written as given, valid or not. A "fatal" record
(a tool failure) may leave out "line", and then has no location. "exit"
defaults to 1 when an error is reported and 0 otherwise.

`build` writes a real executable that fills "memory" MiB, sleeps, then
writes "stdout" and "stderr" and exits with "exit", so the runner
genuinely runs a program. In
"stderr", `{path}` stands for the path given to the compiler, which is what
panic locations are reported against.
"""

import json
import os
import stat
import sys

USAGE = ("usage: fake_bhopc.py check <path> [--diagnostics=json] "
         "[--stop-after=parse]\n"
         "       fake_bhopc.py build <path> -o <executable> "
         "[--diagnostics=json] [--sanitize | --sanitize=thread] "
         "[--opt=<level>]\n")

PROGRAM = '''#!%(python)s
import json, os, sys, time
spec = json.loads(%(spec)r)
if len(sys.argv) > 1:
    # The contract runs programs with no arguments.
    os.write(1, b"fake program: unexpected arguments\\n")
    sys.exit(2)
# Written bytes, so that they are resident (max-memory, section 3).
ballast = b"\x01" * (spec.get("memory", 0) << 20)
time.sleep(spec.get("sleep", 0))
os.write(1, spec.get("stdout", "").encode())
os.write(2, spec.get("stderr", "").encode())
sys.exit(spec.get("exit", 0))
'''


def fail(msg):
    sys.stderr.write("fake_bhopc: %s\n" % msg)
    sys.exit(2)


def parse_args(argv):
    if not argv or argv[0] not in ("check", "build"):
        sys.stderr.write(USAGE)
        sys.exit(2)
    opts = {"command": argv[0], "path": None, "json": False,
            "parse_only": False, "output": None, "sanitize": "none",
            "opt": "none"}
    rest = argv[1:]
    i = 0
    while i < len(rest):
        a = rest[i]
        if a == "--diagnostics=json":
            opts["json"] = True
        elif a == "--stop-after=parse" and opts["command"] == "check":
            opts["parse_only"] = True
        elif a == "--sanitize" and opts["command"] == "build":
            opts["sanitize"] = "address"
        elif a == "--sanitize=thread" and opts["command"] == "build":
            opts["sanitize"] = "thread"
        elif a in ("--opt=1", "--opt=2", "--opt=3", "--opt=debug") \
                and opts["command"] == "build":
            opts["opt"] = a[len("--opt="):]
        elif a == "-o" and opts["command"] == "build" and i + 1 < len(rest):
            i += 1
            opts["output"] = rest[i]
        elif not a.startswith("-") and opts["path"] is None:
            opts["path"] = a
        else:
            sys.stderr.write(USAGE)
            sys.exit(2)
        i += 1
    if opts["path"] is None or (opts["command"] == "build"
                                and opts["output"] is None):
        sys.stderr.write(USAGE)
        sys.exit(2)
    return opts


def load_script(path):
    base = path.rstrip("/" + os.sep)
    if base.endswith(".bhop"):
        base = base[:-len(".bhop")]
    script = base + ".fake.json"
    try:
        with open(script, encoding="utf-8") as f:
            return json.load(f)
    except OSError:
        fail("no script %s for %s" % (script, path))


def report(diags, path, as_json):
    for d in diags:
        file = os.path.join(path, d["file"]) if "file" in d else path
        msg = "scripted %s" % d["slug"]
        if as_json:
            obj = {"severity": d["severity"], "slug": d["slug"]}
            if "line" in d:
                obj.update(file=file, line=d["line"], col=d.get("col", 1))
            for k in ("end_line", "end_col"):
                if k in d:
                    obj[k] = d[k]
            obj["message"] = d.get("message", msg)
            line = json.dumps(obj)
        else:
            line = "%s:%d:%d: %s[%s]: %s" % (file, d["line"], d.get("col", 1),
                                             d["severity"], d["slug"], msg)
        sys.stderr.write(line + "\n")


def main():
    opts = parse_args(sys.argv[1:])
    script = load_script(opts["path"])
    key = "parse" if opts["parse_only"] else opts["command"]
    if key not in script:
        fail("the test does not script `bhopc %s`; "
             "the runner chose the wrong mode" % key)
    step = script[key]
    wanted = step.get("sanitize")
    if wanted is not None and wanted != opts["sanitize"]:
        fail("the test scripts a build with sanitizer %s, but the runner "
             "asked for %s" % (wanted, opts["sanitize"]))
    wanted = step.get("opt")
    if wanted is not None and wanted != opts["opt"]:
        fail("the test scripts a build at --opt=%s, but the runner asked "
             "for %s" % (wanted, opts["opt"]))
    diags = step.get("diagnostics", [])
    report(diags, opts["path"], opts["json"])
    errors = any(d["severity"] == "error" for d in diags)
    status = step.get("exit", 1 if errors else 0)
    if opts["command"] == "build" and status == 0:
        spec = dict(step.get("program", {}))
        spec["stderr"] = spec.get("stderr", "").replace("{path}", opts["path"])
        with open(opts["output"], "w", encoding="utf-8") as f:
            f.write(PROGRAM % {"python": sys.executable,
                               "spec": json.dumps(spec)})
        mode = os.stat(opts["output"]).st_mode
        os.chmod(opts["output"],
                 mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    sys.exit(status)


if __name__ == "__main__":
    main()
