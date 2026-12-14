"""Run with python3 tests/packages/compiler/roots.py <bhopc-ng>."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
repo = Path(__file__).resolve().parents[3]
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    source = root / 'main.bhop'
    obj = root / 'library.o'
    exe = root / 'run'

    def build(*args, expected=0):
        p = subprocess.run([compiler, 'build', source, *args], capture_output=True, text=True,
                           env={**os.environ, 'BHOPC_STD': str(repo / 'lib/std')}, timeout=30)
        assert p.returncode == expected, (args, p.returncode, p.stderr)
        return p.stderr

    source.write_text('''fn unused(s: str) usize { return s.len(); }
fn identity(x: i64) i64 { return x; }
@export("bhop_answer") pub fn answer(x: i64) i64 { return identity(x); }
@used fn retained() i64 { return identity(123); }
''')
    assert 'missing-main' in build('-o', exe, expected=1)
    build('--emit-obj', obj)
    data = obj.read_bytes()
    assert b'retained' in data and b'bhop_main' not in data and b'unused' not in data
    # Stand in for the hosted thread hooks, so an unmatched enter or a lost
    # attachment token fails even if the C-visible function result is right.
    shim = root / 'caller.c'
    shim.write_text('''#include <stdint.h>
extern int64_t bhop_answer(int64_t);
static int enters, leaves;
int bhop_export_enter(void) { ++enters; return 42; }
void bhop_export_leave(int token) { leaves += token; }
int main(void) { return bhop_answer(-123) != -123 || enters != 1 || leaves != 42; }
''')
    subprocess.run([os.environ.get('CC', 'cc'), shim, obj, '-o', exe], check=True)
    subprocess.run([exe], check=True, timeout=10)
    source.write_text('''struct Token { id: i64; }
fn Token.drop(mut self) {}
@used fn consume(t: move Token) i64 { return t.id; }
''')
    for target in ('x86_64-linux', 'aarch64-linux', 'aarch64-macos'):
        build('--target=' + target, '--emit-obj', obj)
        data = obj.read_bytes()
        assert b'Token_drop' in data and b'consume' in data and b'bhop_main' not in data
    source.write_text('fn unused() {}\n')
    assert 'missing-main' in build('--emit-obj', obj, expected=1)
    source.write_text('@export("same") fn a() {}\n@export("same") fn b() {}\n')
    assert 'duplicate' in build('--emit-obj', obj, expected=1)
    source.write_text('''@used var table: u32 = 0x12345678;
@used var workspace: u64 = 0;
@used let delta: i16 = -123;
@used let enabled: bool = true;
var ignored: u32 = 7;
''')
    for target in ('x86_64-linux', 'aarch64-linux', 'aarch64-macos'):
        build('--target=' + target, '--emit-obj', obj)
        data = obj.read_bytes()
        assert all(name in data for name in (b'table', b'workspace', b'delta', b'enabled'))
        assert b'ignored' not in data and b'bhop_' not in data
        assert b'\x78\x56\x34\x12' in data and b'\x85\xff' in data
    source.write_text('''struct Header { tag: u8; count: u32; values: [2]i16; }
@section("my_table") @used var header: Header = Header{ values = [_]i16{ -1, 23 }, count = 0x12345678, tag = 7 };
@used var workspace: [8192]u64;
@used once let answer: i32 = 1;
var value: i64 = 9;
let adjustment: i16 = -123;
@export("replace_value") pub fn replace_value(x: i64) i64 {
    unsafe { let old = value; value = x; return old; }
}
@export("negative") pub fn negative() bool { return adjustment < 0; }
@used let callback: extern fn(i64) i64 = replace_value;
''')
    for target in ('x86_64-linux', 'aarch64-linux', 'aarch64-macos'):
        build('--target=' + target, '--freestanding', '--emit-obj', obj)
        data = obj.read_bytes()
        assert all(name in data for name in (b'my_table', b'workspace', b'callback', b'answer'))
        assert b'\x07\0\0\0\x78\x56\x34\x12\xff\xff\x17\0' in data
        assert b'bhop_' not in data and len(data) < 65536
    build('--freestanding', '--emit-obj', obj)
    # The host linker must accept page/PC-relative references, a function
    # pointer and a retained BSS section larger than the entire object file.
    shim.write_text('''#include <stdint.h>
extern int64_t replace_value(int64_t);
extern _Bool negative(void);
int main(void) { return replace_value(-1) != 9 || replace_value(100) != -1 || !negative(); }
''')
    subprocess.run([os.environ.get('CC', 'cc'), shim, obj, '-o', exe], check=True)
    subprocess.run([exe], check=True, timeout=10)
    data = obj.read_bytes()
    for body, helper in [('fn narrow(x: i64) i32 { return x as i32; }', 'integer_cast'),
                         ('fn plus(x: i64) i64 { return x + 1; }', 'arithmetic')]:
        source.write_text('@used ' + body + '\n')
        err = build('--freestanding', '--emit-obj', obj, expected=1)
        assert 'freestanding-runtime' in err and helper in err, err
        assert obj.read_bytes() == data
    assert 'require --emit-obj' in build('--freestanding', '-o', exe, expected=2)
    for unsupported in ('@used let label: str = "not a static scalar";',
                        '@section("") @used var invalid: i64 = 1;',
                        '@section("mixed") @used var a: u32; @section("mixed") @used let b: u32 = 1;'):
        source.write_text(unsupported + '\n')
        assert 'unsupported-lowering' in build('--emit-obj', obj, expected=1)
        assert obj.read_bytes() == data

    source.write_text('''var state: i64;
fn initialize() i64 { unsafe { state = 42; } return 9; }
once let value: i64 = initialize();
task_local var number: i64 = 7;
pub fn main() i32 {
    if (number != 7) { return 1; }
    number = 23;
    if (number != 23) { return 2; }
    unsafe {
        if (state != 0) { return 3; }
        if (value != 9 || state != 42) { return 4; }
        state = 0;
        if (value != 9 || state != 0) { return 5; }
    }
    return 0;
}
''')
    build('-o', exe)
    subprocess.run([exe], check=True, timeout=10)
    assert 'freestanding-runtime' in build('--freestanding', '--emit-obj', obj, expected=1)
    assert obj.read_bytes() == data
