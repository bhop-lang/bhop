"""Run a comparison family, forwarding its workload-specific options."""
import argparse
from fnmatch import fnmatchcase
from pathlib import Path
import platform
import subprocess
import sys

RUNNERS = {
    "algorithms": "algorithm_compare.py",
    "bfs": "bfs_compare.py",
    "digest": "digest_compare.py",
    "graph": "graph_compare.py",
    "json": "json_compare.py",
    "regex": "re_compare.py",
    "kv": "kv_compare.py",
}

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("family", metavar="FAMILY",
                        help="family name or glob (algorithms, bfs, digest, graph, json, regex, kv)")
    parser.add_argument("options", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    runners = [script for name, script in RUNNERS.items() if fnmatchcase(name, args.family)]
    if not runners:
        parser.error(f"no benchmark families matching {args.family!r}")
    if "--backend=auto" in args.options:
        host = (sys.platform, platform.machine().lower())
        both = host in {("darwin", "arm64"), ("linux", "aarch64"), ("linux", "x86_64")}
        backend = "both" if both else "c"
        if host == ("win32", "arm64"):
            backend = "native"
        args.options[args.options.index("--backend=auto")] = "--backend=" + backend
    for script in runners:
        runner = Path(__file__).with_name(script)
        status = subprocess.call([sys.executable, runner, *args.options])
        if status:
            sys.exit(status)
