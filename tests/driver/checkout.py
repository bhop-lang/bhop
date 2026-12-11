#!/usr/bin/env python3
"""Exercise checkout discovery and both build paths outside the repository.

    python3 tests/driver/checkout.py [--compiler PATH]

No environment overrides or libclang are needed. The source is the root
README's quick start; the temporary working directory deliberately has spaces.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path,
                        default=ROOT / "bootstrap/build/bhopc")
    args = parser.parse_args()
    compiler = str(args.compiler.resolve())
    env = os.environ.copy()
    env.pop("BHOPC_RUNTIME", None)
    env.pop("BHOPC_STD", None)
    with tempfile.TemporaryDirectory(prefix="bhop platform ") as directory:
        cwd = Path(directory)
        (cwd / "hello.bhop").write_text(
            'import "std/io";\n'
            'pub fn main() { io.print("hello, world\\n"); }\n',
            encoding="utf-8")

        def run(*command):
            result = subprocess.run(command, cwd=cwd, env=env,
                                    capture_output=True, text=True, timeout=120)
            if result.returncode:
                raise AssertionError(
                    f"{command!r} exited {result.returncode}\n"
                    f"{result.stdout}{result.stderr}")
            return result

        run(compiler, "check", "hello.bhop")
        link = cwd / "compiler link"
        link.symlink_to(compiler)
        run(str(link), "check", "hello.bhop")
        for level in ("debug", "1", "2", "3"):
            for cached in (False, True):
                command = [compiler, "build", "hello.bhop", "-o", "hello",
                           "--opt=" + level]
                if cached:
                    command.append("--cache=" + str(cwd / "build cache"))
                run(*command)
                result = run(str(cwd / "hello"))
                assert result.stdout == "hello, world\n", repr(result.stdout)
                assert not result.stderr, repr(result.stderr)
                if sys.platform == "darwin":
                    debug = cwd / "hello.dSYM/Contents/Resources/DWARF/hello"
                    assert debug.is_file() and debug.stat().st_size, debug
                if cached:
                    # A cache hit restores both artifacts, not just the program.
                    before = (cwd / "hello").read_bytes()
                    if sys.platform == "darwin":
                        debug.unlink()
                    run(*command)
                    assert (cwd / "hello").read_bytes() == before
                    if sys.platform == "darwin":
                        assert debug.is_file() and debug.stat().st_size, debug
                    assert run(str(cwd / "hello")).stdout == "hello, world\n"
    print("PASS: checkout discovery; scratch and cached builds at all opt levels")


if __name__ == "__main__":
    main()
