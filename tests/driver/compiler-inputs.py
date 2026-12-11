#!/usr/bin/env python3
"""Exercise compiler input dependencies and executable storage contracts.

Run from any directory: python3 tests/driver/compiler-inputs.py --compiler PATH.
--check-only tests frontend contracts without code generation or cache assumptions.
Each case uses fresh temporary sources. Failures are accumulated, not hidden by
an earlier unsupported feature. --keep preserves generated C for storage review.
"""
import argparse
import json
import os
from pathlib import Path
import resource
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def run(argv, *, stack=None):
    def limit_stack():
        resource.setrlimit(resource.RLIMIT_STACK, (stack, stack))
    result = subprocess.run(list(map(str, argv)), capture_output=True, timeout=180,
                            cwd='/', preexec_fn=limit_stack if stack else None)
    return result


class Suite:
    def __init__(self, compiler, work, cases=()):
        self.compiler, self.work = compiler, work
        self.cases = set(cases)
        self.passed = self.failed = 0

    def case(self, name, action):
        if self.cases and name not in self.cases:
            return
        path = self.work / name
        path.mkdir()
        try:
            action(path)
        except (AssertionError, subprocess.TimeoutExpired, OSError) as error:
            self.failed += 1
            print(f'FAIL {name}: {error}')
        else:
            self.passed += 1
            print(f'PASS {name}')

    def compile(self, path, *, build=False, error=None, flags=()):
        result = run([self.compiler, 'build' if build else 'check', path,
                      '--diagnostics=json', *(['-o', path.parent / 'program'] if build else []),
                      *flags])
        assert result.returncode == (1 if error else 0), result.stderr.decode(errors='replace')
        if error:
            diagnostics = [json.loads(line) for line in result.stderr.splitlines()]
            assert any(d.get('slug') == error and d.get('severity') == 'error'
                       for d in diagnostics), diagnostics
            return diagnostics
        return result

    def program(self, path, expected=b'', stack=None):
        result = run([path / 'program'], stack=stack)
        assert result.returncode == 0, (result.returncode, result.stderr)
        assert result.stderr == expected, (result.stderr, expected)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', type=Path, default=ROOT / 'bootstrap/build/bhopc')
    parser.add_argument('--check-only', action='store_true')
    parser.add_argument('--keep', action='store_true')
    parser.add_argument('--case', action='append', default=[], help='run one named case; repeatable')
    args = parser.parse_args()
    work = Path(tempfile.mkdtemp(prefix='bhop-input-tests-'))
    suite = Suite(args.compiler.resolve(), work, args.case)

    def source(path, text):
        file = path / 'main.bhop'
        file.write_text(text)
        return file

    def parse_only(path):
        suite.compile(source(path, '@when(target.OS == .Linxu) const X = @embed_bytes("missing");'),
                      flags=['--stop-after=parse'])
    # The Lean types-only adapter intentionally forces a semantic pass; this
    # driver check targets the bootstrap CLI directly, not that adapter.
    if not args.check_only:
        suite.case('parse-only-does-not-load-inputs', parse_only)

    def invalid_utf8(path):
        (path / 'data').write_bytes(b'ok\xff')
        ds = suite.compile(source(path, 'const X = @embed_str("data");'), error='embed-utf8')
        assert any('offset 2' in d['message'] for d in ds if d['slug'] == 'embed-utf8'), ds
    suite.case('utf8-offset', invalid_utf8)

    def aliases(path, mismatch):
        (path / 'dep').mkdir()
        (path / 'dep/data').write_bytes(b'abc')
        (path / 'dep/dep.bhop').write_text('pub const DATA = @embed_bytes("data");\npub const ALIAS = DATA;\n')
        file = source(path, 'import "dep";\nconst LOCAL = dep.ALIAS;\n' +
                      ('const BAD: [4]u8 = LOCAL;' if mismatch else
                       'const GOOD: [3]u8 = LOCAL;\npure fn read(xs: []u8) u8 { return xs[0]; }\n'
                       'pub fn main() { assert(read(LOCAL) == 97); assert(read(LOCAL[..]) == 97); }'))
        suite.compile(file, error='type-mismatch' if mismatch else None,
                      build=not mismatch and not args.check_only)
        if not mismatch and not args.check_only:
            shutil.rmtree(path / 'dep')
            suite.program(path)
    suite.case('import-alias-fixed-type', lambda p: aliases(p, False))
    suite.case('import-alias-length-mismatch', lambda p: aliases(p, True))

    def parenthesized_aliases(path, annotation):
        dep = path / 'dep'
        dep.mkdir()
        (dep / 'data').write_bytes(b'abc')
        (dep / 'dep.bhop').write_text('pub const DATA = @embed_bytes("data");\n'
                                   'pub const ALIAS = ((DATA));\n'
                                   'pub const TYPED: [3]u8 = (ALIAS);\n')
        declarations = ('import "dep";\nconst LOCAL = ((dep.TYPED));\n'
                        'const TYPED: [3]u8 = (LOCAL);\n')
        if annotation:
            declarations += f'const BAD: {annotation} = ((TYPED));'
        suite.compile(source(path, declarations), error='type-mismatch' if annotation else None)
    suite.case('parenthesized-byte-aliases', lambda p: parenthesized_aliases(p, None))
    suite.case('parenthesized-byte-alias-length-mismatch', lambda p: parenthesized_aliases(p, '[4]u8'))
    suite.case('parenthesized-byte-alias-optional-mismatch', lambda p: parenthesized_aliases(p, '?[3]u8'))

    for name, expression in [('element-type', '[3]i64'), ('array-length', '[2]u8'), ('string-type', 'str'), ('optional-array-type', '?[3]u8')]:
        def mismatch(path, annotation=expression):
            (path / 'data').write_bytes(b'abc')
            suite.compile(source(path, f'const X: {annotation} = @embed_bytes("data");'), error='type-mismatch')
        suite.case(name, mismatch)

    def alias_optional(path, text):
        (path / 'dep').mkdir()
        (path / 'dep/data').write_bytes(b'abc')
        operation = 'embed_str' if text else 'embed_bytes'
        annotation = '?str' if text else '?[3]u8'
        (path / 'dep/dep.bhop').write_text(f'pub const DATA = @{operation}("data");\npub const ALIAS = DATA;')
        suite.compile(source(path, 'import "dep";\nconst LOCAL = dep.ALIAS;\n'
                             f'const BAD: {annotation} = LOCAL;'), error='type-mismatch')
    suite.case('import-text-alias-annotation-mismatch', lambda p: alias_optional(p, True))
    suite.case('import-byte-alias-annotation-mismatch', lambda p: alias_optional(p, False))

    def text_type(path):
        (path / 'data').write_bytes('héllo'.encode())
        suite.compile(source(path, 'const X: ?str = @embed_str("data");'), error='type-mismatch')
    suite.case('optional-text-annotation', text_type)

    def text_alias(path):
        (path / 'data').write_bytes('héllo'.encode())
        suite.compile(source(path, 'const X = @embed_str("data");\nconst Y = X;\n'
                             'const TEXT: str = Y;\npub fn main() { assert(TEXT == "héllo"); }'),
                      build=not args.check_only)
        if not args.check_only:
            (path / 'data').unlink()
            suite.program(path)
    suite.case('fixed-text-alias', text_alias)

    def symlink(path, escape):
        inside = path / 'data'
        inside.write_bytes(b'x')
        target = work / 'outside' if escape else inside
        if escape:
            target.write_bytes(b'x')
        (path / 'link').symlink_to(target)
        suite.compile(source(path, 'const X = @embed_bytes("link");'), error='invalid-embed' if escape else None)
    suite.case('symlink-contained', lambda p: symlink(p, False))
    suite.case('symlink-escape', lambda p: symlink(p, True))

    def directory(path):
        (path / 'data').mkdir()
        suite.compile(source(path, 'const X = @embed_bytes("data");'), error='embed-read')
    suite.case('nonregular-resource', directory)

    def inactive(path):
        suite.compile(source(path, '@when(false) import "missing";\n'
                             '@when(false) const X = @embed_bytes("missing");\n'
                             '@when(false) fn absent() Missing { return unknown; }\n'
                             '@when(true) const X: i32 = 7;'))
    suite.case('inactive-inputs-and-imports', inactive)

    def facts(path):
        suite.compile(source(path, '@when(target.OS == .Linux || target.OS == .Macos || '
                             'target.OS == .Windows || target.OS == .Freebsd) const OS = 1;\n'
                             '@when(target.ARCH == .X86_64 || target.ARCH == .Aarch64 || '
                             'target.ARCH == .Riscv64) const ARCH = 1;\n'
                             '@when(!(target.ENDIAN != .Little) && target.POINTER_BITS == 64) const WIDTH = 1;\n'
                             'const VALID = OS + ARCH + WIDTH;'))
    suite.case('checked-target-vocabulary', facts)

    def fifo(path):
        os.mkfifo(path / 'data')
        suite.compile(source(path, 'const X = @embed_bytes("data");'), error='embed-read')
    suite.case('fifo-resource', fifo)

    def literal_bases(path):
        suite.compile(source(path, '@when(target.POINTER_BITS == 0x40 && 0b1000000 == 0o100) const OK = true;\n'
                             'const RESULT: bool = OK;'))
    suite.case('target-integer-literal-bases', literal_bases)

    if not args.check_only:
        def alias_cache(path):
            data_mod = path / 'data_mod'
            aliases = path / 'aliases'
            data_mod.mkdir()
            aliases.mkdir()
            (data_mod / 'data').write_bytes(b'abc')
            (data_mod / 'data.bhop').write_text('pub const DATA = @embed_str("data");')
            (aliases / 'alias.bhop').write_text('import "data_mod";\npub const ALIAS = data_mod.DATA;')
            file = source(path, 'import "aliases";\nconst LOCAL = aliases.ALIAS;\npub fn main() {}')
            flags = ['--cache=' + str(path / 'cache')]
            suite.compile(file, build=True, flags=flags)
            suite.compile(file, build=True, flags=flags)
            file.write_text('import "aliases";\nconst BAD: ?str = aliases.ALIAS;\npub fn main() {}')
            suite.compile(file, build=True, flags=flags, error='type-mismatch')
        suite.case('alias-established-type-through-cache', alias_cache)

        def provenance_cache(path):
            dep = path / 'dep'
            dep.mkdir()
            (dep / 'data').write_bytes(b'abc')
            declaration = dep / 'data.bhop'
            declaration.write_text('pub const DATA = "abc";')
            file = source(path, 'import "dep";\nconst OPTIONAL: ?str = dep.DATA;\npub fn main() {}')
            flags = ['--cache=' + str(path / 'cache')]
            suite.compile(file, build=True, flags=flags)
            declaration.write_text('pub const DATA = @embed_str("data");')
            suite.compile(file, build=True, flags=flags, error='type-mismatch')
            declaration.write_text('pub const DATA = "abc";')
            suite.compile(file, build=True, flags=flags)
        suite.case('embedded-origin-invalidates-constant-interface', provenance_cache)

        def retarget(path):
            (path / 'data').write_bytes(b'A')
            outside = work / 'outside-retarget'
            outside.write_bytes(b'A')
            link = path / 'link'
            link.symlink_to(path / 'data')
            file = source(path, 'const DATA = @embed_bytes("link");\npub fn main() {}')
            flags = ['--cache=' + str(path / 'cache')]
            suite.compile(file, build=True, flags=flags)
            suite.compile(file, build=True, flags=flags)
            link.unlink()
            link.symlink_to(outside)
            suite.compile(file, build=True, flags=flags, error='invalid-embed')
        suite.case('cache-symlink-containment-revalidated', retarget)

        def retarget_boundary(path):
            # Both source snapshots and the resource target remain identical.
            # Only the declaring directory's canonical containment boundary moves.
            broad = path / 'broad'
            narrow = broad / 'narrow'
            narrow.mkdir(parents=True)
            (broad / 'data').write_bytes(b'A')
            (narrow / 'data').symlink_to(broad / 'data')
            text = 'const DATA = @embed_bytes("data");\npub fn main() {}'
            source(broad, text)
            source(narrow, text)
            link = path / 'selected'
            file = link / 'main.bhop'
            for build in (False, True):
                flags = ['--cache=' + str(path / ('build-cache' if build else 'check-cache'))]
                link.symlink_to(broad, target_is_directory=True)
                suite.compile(file, build=build, flags=flags)
                suite.compile(file, build=build, flags=flags)
                link.unlink()
                link.symlink_to(narrow, target_is_directory=True)
                suite.compile(file, build=build, error='invalid-embed')
                suite.compile(file, build=build, flags=flags, error='invalid-embed')
                suite.compile(file, build=build, flags=flags, error='invalid-embed')
                link.unlink()
                link.symlink_to(broad, target_is_directory=True)
                suite.compile(file, build=build, flags=flags)
                link.unlink()
        suite.case('cache-source-boundary-revalidated', retarget_boundary)

        def cache(path):
            data = path / 'data'
            data.write_bytes(b'A')
            file = source(path, 'const DATA = @embed_bytes("data");\n'
                          'pub fn main() { kprint("{}\\n", DATA[0]); }')
            flags = ['--cache=' + str(path / 'cache')]
            for byte in (b'A', b'A', b'B', b'B'):
                data.write_bytes(byte)
                suite.compile(file, build=True, flags=flags)
                suite.program(path, str(byte[0]).encode() + b'\n')
            data.unlink()
            suite.compile(file, build=True, flags=flags, error='embed-read')
            data.write_bytes(b'C')
            suite.compile(file, build=True, flags=flags)
            data.unlink()
            suite.program(path, b'67\n')
        suite.case('cache-change-delete-recover', cache)

        def imported_cache(path):
            dep = path / 'dep'
            dep.mkdir()
            data = dep / 'data'
            data.write_bytes(b'A')
            (dep / 'dep.bhop').write_text('pub const DATA = @embed_bytes("data");')
            file = source(path, 'import "dep";\nconst ALIAS = dep.DATA;\n'
                          'pub fn main() { kprint("{}\\n", ALIAS[0]); }')
            flags = ['--cache=' + str(path / 'cache')]
            for byte in (b'A', b'A', b'B', b'B'):
                data.write_bytes(byte)
                suite.compile(file, build=True, flags=flags)
                suite.program(path, str(byte[0]).encode() + b'\n')
            data.unlink()
            suite.compile(file, build=True, flags=flags, error='embed-read')
        suite.case('imported-resource-cache-replay', imported_cache)

        def selection_cache(path):
            file = source(path, '@when(false) const DATA = @embed_bytes("missing");\n'
                          'pub fn main() {}')
            flags = ['--cache=' + str(path / 'cache')]
            suite.compile(file, build=True, flags=flags)
            suite.compile(file, build=True, flags=flags)
            file.write_text(file.read_text().replace('@when(false)', '@when(true)'))
            suite.compile(file, build=True, flags=flags, error='embed-read')
        suite.case('selection-change-invalidates-cache', selection_cache)

        def borrow(path, opt):
            size = 4 * 1024 * 1024
            (path / 'data').write_bytes(b'Z' * size)
            file = source(path, 'const DATA = @embed_bytes("data");\n'
                          '@noinline fn consume(xs: []u8) { kprint("{} {} {}\\n", xs.len(), xs[0], xs[4194303]); '
                          'assert(xs[0] == 90 && xs[4194303] == 90); }\n'
                          'pub fn main() { consume(DATA); consume(DATA[..]); }')
            emitted = path / 'generated.c'
            suite.compile(file, build=True, flags=['--opt=' + opt, '--emit-c', str(emitted)])
            (path / 'data').unlink()
            suite.program(path, b'4194304 90 90\n4194304 90 90\n', stack=1024 * 1024)
            # Keep C as evidence: the execution checks stack copies but cannot
            # by itself disprove resource-sized heap temporaries. Review the
            # generated consume call sites for direct static-storage borrowing.
            assert emitted.exists(), 'compiler did not preserve generated C'
            # This is deliberately a lowering regression, not only a runtime
            # test: C optimization must not be what makes borrowing cheap.
            code = emitted.read_text()
            array_types = re.findall(r'struct (\w+)\s*\{\s*uint8_t a\[4194304\];', code)
            for ty in array_types:
                assert not re.search(r'(?<![\w*])' + re.escape(ty) + r' _\d+\s*[;,]', code), 'resource-sized automatic temporary'
            if array_types:
                assert any(re.search(r'BHOP_DEF (?:const )?' + re.escape(ty) + r' kg_\w+\s*=', code) for ty in array_types), 'missing global array backing'
            else:
                assert re.search(r'static const uint8_t .*\[', code), 'missing static byte backing'

        for opt in ('debug', '3'):
            suite.case('static-borrow-' + opt, lambda p, o=opt: borrow(p, o))

    if suite.passed + suite.failed == 0:
        shutil.rmtree(work)
        parser.error('no selected cases were run')
    print(f'{suite.passed} passed; {suite.failed} failed')
    if args.keep:
        print(f'Artifacts: {work}')
    else:
        shutil.rmtree(work)
    return bool(suite.failed)


if __name__ == '__main__':
    raise SystemExit(main())
