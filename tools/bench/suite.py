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
    root = Path(__file__).resolve().parents[2]
    self_hosted = root / "build" / ("bhopc.exe" if sys.platform == "win32" else "bhopc")
    has_compiler_arg = any(a == "--compiler" or a.startswith("--compiler=") for a in args.options)
    if "--backend=auto" in args.options:
        args.options[args.options.index("--backend=auto")] = "--backend=native"
    if not has_compiler_arg:
        args.options = ["--compiler", str(self_hosted), *args.options]
    for script in runners:
        runner = Path(__file__).with_name(script)
        status = subprocess.call([sys.executable, runner, *args.options])
        if status:
            sys.exit(status)
