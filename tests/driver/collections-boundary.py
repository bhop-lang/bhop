#!/usr/bin/env python3
"""Verify extended collections are ordinary packages, even under another path."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = r'''import "pkg/renamed" as c;
import "std/io";
pub fn main() {
    var m = c.SortedMap[i64, str].new();
    _ = m.insert(2, "two"); _ = m.insert(1, "one");
    let clone = c.clone_sorted_map[i64, str](m);
    var next: i64 = 1;
    for (k, v in move clone) { assert(k == next && v.len() == 3); next += 1; }
    assert(next == 3);
    let queues = [2]c.PriorityQueue[i64]{};
    let slabs = [2]c.Slab[str]{};
    assert(queues[0].len() == 0 && slabs[1].len() == 0);
    io.print("ordinary collections ok\n");
}
'''

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", type=Path, default=ROOT / "bootstrap/build/bhopc")
    ap.add_argument("--sanitize", action="store_true")
    args = ap.parse_args()
    compiler = args.compiler.resolve()
    with tempfile.TemporaryDirectory(prefix="bhop-collections-boundary-") as directory:
        work = Path(directory)
        std = work / "distribution/lib/std"
        shutil.copytree(ROOT / "lib/std", std)
        package = work / "distribution/pkg/renamed"
        shutil.copytree(ROOT / "pkg/collections", package)
        app = work / "application"
        app.mkdir()
        source = app / "main.bhop"
        env = dict(os.environ, BHOPC_STD=str(std), BHOPC_RUNTIME=str(ROOT / "runtime"))
        def check(label, text, error=None, build=False):
            source.write_text(text if "pub fn main()" in text else text + " pub fn main() {}")
            command = [str(compiler), "build" if build else "check", str(app), "--diagnostics=json",
                       "--cache=" + str(work / "cache")]
            if build:
                command += ["-o", str(work / "program")]
                if args.sanitize:
                    command += ["--sanitize"]
            result = subprocess.run(command, cwd="/", env=env, capture_output=True, text=True, timeout=180)
            ds = [json.loads(line) for line in result.stderr.splitlines()]
            assert result.returncode == (1 if error else 0), (label, ds)
            if error:
                assert any(d["slug"] == error and d["severity"] == "error" for d in ds), (label, ds)
            else:
                assert not ds, (label, ds)
            if build:
                result = subprocess.run([str(work / "program")], env=env, capture_output=True, timeout=30)
                assert (result.returncode, result.stdout, result.stderr) == (0, b"ordinary collections ok\n", b""), result
            print("PASS " + label)
        check("renamed cold build", SOURCE, build=True)
        check("renamed warm build", SOURCE, build=True)
        check("structural map zero rejection", 'import "pkg/renamed" as c; fn f(m: mut c.SortedMap[i64, str]) { _ = take(mut m); }', "no-zero-value")
        check("private declarations stay private", 'import "pkg/renamed" as c; fn f() { _ = c.copy_indexes([0]usize{}); }', "not-public")
        check("private generic methods stay private", 'import "pkg/renamed" as c; fn f(m: c.SortedMap[i64, str]) { _ = m.root_index(); }', "not-public")
        (package / "forbidden.bhop").write_text('fn forbidden() { _ = builtin.fmt_str("private"); }')
        check("no std builtin privilege", SOURCE, "undefined-name")

if __name__ == "__main__":
    main()
