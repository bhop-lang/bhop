#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Build the playground, a static site that holds the compiler, into build/web.

    python3 tools/web/build.py [--compiler build/bhopc] [--output build/web] [--serve PORT]
"""

import argparse
import functools
import gzip
import http.server
import json
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
TARGET = "--target=wasm64-web"
# Packages that make sense in a browser. pkg/compiler alone is 6 MB.
PACKAGES = ("collections", "compute", "datetime", "digest", "fft", "gles", "json", "linalg", "math3d", "par", "re", "state",
            "webgl", "yaml")
EXAMPLES = (("hello", "Hello"), ("errors", "Errors and panics"), ("tasks", "Tasks"), ("life", "Game of Life"), ("meadow", "Meadow (WebGL)"),
            ("input", "Reading input"), ("json", "JSON and regex"))


def compile_wasm(compiler, source, output):
    cmd = [str(compiler), "build", "--opt=3", TARGET, str(source), "-o", str(output)]
    print(shlex.join(cmd), flush=True)
    subprocess.run(cmd, cwd=ROOT, check=True)


def library():
    files = {}
    for top in ["lib/std", "lib/runtime"] + ["pkg/" + p for p in PACKAGES]:
        for path in sorted((ROOT / top).rglob("*.bhop")):
            if not path.name.endswith(("_test.bhop", "_bench.bhop")):
                files[path.relative_to(ROOT).as_posix()] = path.read_text(encoding="utf-8")
    return files


def write_gzip(path, data):
    path.write_bytes(gzip.compress(data, 9, mtime=0))
    print("%s: %.1f MB, %.1f MB gzipped" % (path.name, len(data) / 1e6, path.stat().st_size / 1e6))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--compiler", type=Path, default=ROOT / "build" / "bhopc")
    ap.add_argument("--output", type=Path, default=ROOT / "build" / "web")
    ap.add_argument("--serve", type=int, metavar="PORT", help="then serve the site on localhost")
    args = ap.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)

    web = ROOT / "web"
    for path in [*web.glob("*.mjs"), *(web / "playground").iterdir(), *(web / "demo").iterdir()]:
        if path.name != "run-node.mjs":
            shutil.copy(path, out)
    examples = [{"title": title, "source": (web / "examples" / (name + ".bhop")).read_text(encoding="utf-8")}
                for name, title in EXAMPLES]
    (out / "examples.json").write_text(json.dumps(examples), encoding="utf-8")
    compile_wasm(args.compiler.resolve(), "web/demo/mandelbrot.bhop", out / "mandelbrot.wasm")
    module = out / "bhopc.wasm"
    compile_wasm(args.compiler.resolve(), "pkg/compiler/cmd/bhopc-ng", module)
    write_gzip(out / "bhopc.wasm.gz", module.read_bytes())
    module.unlink()
    write_gzip(out / "library.json.gz", json.dumps(library()).encode())

    if args.serve is not None:
        handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(out))
        with http.server.ThreadingHTTPServer(("127.0.0.1", args.serve), handler) as server:
            print("http://127.0.0.1:%d/" % server.server_port, flush=True)
            try:
                server.serve_forever()
            except KeyboardInterrupt:
                pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
