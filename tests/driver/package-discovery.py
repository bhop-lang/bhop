#!/usr/bin/env python3
"""Check bundled package selection independently of any shipped package API.

Run from any directory with --compiler PATH. --check-only exercises frontend
contracts without bootstrap cache/work-log options. Every compiler invocation
runs from / with an explicit temporary distribution (BHOPC_STD), so no source
checkout or current-directory lookup can accidentally satisfy a package import.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
VALUE = 'pub fn value() i64 { return 1; }\n'
MAIN = 'import "pkg/probe"; pub fn main() { let n: i64 = probe.value(); assert(n == 1); }\n'


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding='utf-8')


class Fixture:
    def __init__(self, directory, compiler, check_only):
        self.base, self.compiler, self.check_only = directory, compiler, check_only
        self.app = directory / 'application'
        self.dist = directory / 'distribution'
        self.app.mkdir()
        shutil.copytree(ROOT / 'lib/std', self.dist / 'lib/std')
        self.bundled = self.dist / 'pkg/probe'
        self.local = self.app / 'pkg/probe'
        self.env = os.environ.copy()
        self.env['BHOPC_STD'] = str(self.dist / 'lib/std')
        write(self.app / 'main.bhop', MAIN)

    def check(self, *, error=None, cache=False, warm=False, build=False, expected=b''):
        build = build and not self.check_only
        command = [self.compiler, 'build' if build else 'check', self.app, '--diagnostics=json']
        if build:
            command += ['-o', self.base / 'program']
        log = self.base / 'work.jsonl'
        if cache and not self.check_only:
            command += ['--cache=' + str(self.base / 'cache'), '--build-log=' + str(log)]
        result = subprocess.run(list(map(str, command)), cwd='/', env=self.env,
                                capture_output=True, text=True, timeout=180)
        diagnostics = [json.loads(line) for line in result.stderr.splitlines()]
        assert result.returncode == (1 if error else 0), (command, result.returncode, diagnostics)
        if error:
            assert any(d['slug'] == error and d['severity'] == 'error'
                       for d in diagnostics), diagnostics
        else:
            assert not diagnostics, diagnostics
        events = [json.loads(line) for line in log.read_text().splitlines()] if log.exists() else []
        if warm and cache and not self.check_only:
            assert not events, ('unchanged run did work', events)
        if build:
            program = subprocess.run([self.base / 'program'], cwd='/', env=self.env,
                                     capture_output=True, timeout=30)
            assert (program.returncode, program.stdout, program.stderr) == (0, expected, b''), program
        return diagnostics, events


def lookup(f):
    write(f.bundled / 'probe.bhop', VALUE)
    f.check(cache=True)
    f.check(cache=True, warm=True)
    # An ordinary path must not acquire package fallback.
    write(f.dist / 'ordinary/ordinary.bhop', VALUE)
    write(f.app / 'main.bhop', 'import "ordinary"; pub fn main() {}')
    f.check(error='unknown-module')
    # std remains distribution-only even when the application has std/io.
    write(f.app / 'std/io/broken.bhop', 'this is not source')
    write(f.app / 'main.bhop', 'import "std/io"; pub fn main() { io.print("ok"); }')
    f.check()


def overrides(f):
    write(f.bundled / 'probe.bhop', VALUE)
    f.check(cache=True)
    f.check(cache=True, warm=True)
    # Byte-identical source still moves to a distinct physical module.
    write(f.local / 'probe.bhop', VALUE)
    f.check(cache=True)
    f.check(cache=True, warm=True)
    write(f.local / 'probe.bhop', 'pub fn value() str { return "local"; }')
    f.check(cache=True, error='type-mismatch')
    f.check(cache=True, error='type-mismatch', warm=True)
    (f.local / 'probe.bhop').unlink()
    f.check(cache=True)  # Empty local module restores bundled selection.
    shutil.rmtree(f.local)
    f.check(cache=True)
    (f.bundled / 'probe.bhop').unlink()
    # Keep this missing-import check independent of unresolved-member typing,
    # which is outside the Lean frontend's supported recovery subset.
    write(f.app / 'main.bhop', 'import "pkg/probe"; pub fn main() {}')
    f.check(cache=True, error='unknown-module')
    write(f.bundled / 'probe.bhop', VALUE)
    write(f.app / 'main.bhop', MAIN)
    f.check(cache=True)


def excluded(f):
    write(f.bundled / 'probe.bhop', VALUE)
    write(f.local / 'probe_test.bhop', 'broken excluded test source')
    # Windows is excluded on Unix hosts; Linux is excluded on Windows.
    suffix = 'linux' if os.name == 'nt' else 'windows'
    write(f.local / ('probe_' + suffix + '.bhop'), 'broken excluded target source')
    f.check(cache=True)
    f.check(cache=True, warm=True)
    write(f.local / 'probe.bhop', 'pub fn value() str { return "local"; }')
    f.check(cache=True, error='type-mismatch')
    (f.local / 'probe.bhop').unlink()
    f.check(cache=True)


def whole_module(f):
    write(f.bundled / 'probe.bhop', VALUE)
    write(f.bundled / 'extra.bhop', 'pub fn bundled_only() {}')
    write(f.local / 'probe.bhop', VALUE)
    write(f.app / 'main.bhop', 'import "pkg/probe"; pub fn main() { probe.bundled_only(); }')
    f.check(error='undefined-name', cache=True)
    (f.local / 'probe.bhop').unlink()
    f.check(cache=True)


def privileges(f):
    write(f.bundled / 'probe.bhop', 'pub fn value() i64 { builtin.str_bytes("x"); return 1; }')
    diagnostics, _ = f.check(error='undefined-name', cache=True)
    assert any(d['slug'] == 'undefined-name' and
               Path(d['file']).resolve() == (f.bundled / 'probe.bhop').resolve()
               for d in diagnostics), diagnostics
    write(f.bundled / 'probe.bhop', 'fn secret() i64 { return 1; }')
    write(f.app / 'main.bhop', 'import "pkg/probe"; pub fn main() { probe.secret(); }')
    f.check(error='not-public', cache=True)


def imports(f):
    write(f.bundled / 'probe.bhop', 'import "helper"; pub fn value() i64 { return 1; }')
    write(f.app / 'helper/helper.bhop', VALUE)
    f.check(cache=True)
    shutil.rmtree(f.app / 'helper')
    # An ordinary import inside a package is still application-root-relative.
    write(f.bundled / 'helper/helper.bhop', VALUE)
    f.check(error='unknown-module', cache=True)


def resources(f):
    source = 'pub const DATA = @embed_bytes("data.bin");'
    write(f.bundled / 'probe.bhop', source)
    (f.bundled / 'data.bin').write_bytes(b'ab')
    write(f.app / 'main.bhop', 'import "pkg/probe"; const B: [2]u8 = probe.DATA; pub fn main() {}')
    f.check(cache=True)
    f.check(cache=True, warm=True)
    (f.bundled / 'data.bin').write_bytes(b'abc')
    f.check(error='type-mismatch', cache=True)
    (f.bundled / 'data.bin').write_bytes(b'ab')
    f.check(cache=True)
    # Identical declaring source, different sibling resource: do not reuse the
    # bundle's snapshot or file paths when the application override appears.
    write(f.local / 'probe.bhop', source)
    (f.local / 'data.bin').write_bytes(b'abc')
    f.check(error='type-mismatch', cache=True)
    f.check(error='type-mismatch', cache=True, warm=True)
    (f.local / 'data.bin').write_bytes(b'ab')
    f.check(cache=True)
    (f.local / 'data.bin').unlink()
    f.check(error='embed-read', cache=True)
    shutil.rmtree(f.local)
    f.check(cache=True)
    (f.bundled / 'data.bin').unlink()
    f.check(error='embed-read', cache=True)


def ghost_import(f):
    write(f.bundled / 'probe.bhop', VALUE)
    write(f.app / 'bridge/bridge.bhop',
          'import "pkg/probe"; pub fn answer() i64 { return probe.value(); }')
    write(f.app / 'main.bhop', 'import "bridge"; pub fn main() { let n = bridge.answer(); assert(n == 1); }')
    f.check(cache=True)
    f.check(cache=True, warm=True)
    # Force root work while the unchanged bridge is eligible for a cached
    # module summary. Its transitive pkg import must still observe the local
    # override even though only the bridge (not main) imports that package.
    write(f.app / 'main.bhop', 'import "bridge"; pub fn main() { let n = bridge.answer(); assert(n == 1); let x = 2; assert(x == 2); }')
    write(f.local / 'probe.bhop', 'pub fn value() str { return "local"; }')
    f.check(error='type-mismatch', cache=True)
    shutil.rmtree(f.local)
    f.check(cache=True)
    f.check(cache=True, warm=True)
    # Identical bytes at another location must not restore old source paths.
    write(f.local / 'probe.bhop', VALUE)
    write(f.app / 'main.bhop', 'import "bridge"; pub fn main() { let n = bridge.answer(); assert(n == 1); let x = 3; assert(x == 3); }')
    _, events = f.check(cache=True)
    if not f.check_only:
        assert any(e.get('event') == 'parse' and e.get('module') == 'pkg/probe' and
                   Path(e['file']).resolve() == (f.local / 'probe.bhop').resolve()
                   for e in events), ('local source location was not refreshed', events)


def builds(f):
    write(f.bundled / 'probe.bhop', VALUE)
    write(f.app / 'main.bhop', 'import "pkg/probe"; import "std/io"; pub fn main() { let n = probe.value(); io.print("{}\\n", n); }')
    f.check(build=True, cache=True, expected=b'1\n')
    f.check(build=True, cache=True, warm=True, expected=b'1\n')
    write(f.local / 'probe.bhop', 'pub fn value() i64 { return 2; }')
    f.check(build=True, cache=True, expected=b'2\n')
    f.check(build=True, cache=True, warm=True, expected=b'2\n')
    shutil.rmtree(f.local)
    f.check(build=True, cache=True, expected=b'1\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', type=Path, default=ROOT / 'bootstrap/build/bhopc')
    parser.add_argument('--check-only', action='store_true')
    parser.add_argument('--case', action='append', default=[], help='run named cases; repeatable')
    args = parser.parse_args()
    failed = 0
    with tempfile.TemporaryDirectory(prefix='bhop package discovery ') as work:
        for case in (lookup, overrides, excluded, whole_module, privileges, imports, resources, ghost_import, builds):
            if args.case and case.__name__ not in args.case:
                continue
            directory = Path(work) / case.__name__
            directory.mkdir()
            try:
                case(Fixture(directory, args.compiler.resolve(), args.check_only))
            except (AssertionError, subprocess.TimeoutExpired, OSError) as error:
                failed += 1
                print(f'FAIL package-discovery/{case.__name__}: {error}')
            else:
                print(f'PASS package-discovery/{case.__name__}')
    return bool(failed)


if __name__ == '__main__':
    raise SystemExit(main())
