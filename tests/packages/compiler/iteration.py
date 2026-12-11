"""Run with python3 tests/packages/compiler/iteration.py <bhopc-ng executable>."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
NG = Path(sys.argv[1]).resolve()
ENV = {**os.environ, "BHOPC_STD": str(ROOT / "lib/std")}


def check(path, status, *options):
    result = subprocess.run(
        [NG, "check", path, "--diagnostics=json", *options],
        cwd=ROOT, env=ENV, capture_output=True, text=True, timeout=15,
    )
    assert result.returncode == status, (path, result.returncode, result.stderr)
    return [json.loads(line) for line in result.stderr.splitlines()]


def check_fixtures():
    cases = ROOT / "tests/conformance"
    for path in ("06-statements/try-for.bhop", "09-errors/try-for-producer-trace.bhop",
                 "std/io-reader-try-for.bhop"):
        assert not check(cases / path, 0)
    negative = cases / "06-statements/try-for-errors.bhop"
    expected = [(i, slug) for i, line in enumerate(negative.read_text().splitlines(), 1)
                for slug in re.findall(r"//~ error\[([^\]]+)\]", line)]
    assert [(d["line"], d["slug"]) for d in check(negative, 1)] == expected
    bad = cases / "02-lexical/invalid-utf8.bhop"
    assert [(d["line"], d["col"], d["slug"]) for d in check(bad, 1)] == [(10, 19, "invalid-utf8")]


def check_inputs(root):
    source = root / "entry.bhop"
    dep = root / "dep"
    dep.mkdir()
    imported = dep / "café.bhop"
    source.write_text('import "dep";\n')
    imported.write_text('import "missing";\n')
    diag, = check(source, 1)
    assert (diag["slug"], diag["file"]) == ("unknown-module", str(imported))
    imported.write_text("fn broken( {")
    errors = check(source, 1)
    assert errors and all(d["file"] == str(imported) for d in errors)
    assert not check(source, 0, "--stop-after=parse")
    imported.write_bytes(b"//ok\n//\xff\x80")
    errors = check(source, 1)
    assert [(d["file"], d["line"], d["col"], d["slug"]) for d in errors] == [
        (str(imported), 2, col, "invalid-utf8") for col in (3, 4)
    ]
    if os.name == "posix" and os.geteuid() != 0:
        imported.chmod(0)
        try:
            diag, = check(source, 2)
            assert (diag["severity"], diag["slug"], diag["file"]) == ("fatal", "cannot-read", str(imported))
        finally:
            imported.chmod(0o600)
    imported.unlink()
    imported.mkdir()  # A directory ending in .bhop is a subdirectory, not a source.
    diag, = check(source, 1)
    assert diag["slug"] == "unknown-module"
    if hasattr(os, "mkfifo"):
        fifo = dep / "pipe.bhop"
        os.mkfifo(fifo)
        (dep / "link.bhop").symlink_to(fifo)
        (dep / "implementation").write_text("pub fn f() {}")
        (dep / "regular.bhop").symlink_to("implementation")
        source.write_text('import "dep"; pub fn main() { dep.f(); }')
        assert not check(source, 0)

    reader_case = ROOT / "tests/conformance/std/io-reader-try-for.bhop"
    source.write_text(reader_case.read_text().replace("try for (", "for ("))
    assert [d["slug"] for d in check(source, 1)] == ["unused-result"] * 3

    source.write_text("""enum Fault { Broken; }
struct Rows {}
pure fn Rows.each(self, body: do(i32)) void ! Fault { fail .Broken; }
fn run(rows: Rows, xs: []mut i32) void ! Fault {
    parallel (mut dst in xs.chunks(4)) {
        try for (v in rows) { _ = v; }
    }
    assert(match (true) { true => { try for (v in rows) { _ = v; } true }, false => false });
}
""")
    assert [d["slug"] for d in check(source, 1)] == ["parallel-control-flow", "contract-leaves-clause"]

    if hasattr(os, "mkfifo"):
        fifo = root / "input.bhop"
        os.mkfifo(fifo)
        # Both processes have deadlines, including a writer waiting for open().
        with subprocess.Popen([NG, "check", fifo], cwd=ROOT, env=ENV) as reader:
            try:
                subprocess.run([sys.executable, "-c",
                                "import sys; open(sys.argv[1], 'wb').write(b'fn f() {}')",
                                fifo], check=True, timeout=10)
                assert reader.wait(timeout=10) == 0
            finally:
                if reader.poll() is None:
                    reader.kill()


if __name__ == "__main__":
    check_fixtures()
    with tempfile.TemporaryDirectory() as tmp:
        check_inputs(Path(tmp))
