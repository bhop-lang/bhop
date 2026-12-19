#!/usr/bin/env python3
"""Build and run package contracts from an isolated application root."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, default=ROOT / "bootstrap/build/bhopc")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--local-copy", action="store_true", help="test an application-local package override")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="bhop-datetime-tests-") as directory:
        work = Path(directory)
        if args.local_copy:
            shutil.copytree(ROOT / "pkg/datetime", work / "pkg/datetime")
        shutil.copyfile(Path(__file__).with_name("main.bhop"), work / "main.bhop")
        for level in ("debug", "3"):
            command = [str(args.compiler.resolve()), "build", "main.bhop", "--opt=" + level, "-o", str(work / "checks")]
            if args.sanitize:
                command.append("--sanitize")
            # A source-tree compiler has no embedded bundle in the temporary cwd.
            env = os.environ.copy()
            env.setdefault('BHOPC_STD', str(ROOT / 'lib/std'))
            subprocess.run(command, cwd=work, env=env, check=True, timeout=180)
            subprocess.run([str(work / "checks")], cwd=work, check=True, timeout=30)
            print("PASS datetime contracts opt=" + level, flush=True)

if __name__ == "__main__":
    main()
