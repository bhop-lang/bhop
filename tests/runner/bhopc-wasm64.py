#!/usr/bin/env python3
"""A compiler command for tests/run.py that builds for wasm64-web.

    python3 tests/run.py --compiler tests/runner/bhopc-wasm64.py [paths...]

It passes its arguments to $BHOPC (default build/bhopc) with the target added.
The "executable" it leaves behind starts the module under Node.
"""

import os
import shlex
import stat
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# Deep recursion needs both: V8 gives a wasm stack the smaller one.
STACK = ["--stack-size=131072", "--wasm-stack-switching-stack-size=131072"]


def main():
    args = sys.argv[1:]
    cmd = [os.environ.get("BHOPC", os.path.join(ROOT, "build", "bhopc"))] + args
    output = args[args.index("-o") + 1] if "-o" in args[:-1] else None
    if not args or args[0] != "build" or output is None:
        os.execv(cmd[0], cmd)
    cmd[cmd.index("-o") + 1] = output + ".wasm"
    cmd.insert(2, "--target=wasm64-web")
    status = subprocess.run(cmd).returncode
    if status == 0:
        node = os.environ.get("NODE", "node")
        runner = os.path.join(ROOT, "web", "run-node.mjs")
        with open(output, "w") as f:
            f.write("#!/bin/sh\nexec %s \"$@\"\n" % shlex.join([node] + STACK + [runner, os.path.abspath(output) + ".wasm"]))
        os.chmod(output, os.stat(output).st_mode | stat.S_IXUSR)
    return status if status >= 0 else 128 - status


if __name__ == "__main__":
    sys.exit(main())
