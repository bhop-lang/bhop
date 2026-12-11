#!/usr/bin/env python3
"""Bootstrap safety regression: std membership cannot bypass UTF-8 contracts."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]

def main():
    with tempfile.TemporaryDirectory(prefix="bhop-utf8-constructors-") as directory:
        work = Path(directory)
        std = work / "distribution/lib/std"
        shutil.copytree(ROOT / "lib/std", std)
        probe = std / "utf8_probe"
        probe.mkdir()
        app = work / "application"
        app.mkdir()
        (app / "main.bhop").write_text('import "std/utf8_probe"; pub fn main() { _ = utf8_probe.copy([_]u8{97}); }')
        env = dict(os.environ, BHOPC_STD=str(std))
        cases = [
            ("std-unsafe-required", 'pub fn copy(b: []u8) str { return builtin.from_utf8_unchecked(b); }', "unsafe-required"),
            ("std-old-name-removed", 'pub fn copy(b: []u8) str { return unsafe { builtin.str_from_bytes(b) }; }', "undefined-name"),
            ("std-unsafe-allowed", 'pub fn copy(b: []u8) str { return unsafe { builtin.from_utf8_unchecked(b) }; }', None),
            ("std-adoption-unsafe-required", 'pub fn copy(b: []u8) str { var owned = List[u8].new(); return builtin.str_take_bytes(mut owned); }', "unsafe-required"),
            ("std-owned-safe-allowed", 'pub fn copy(b: []u8) str { var owned = List[u8].new(); return str.from_utf8_owned(owned) catch panic("invalid"); }', None),
            ("std-safe-allowed", 'pub fn copy(b: []u8) str { return builtin.from_utf8(b) catch panic("invalid"); }', None),
        ]
        for name, source, slug in cases:
            (probe / "probe.bhop").write_text(source)
            result = subprocess.run([str(ROOT / "bootstrap/build/bhopc"), "check", str(app), "--diagnostics=json"],
                                    env=env, cwd="/", capture_output=True, text=True, timeout=120)
            diagnostics = [json.loads(line) for line in result.stderr.splitlines()]
            assert result.returncode == (1 if slug else 0), (name, result.returncode, diagnostics)
            if slug:
                assert any(d["severity"] == "error" and d["slug"] == slug and
                           Path(d["file"]).resolve() == (probe / "probe.bhop").resolve()
                           for d in diagnostics), (name, diagnostics)
            else:
                assert not diagnostics, (name, diagnostics)
            print("PASS " + name)

if __name__ == "__main__":
    main()
