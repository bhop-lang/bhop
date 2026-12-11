"""Run with python3 tests/packages/compiler/build_reachability.py <bhopc-ng>."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

repo = Path(__file__).resolve().parents[3]
compiler = Path(sys.argv[1]).resolve()

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    std = root / "lib/std"
    library = std / "numbers"
    library.mkdir(parents=True)
    (root / "bootstrap").symlink_to(repo / "bootstrap", target_is_directory=True)
    (library / "public.bhop").write_text("pub fn answer() i32 { return helper(); }\n")
    (library / "helpers.bhop").write_text(
        "fn helper() i32 { return 42; }\n"
        "fn unused(s: str) usize { return s.len(); }\n"
    )
    source = root / "main.bhop"
    exe = root / "program"
    env = {**os.environ, "BHOPC_STD": str(std)}

    def build():
        return subprocess.run(
            [compiler, "build", source, "-o", exe, "--diagnostics=json"],
            env=env, capture_output=True, text=True, timeout=30,
        )

    source.write_text(
        'import "std/numbers";\n'
        "fn unused(s: str) usize { return s.len(); }\n"
        "pub fn main() i32 { return numbers.answer(); }\n"
    )
    result = build()
    assert result.returncode == 0, result.stderr
    assert subprocess.run([exe], timeout=10).returncode == 42

    # An unused application body still receives semantic diagnostics.
    source.write_text(source.read_text().replace("return s.len();", "return true;"))
    result = build()
    assert result.returncode == 1, result.stderr
    assert "type-mismatch" in [json.loads(line)["slug"] for line in result.stderr.splitlines()]

    # A type error in a reached imported body must identify the imported source.
    source.write_text('import "std/numbers";\npub fn main() i32 { return numbers.answer(); }\n')
    (library / "helpers.bhop").write_text('fn helper() i32 { return true; }\n')
    result = build()
    assert result.returncode == 1, result.stderr
    assert any(json.loads(line)["file"].endswith("helpers.bhop") for line in result.stderr.splitlines())
