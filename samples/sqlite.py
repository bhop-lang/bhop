#!/usr/bin/env python3
"""Build/run the SQLite sample; --check verifies its deterministic output."""
import argparse
import difflib
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def sqlite_config(env):
    if not shutil.which("pkg-config"):
        raise RuntimeError("install pkg-config and SQLite development headers/library first")
    probe = ["pkg-config", "--exists", "sqlite3"]
    if subprocess.run(probe, env=env).returncode != 0 and shutil.which("brew"):
        # Homebrew's SQLite is keg-only on some systems. Respect an explicit
        # PKG_CONFIG_PATH, but also look in that formula's own directory.
        brew = subprocess.run(["brew", "--prefix", "sqlite"], text=True,
                              capture_output=True)
        if brew.returncode == 0:
            pc = str(Path(brew.stdout.strip()) / "lib" / "pkgconfig")
            paths = [pc] + [p for p in env.get("PKG_CONFIG_PATH", "").split(os.pathsep) if p]
            env["PKG_CONFIG_PATH"] = os.pathsep.join(paths)
    if subprocess.run(probe, env=env).returncode != 0:
        raise RuntimeError("pkg-config cannot find sqlite3; install SQLite development files "
                           "or set PKG_CONFIG_PATH to their lib/pkgconfig directory")

    def query(*args):
        return subprocess.check_output(["pkg-config", *args, "sqlite3"],
                                       env=env, text=True).strip()

    cflags = shlex.split(query("--cflags"))
    libs = shlex.split(query("--libs"))
    # Make a Homebrew/custom-prefix binary load the library it compiled against.
    if sys.platform in ("linux", "darwin"):
        libs += ["-Wl,-rpath," + flag[2:] for flag in libs if flag.startswith("-L")]
    return cflags, libs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, default=ROOT / "bootstrap/build/bhopc")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--check", action="store_true", help="compare stdout with sqlite.expected")
    parser.add_argument("-o", "--output", type=Path, help="keep the executable at this path")
    args = parser.parse_args()
    compiler = args.compiler.resolve()
    if not compiler.is_file():
        raise RuntimeError("compiler not found; run make -C bootstrap, or pass --compiler PATH")
    env = os.environ.copy()
    cflags, libs = sqlite_config(env)
    backend = shlex.split(env.get("CC", "cc"))
    if not backend:
        raise RuntimeError("CC must name a C compiler")
    # A custom compiler may live outside the checkout. Use this checkout's
    # std/runtime, matching what the user is building, not the binary's location.
    env["BHOPC_RUNTIME"] = str(ROOT / "runtime")
    env["BHOPC_STD"] = str(ROOT / "lib/std")
    with tempfile.TemporaryDirectory(prefix="kee-sqlite-") as tmp:
        wrapper = Path(tmp) / "cc"
        # bhopc currently has no manifest/link-flags interface. Its CC prefix
        # comes before objects, so use a wrapper to put libraries AFTER them.
        wrapper.write_text("#!/bin/sh\nexec " + shlex.join(backend + cflags)
                           + ' "$@" ' + shlex.join(libs) + "\n", encoding="utf-8")
        wrapper.chmod(0o700)
        env["CC"] = str(wrapper)
        binary = args.output.resolve() if args.output else Path(tmp) / "sqlite"
        cmd = [str(compiler), "build", str(ROOT / "samples/sqlite.bhop"), "-o", str(binary)]
        if args.sanitize:
            cmd.append("--sanitize")
        subprocess.run(cmd, env=env, check=True, timeout=180)
        result = subprocess.run([str(binary)], env=env, capture_output=True, timeout=30)
        sys.stdout.buffer.write(result.stdout)
        sys.stdout.buffer.flush()
        sys.stderr.buffer.write(result.stderr)
        if result.returncode != 0:
            return result.returncode if result.returncode > 0 else 1
        if args.check:
            expected = (ROOT / "samples/sqlite.expected").read_bytes()
            if result.stdout != expected or result.stderr:
                diff = difflib.unified_diff(expected.decode().splitlines(True),
                                            result.stdout.decode(errors="replace").splitlines(True),
                                            fromfile="sqlite.expected", tofile="actual")
                sys.stderr.write("".join(diff) + "SQLite sample check failed (stdout/stderr)\n")
                return 1
            print("SQLite sample check passed", file=sys.stderr)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (RuntimeError, OSError, subprocess.SubprocessError) as error:
        print(f"sqlite sample: {error}", file=sys.stderr)
        sys.exit(1)
