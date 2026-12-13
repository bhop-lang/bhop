"""Run with python3 tests/packages/compiler/targets.py <bhopc-ng>."""
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
repo = Path(__file__).resolve().parents[3]


def run(*args, expected=0):
    p = subprocess.run([compiler, *args], capture_output=True, text=True, timeout=30,
                       env={**os.environ, 'BHOPC_STD': str(repo / 'lib/std'), 'CC': '/not/a/linker'})
    assert p.returncode == expected, (args, p.returncode, p.stderr)
    return p.stderr


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    lib = root / 'selected'
    lib.mkdir()
    (root / 'main.bhop').write_text('''import "std/target";
import "selected";
@when(target.OS != .Linux) import "missing";
@when(target.ARCH == .X86_64) pub fn main() i32 { return selected.x(); }
@when(target.ARCH == .Aarch64) pub fn main() i32 { return selected.a(); }
''')
    (lib / 'v_linux_x86_64.bhop').write_text('pub fn x() i32 { return 1; }\n')
    (lib / 'v_linux_aarch64.bhop').write_text('pub fn a() i32 { return 2; }\n')
    (root / 'bad_macos.bhop').write_text('not valid syntax')
    obj = root / 'test.o'
    for arch, machine in [('x86_64', 62), ('aarch64', 183)]:
        target = f'--target={arch}-linux'
        run('check', target, root)
        run('build', target, '--emit-obj', obj, root)
        data = obj.read_bytes()
        assert data[:6] == b'\x7fELF\x02\x01' and int.from_bytes(data[18:20], 'little') == machine
    assert 'unsupported' in run('check', '--target=x86_64-none', root, expected=2)
    run('build', '--emit-obj', obj, '-o', obj, root, expected=2)
    run('build', '--emit-obj', obj, '-lm', root, expected=2)
    run('check', '--target=aarch64-linux', '--target=x86_64-linux', root, expected=2)
    run('check', '--target=', root, expected=2)
    assert obj.read_bytes() == data

    # A single-file build must also use the requested environment, including
    # imported platform declarations. Check-only targets need no object writer.
    source = root / 'single.bhop'
    source.write_text('''import "std/target";
@when(target.OS == .Macos && target.ARCH == .Aarch64) pub fn main() i32 { return 7; }
@when(target.OS == .Windows) pub fn main() i32 { return 8; }
@when(target.OS == .Linux) fn bad() i32 { return true; }
''')
    run('check', '--target=aarch64-windows', source)
    run('build', '--target=aarch64-macos', source, '--emit-obj', obj)
    macho = obj.read_bytes()
    assert macho[:8] == b'\xcf\xfa\xed\xfe\x0c\x00\x00\x01'
    assert 'object writer' in run('build', '--target=aarch64-windows', source,
                                  '--emit-obj', obj, expected=2)
    assert obj.read_bytes() == macho
    # At least one of the Linux targets is foreign on every supported host.
    foreign = 'aarch64-linux' if platform.machine().lower() in ('x86_64', 'amd64') else 'x86_64-linux'
    error = json.loads(run('build', '--target=' + foreign, source, '-o', obj,
                           '--diagnostics=json', expected=2))
    assert error['slug'] == 'tool-failed' and '--emit-obj' in error['message']
    assert obj.read_bytes() == macho
