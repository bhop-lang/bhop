#!/usr/bin/env python3
"""A scripted stand-in for bhopc with a build cache, used to test
tests/build/run.py.

It accepts the command line of docs/test-contract.md sections 1 and 7, and
replays a script that is part of the program tree: `<path>/fake.json`.
Since a scenario step may replace that file, each step scripts its own
behavior:

    {
      "check": {...}, "build": {...}
    }

where each command's entry may hold:

    "diagnostics": [...]   as in fake_bhopc.py; "file" is relative to <path>
    "exit": N              default 1 with an error, else 0
    "log": [...]           the build log events when the cache was used
                           before
    "clean_log": [...]     the events when the cache is empty (default: "log")
    "clean_diagnostics"    replaces "diagnostics" when the cache is empty
    "log_text": "..."      written to the log instead of the events
    "program": {...}       as in fake_bhopc.py
    "exe_depends_on_dir"   the executable embeds the absolute working
                           directory, so builds in two directories differ
    "reject_cache_flag"    behaves like a compiler without the flags: prints
                           its usage and exits 2
    "no_log"               writes no build log
    "absent": [...]        files of the tree that must not exist (a file
                           that does is an internal error, exit 2)

An invocation the script leaves out is answered as an internal compiler
error (exit 2). The fake keeps a file in the cache directory, so it knows
whether the cache is empty.
"""

import json
import os
import stat
import sys

USAGE = ("usage: fake_build_bhopc.py check <path> [--diagnostics=json] "
         "[--cache=<dir>] [--build-log=<file>]\n"
         "       fake_build_bhopc.py build <path> -o <executable> "
         "[--diagnostics=json] [--cache=<dir>] [--build-log=<file>]\n")

PROGRAM = '''#!%(python)s
# %(salt)s
import json, os, sys
spec = json.loads(%(spec)r)
if len(sys.argv) > 1:
    os.write(1, b"fake program: unexpected arguments\\n")
    sys.exit(2)
os.write(1, spec.get("stdout", "").encode())
os.write(2, spec.get("stderr", "").encode())
sys.exit(spec.get("exit", 0))
'''


def usage():
    sys.stderr.write(USAGE)
    sys.exit(2)


def parse_args(argv):
    if not argv or argv[0] not in ("check", "build"):
        usage()
    opts = {"command": argv[0], "path": None, "json": False, "output": None,
            "cache": None, "log": None}
    rest = argv[1:]
    i = 0
    while i < len(rest):
        a = rest[i]
        if a == "--diagnostics=json":
            opts["json"] = True
        elif a.startswith("--cache="):
            opts["cache"] = a[len("--cache="):]
        elif a.startswith("--build-log="):
            opts["log"] = a[len("--build-log="):]
        elif a == "-o" and opts["command"] == "build" and i + 1 < len(rest):
            i += 1
            opts["output"] = rest[i]
        elif not a.startswith("-") and opts["path"] is None:
            opts["path"] = a
        else:
            usage()
        i += 1
    if opts["path"] is None or (opts["command"] == "build"
                                and opts["output"] is None):
        usage()
    return opts


def report(diags, path, as_json):
    for d in diags:
        file = os.path.join(path, d["file"]) if "file" in d else path
        msg = "scripted %s" % d["slug"]
        if as_json:
            line = json.dumps({"severity": d["severity"], "slug": d["slug"],
                               "file": file, "line": d["line"],
                               "col": d.get("col", 1),
                               "message": d.get("message", msg)})
        else:
            line = "%s:%d:%d: %s[%s]: %s" % (file, d["line"], d.get("col", 1),
                                             d["severity"], d["slug"], msg)
        sys.stderr.write(line + "\n")


def main():
    opts = parse_args(sys.argv[1:])
    try:
        with open(os.path.join(opts["path"], "fake.json"),
                  encoding="utf-8") as f:
            script = json.load(f)
    except OSError:
        sys.stderr.write("fake_build_bhopc: no fake.json in %s\n"
                         % opts["path"])
        sys.exit(2)
    if opts["command"] not in script:
        sys.stderr.write("fake_build_bhopc: the step does not script `%s`\n"
                         % opts["command"])
        sys.exit(2)
    step = script[opts["command"]]
    if step.get("reject_cache_flag") and (opts["cache"] or opts["log"]):
        sys.stderr.write("bhopc: unknown option: --cache=%s\n" % opts["cache"])
        usage()

    for p in step.get("absent", []):
        if os.path.exists(os.path.join(opts["path"], p)):
            sys.stderr.write("fake_build_bhopc: %s should be gone\n" % p)
            sys.exit(2)

    empty = True
    if opts["cache"] is not None:
        os.makedirs(opts["cache"], exist_ok=True)
        marker = os.path.join(opts["cache"], "runs")
        empty = not os.path.exists(marker)
        with open(marker, "a") as f:
            f.write("run\n")

    diags = step.get("diagnostics", [])
    if empty and "clean_diagnostics" in step:
        diags = step["clean_diagnostics"]
    report(diags, opts["path"], opts["json"])

    if opts["log"] is not None and not step.get("no_log"):
        events = step.get("log", [])
        if empty and "clean_log" in step:
            events = step["clean_log"]
        with open(opts["log"], "w", encoding="utf-8") as f:
            if "log_text" in step:
                f.write(step["log_text"])
            else:
                for e in events:
                    f.write(json.dumps(e) + "\n")

    errors = any(d["severity"] == "error" for d in diags)
    status = step.get("exit", 1 if errors else 0)
    if opts["command"] == "build" and status == 0:
        spec = dict(step.get("program", {}))
        spec["stderr"] = spec.get("stderr", "").replace("{path}", opts["path"])
        salt = os.getcwd() if step.get("exe_depends_on_dir") else "fixed"
        with open(opts["output"], "w", encoding="utf-8") as f:
            f.write(PROGRAM % {"python": sys.executable, "salt": salt,
                               "spec": json.dumps(spec)})
        mode = os.stat(opts["output"]).st_mode
        os.chmod(opts["output"],
                 mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    sys.exit(status)


if __name__ == "__main__":
    main()
