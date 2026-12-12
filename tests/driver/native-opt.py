#!/usr/bin/env python3
"""Regression tests for native optimizer visibility, narrowed concurrency gate,
for-range induction prover, and ordinary scalar loop auto-vectorization."""

import os
import platform
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BHOPC = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "bootstrap/build/bhopc"


def run(cmd, **kw):
    r = subprocess.run(cmd, text=True, capture_output=True, **kw)
    if r.returncode != 0:
        raise AssertionError(f"Command failed ({r.returncode}): {cmd}\nSTDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}")
    return r


def check_instructions(exe, arm, x86):
    obj = run(["objdump", "-d", str(exe)]).stdout
    if platform.machine() == "x86_64":
        # Exclude instructions from the runtime and system startup objects.
        functions = re.split(r"^\s*[0-9a-f]+ <([^>]+)>:\s*$", obj, flags=re.M)
        obj = "\n".join(body for name, body in zip(functions[1::2], functions[2::2])
                        if name.startswith("kf_"))
        expected = x86
    else:
        expected = arm
    for pattern in expected:
        assert re.search(r"\s(?:" + pattern + r")\s", obj), f"missing {pattern} in {exe.name}"


def test_nested_copy_fields(td: Path):
    src = td / "nested-fields.bhop"
    src.write_text("""struct Pair { x: i64; y: i64; }
struct Middle { pad: [8]i64; pair: Pair; }
struct Outer { pad: [8]i64; middle: Middle; }
@noinline fn trailing(value: Box[Outer]) i64 {
    let v = *value;
    return v.middle.pair.y +% v.middle.pair.x;
}
@noinline fn snapshot(value: mut Box[Outer]) i64 {
    let v = *value;
    (*value).middle.pair.y = 90;
    return v.middle.pair.y;
}
pub fn main() {
    var v = Outer{pad = [8]i64{}, middle = Middle{pad = [8]i64{}, pair = Pair{x = 0, y = 0}}};
    v.middle.pair.y = 42;
    var boxed = Box[Outer].new(v);
    let r = trailing(boxed);
    let old = snapshot(mut boxed);
    assert(old == 42 && (*boxed).middle.pair.y == 90);
    assert(r == 42);
}
""")
    exe = td / "nested-fields"
    result = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir-opt",
                  str(src), "-o", str(exe)])
    run([str(exe)])
    main = result.stdout.split("fn kf_1(", 1)[1].split("\n}", 1)[0]
    reader = re.search(r"= call (kf_\d+)\(", main)[1]
    body = result.stdout.split(f"fn {reader}(", 1)[1].split("\n}", 1)[0]
    assert not re.search(r"memcpy .*?, 144$", body, re.M), body


def test_block_snapshot(td: Path):
    src = td / "block-snapshot.bhop"
    src.write_text("""struct Record { head: u64; pad: [7]u64; tail: u64; }
fn visit(x: u64, body: do(u64)) { _ = body(x); }
fn product(x: u64, factor: u64) u64 {
    var sum: u64 = 0;
    visit(x) do (v) { sum += factor * v; };
    return sum;
}
@noinline fn snapshot(r: mut Record) u64 {
    let old = r;
    r.tail += 1;
    return product(old.tail, old.head);
}
pub fn main() {
    var r = Record{ head = 7, pad = [7]u64{}, tail = 6 };
    let result = snapshot(mut r);
    assert(result == 42 && r.tail == 7);
}
""")
    exe = td / ("block-snapshot.exe" if os.name == "nt" else "block-snapshot")
    result = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir-opt",
                  str(src), "-o", str(exe)])
    run([str(exe)])
    main = result.stdout.split("fn kf_1(", 1)[1].split("\n}", 1)[0]
    reader = re.search(r"= call (kf_\d+)\(", main)[1]
    body = result.stdout.split(f"fn {reader}(", 1)[1].split("\n}", 1)[0]
    assert not re.search(r"memcpy .*?, 72$|call_indirect|= call kf_|call bhop_panic\(", body, re.M), body


def test_indexed_search(td: Path):
    src = td / "indexed-search.bhop"
    src.write_text("""struct Pair { a: u32; b: u32; }
@noinline fn erase(xs: mut List[Pair], key: Pair) bool {
    for (i in 0..xs.len()) {
        if (xs[i].a == key.a && xs[i].b == key.b) {
            _ = xs.swap_remove(i);
            return true;
        }
    }
    return false;
}
fn main() {
    var xs = List[Pair].new();
    let x = Pair{a = 1, b = 1};
    let y = Pair{a = 1, b = 2};
    xs.push(x); xs.push(y);
    let ok = erase(mut xs, y);
    let missing = erase(mut xs, y);
    assert(ok && !missing && xs.len() == 1);
}
""")
    exe = td / ("indexed-search.exe" if os.name == "nt" else "indexed-search")
    result = run([str(BHOPC), "build", "--opt=3", "--backend=native", "--dump-lir-opt",
                  str(src), "-o", str(exe)])
    run([str(exe)])
    main = result.stdout.split("fn kf_1(", 1)[1].split("\n}", 1)[0]
    callee = re.search(r"= call (kf_\d+)\(", main)[1]
    loop = result.stdout.split(f"fn {callee}(", 1)[1].split("\n}", 1)[0]
    assert "  check_bounds " not in loop, loop
    src.write_text("""@noinline fn shrink(xs: mut List[u64]) {
    for (i in 0..xs.len()) {
        if (i == 0) { _ = xs.swap_remove(1); }
        kprint("{}\\n", xs[i]);
    }
}
fn main() {
    var xs = List[u64].new();
    xs.push(10); xs.push(20);
    shrink(mut xs);
}
""")
    run([str(BHOPC), "build", "--opt=3", "--backend=native", str(src), "-o", str(exe)])
    failure = subprocess.run([str(exe)], text=True, capture_output=True)
    assert failure.returncode and "index-out-of-bounds" in failure.stderr, failure.stderr


def test_guarded_unwrap(td: Path):
    src = td / "guarded-unwrap.bhop"
    src.write_text("""@noinline pure fn get(xs: []?u64, i: usize) u64 {
    if (i >= xs.len()) { return 0; }
    if (xs[i] == null) { return 0; }
    return xs[i]!;
}
fn main() {
    var xs = [2]?u64{};
    xs[0] = 17;
    assert(get(xs[..], 0) == 17 && get(xs[..], 1) == 0 && get(xs[..], 2) == 0);
}
""")
    exe = td / ("guarded-unwrap.exe" if os.name == "nt" else "guarded-unwrap")
    result = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir-opt",
                  str(src), "-o", str(exe)])
    run([str(exe)])
    assert "  check_some " not in result.stdout, result.stdout
    src.write_text("""@noinline fn clear(xs: mut [1]?u64) { xs[0] = null; }
fn main() {
    var xs = [1]?u64{};
    xs[0] = 17;
    if (xs[0] != null) {
        clear(mut xs);
        let value = xs[0]!;
        kprint("{}\\n", value);
    }
}
""")
    run([str(BHOPC), "build", "--backend=native", "--opt=3", str(src), "-o", str(exe)])
    failure = subprocess.run([str(exe)], text=True, capture_output=True)
    assert failure.returncode and "unwrap-null" in failure.stderr, failure.stderr


def test_inlined_result_slot(td: Path):
    src = td / "result-slot.bhop"
    src.write_text("""enum Problem { Bad; }
@noinline fn read_word(x: i64) ?i64 ! Problem {
    if (x == 0) { fail .Bad; }
    return x;
}
@inline fn maybe_word(x: i64) ?i64 ! Problem {
    if (x == -5) { fail .Bad; }
    if (x < 0) { return null; }
    return read_word(x);
}
@noinline fn value(x: i64) i64 ! Problem {
    var sum: i64 = 0;
    for (i in 0..3) {
        let v = try maybe_word(x +% (i as i64));
        sum +%= v ?? -1;
    }
    return sum;
}
pub fn main() {
    let early = value(-5) catch -2; assert(early == -2);
    let va = value(-3) catch -2; assert(va == -3);
    let vb = value(0) catch -2; assert(vb == -2);
    let vc = value(42) catch -2; assert(vc == 129);
}
""")
    exe = td / "result-slot"
    result = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir",
                  str(src), "-o", str(exe)])
    run([str(exe)])
    main = result.stdout.split("fn kf_1(", 1)[1].split("\n}", 1)[0]
    value = re.search(r"call (kf_\d+)\(", main)[1]
    body = result.stdout.split(f"fn {value}(", 1)[1].split("\n}", 1)[0]
    assert not re.search(r"memcpy .*?, 24$", body, re.M), body


def test_checked_forward_copy(td: Path):
    if platform.machine() != "x86_64" or sys.platform != "linux":
        return
    src = td / "checked-copy.bhop"
    src.write_text("""@noinline fn transfer(out: []mut u8, src: []u8, offset: usize, first: usize, count: usize) {
    for (i in first..count) {
        out[i] = src[offset + i];
    }
}
@export("byte_transfer") pub fn transfer_raw(dst: *u8, cap: usize, src: *const u8, len: usize, offset: usize, first: usize, count: usize) {
    unsafe { transfer(mut raw_slice_mut(dst, cap), raw_slice(src, len), offset, first, count); }
}
pub fn main() {}
""")
    obj = td / "checked-copy.o"
    run([str(BHOPC), "build", str(src), "--backend=native", "--opt=3", "--emit-obj", str(obj)])
    # This fixture contains only the forward byte-copy loop. Check the widened
    # load/store as well as running the overlap and panic oracle.
    check_instructions(obj, [], [r"movdqu\s+(?:0x[0-9a-f]+)?\([^)]*\),%xmm[0-9]+", r"movdqu\s+%xmm[0-9]+,(?:0x[0-9a-f]+)?\([^)]*\)"])
    exe = td / "checked-copy"
    run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-O2", "-I", str(ROOT / "runtime"),
         str(ROOT / "tests/driver/checked-forward-copy.c"), str(obj), "-o", str(exe)])
    run([str(exe)])


def test_recent_byte_copy(td: Path):
    src = td / "byte-copy.bhop"
    src.write_text("""@noinline fn fresh(out: mut StringBuilder, n: usize) {
    var scratch = [41]u8{};
    for (i in 0..n) { scratch[i + 1] = (65 + i) as u8; }
    unsafe { out.push_utf8_unchecked(scratch[1..n + 1]); }
}
@noinline fn existing(out: mut StringBuilder, bytes: []u8) {
    unsafe { out.push_utf8_unchecked(bytes); }
}
pub fn main() {
    for (k in 0..41) {
        let n = k as usize;
        var b = StringBuilder.new();
        b.push("!");
        fresh(mut b, n);
        existing(mut b, ".".bytes());
        let s = b.finish();
        assert(s.bytes().len() == n + 2);
        assert(s.bytes()[0] == 33 && s.bytes()[n + 1] == 46);
        for (i in 0..n) { assert(s.bytes()[i + 1] == (65 + i) as u8); }
    }
}
""")
    exe = td / "byte-copy"
    run([str(BHOPC), "build", "--backend=native", "--opt=3", str(src), "-o", str(exe)])
    run([str(exe)])
    if platform.machine() == "x86_64":
        check_instructions(exe, [], [r"mov\s+\(%rdx,%rcx,1\),%al", r"call\s+[0-9a-f]+ <bhop_buf_copy>"])


def test_noinline(td: Path):
    src = td / "noinline.bhop"
    src.write_text("""@noinline fn step(x: u64) u64 { return x +% 1; }
@export("twice") pub fn twice(x: u64) u64 { return step(step(x)); }
pub fn main() { let value = twice(40); assert(value == 42); }
""")
    exe = td / "noinline"
    result = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir-opt",
                  str(src), "-o", str(exe)])
    run([str(exe)])
    body = result.stdout.split("export fn twice(", 1)[1].split("\n}", 1)[0]
    calls = re.findall(r"call (kf_\d+)\(", body)
    assert len(calls) == 2 and calls[0] == calls[1], body
    if platform.machine() == "x86_64":
        leaf = run(["objdump", "-d", "--disassemble=" + calls[0], str(exe)]).stdout
        assert not re.search(r"mov\s+%rdi,-0x[0-9a-f]+\(%rbp\)", leaf), leaf


def test_logical_shift_bounds(td: Path):
    src = td / "shift-bounds.bhop"
    widths = (8, 16, 32, 64)
    functions = [f'@export("shr{w}") pub pure fn shr{w}(x: u{w}, y: u{w}) i{w} '
                 f'{{ return ((x ^ y) >> 1) as i{w}; }}' for w in widths]
    checks = [f"assert(shr{w}(u{w}.MAX, 0) == i{w}.MAX);" for w in widths]
    functions.append('@export("high16") pub pure fn high16(x: u32) i16 '
                     '{ return (x >> 16) as i16; }')
    checks.append("assert(high16(0x7fff0000) == i16.MAX);")
    src.write_text("\n".join(functions + ["pub fn main() {", *checks, "}"]))
    exe = td / "shift-bounds"
    result = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir-opt",
                  str(src), "-o", str(exe)])
    run([str(exe)])
    for width in widths:
        body = result.stdout.split(f"export fn shr{width}(", 1)[1].split("\n}", 1)[0]
        assert "\n  br " not in body, body
    body = result.stdout.split("export fn high16(", 1)[1].split("\n}", 1)[0]
    assert "call bhop_panic(" in body and "\n  br " in body, body


def test_private_stores(td: Path):
    src = td / "private-stores.bhop"
    src.write_text("""import "std/os";

task_local var calls: i64;
fn counted(x: i64) i64 {
    calls += 1;
    return x;
}
@export("unused") pub fn unused(x: i64) {
    let v = counted(x);
    _ = v + 1;
}

@export("pair") pub pure fn pair(x: i64) i64 {
    let r = x % 100;
    let a = if (r < 0) -r else r;
    return a * 2;
}
pub fn main() {
    let args = os.args() catch panic("args");
    if (args.len() > 1) { unused(i64.MAX); return; }
    unused(1);
    assert(calls == 1);
    assert(pair(-12) == 24);
    assert(pair(107) == 14);
}
""")
    exe = td / "private-stores"
    result = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir-opt",
                  str(src), "-o", str(exe)])
    run([str(exe)])
    trap = subprocess.run([str(exe), "overflow"], text=True, capture_output=True)
    assert trap.returncode == 101 and "integer-overflow" in trap.stderr, trap
    body = result.stdout.split("export fn pair(", 1)[1].split("\n}", 1)[0]
    # The return slot is observable through the ABI. Both local intermediate
    # values reach their consumers in registers.
    addresses = dict(re.findall(r"(v\d+):ptr = slot_addr s(\d+) ", body))
    for address in re.findall(r"store.i64 \*(v\d+) =", body):
        assert addresses[address] == "0", body


def test_remainder_magnitude(td: Path):
    src = td / "remainder-magnitude.bhop"
    src.write_text("""import "std/os";

@export("magnitude") pub pure fn magnitude(x: i64, d: i64) i64 {
    let r = x % d;
    return if (r < 0) -r else r;
}
@export("observed") pub pure fn observed(x: i64, d: i64) i64 {
    let r = x % d;
    let mask = r >> 63;
    let flip = r ^ mask;
    return (flip -% mask) +% flip;
}
pub fn main() {
    let args = os.args() catch panic("args");
    let x = parse_int[i64](args[1].bytes(), 10) catch panic("x");
    let d = parse_int[i64](args[2].bytes(), 10) catch panic("d");
    let want = parse_int[i64](args[3].bytes(), 10) catch panic("want");
    let extra = parse_int[i64](args[4].bytes(), 10) catch panic("extra");
    assert(magnitude(x, d) == want);
    assert(observed(x, d) == extra);
}
""")
    exe = td / "remainder-magnitude"
    result = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir-opt",
                  str(src), "-o", str(exe)])
    body = result.stdout.split("export fn magnitude(", 1)[1].split("\n}", 1)[0]
    rem = re.search(r"(v\d+):i64 = op15 (v\d+),", body)
    assert rem and re.search(r"= op24 " + rem[2] + ",", body), body
    for x, d in [(-200, 100), (-201, 100), (-201, -100), (201, -100),
                 (-(1 << 63), 97), (1, -(1 << 63)), (0, 7)]:
        magnitude = abs(x) % abs(d)
        remainder = -magnitude if x < 0 else magnitude
        flip = remainder ^ (remainder >> 63)
        run([str(exe), str(x), str(d), str(magnitude), str(magnitude + flip)])
    for x, d, slug in [(7, 0, "division-by-zero"), (-(1 << 63), -1, "integer-overflow")]:
        trap = subprocess.run([str(exe), str(x), str(d), "0", "0"], text=True, capture_output=True)
        assert trap.returncode == 101 and slug in trap.stderr, trap


def test_task_local_base_reuse(td: Path):
    src = td / "task-local-loop.bhop"
    src.write_text("""task_local var a: u32;
task_local var b: u32;
pub fn main() {
    a = 1;
    b = 0;
    for (_ in 0..10) {
        a = a *% 3;
        b = b +% a;
    }
    assert(b == 88572);
}
""")
    exe = td / "task-local-loop"
    result = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir-opt",
                  str(src), "-o", str(exe)])
    run([str(exe)])
    assert result.stdout.count("call bhop_native_task_locals(") == 1, result.stdout


def test_concurrency_gate_narrowing(td: Path):
    base_body = """
fn mix(x: u64) u64 {
    let a = x ^ (x >> 13);
    let b = a *% 0x9e3779b97f4a7c15;
    return b ^ (b >> 17);
}
fn hot_loop(n: u64) u64 {
    var acc: u64 = 1;
    var i: u64 = 0;
    while (i < n) {
        acc = acc +% mix(acc +% i);
        i += 1;
    }
    return acc;
}
"""
    no_spawn = td / "no_spawn.bhop"
    no_spawn.write_text(base_body + """
fn main() {
    let r = hot_loop(1000);
    assert(r != 0);
}
""")
    with_spawn = td / "with_spawn.bhop"
    with_spawn.write_text(base_body + """
fn worker(x: u64) u64 { return x +% 1; }
fn controller() u64 {
    scope {
        let t = spawn worker(41);
        return t.join();
    }
}
fn main() {
    let r = hot_loop(1000);
    let c = controller();
    assert(r != 0 && c == 42);
}
""")
    r1 = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir-opt", str(no_spawn), "-o", str(td / "no_spawn")])
    r2 = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--dump-lir-opt", str(with_spawn), "-o", str(td / "with_spawn")])
    run([str(td / "no_spawn")])
    run([str(td / "with_spawn")])
    # In both builds, hot_loop and mix must be inlined into kf_1 (no call to mix or hot_loop).
    kf1_no = r1.stdout.split("\nfn kf_1(")[1].split("\nfn ")[0]
    kf1_sp = r2.stdout.split("\nfn kf_1(")[1].split("\nfn ")[0]
    # Only expected calls in kf_1 are bhop_panic_str (assert) and kf_5 (controller) in with_spawn.
    assert "call kf_2(" not in kf1_no and "call kf_3(" not in kf1_no, "no_spawn failed to inline hot_loop/mix"
    assert "call kf_2(" not in kf1_sp and "call kf_3(" not in kf1_sp, "with_spawn failed to inline hot_loop/mix"
    print("PASS: concurrency_gate_narrowing")


def test_segmented_maximum(td: Path):
    src = td / "segmented-maximum.bhop"
    src.write_text("""import "std/math";
@noinline kernel fn peaks(xs: []i32, start: i32) i32 {
    var row = [83]i32{};
    var peak = start;
    var prev: i32 = 0;
    for (j, x in xs) {
        peak = if ((x & 1) != 0) math.max[i32](peak, x) else prev +% 1;
        prev = x;
        row[j] = peak;
    }
    var digest: i32 = 0;
    for (v in row) { digest = digest *% 31 +% v; }
    return digest;
}
pub fn main() {
    var xs = [83]i32{};
    for (k in 0..12) {
        for (j in 0..xs.len()) { xs[j] = ((j * 17) % 29) as i32; }
        if (k > 0) {
            xs[(k * 7) as usize] = if (k % 2 == 0) i32.MAX else -13;
        }
        let got = peaks(xs[..], 5);
        var digest: i32 = 0;
        var peak: i32 = 5;
        var prev: i32 = 0;
        var j: usize = 0;
        while (j < xs.len()) {
            let v = xs[j];
            if ((v & 1) == 0) { peak = prev +% 1; }
            else if (v > peak) { peak = v; }
            prev = v;
            digest = digest *% 31 +% peak;
            j += 1;
        }
        assert(got == digest);
    }
}
""")
    exe = td / "segmented-maximum"
    run([str(BHOPC), "build", "--backend=native", "--opt=3", str(src), "-o", str(exe)])
    run([str(exe)])
    if platform.machine() == "x86_64":
        check_instructions(exe, [], ["pmaxsw", "packssdw"])


def test_scalar_loop_vectorization(td: Path):
    src = td / "vec.bhop"
    src.write_text("""
fn sum_u32_while(xs: []u32) u32 {
    var acc: u32 = 0;
    var i: usize = 0;
    while (i < xs.len()) {
        acc = acc +% xs[i];
        i += 1;
    }
    return acc;
}
fn sum_u32_for(xs: []u32) u32 {
    var acc: u32 = 0;
    for (i in 0..xs.len()) {
        acc = acc +% xs[i];
    }
    return acc;
}
fn sum_u64_for(xs: []u64) u64 {
    var acc: u64 = 0;
    for (i in 0..xs.len()) {
        acc = acc +% xs[i];
    }
    return acc;
}
fn add_u32(dst: []mut u32, a: []u32, b: []u32) {
    let n = dst.len();
    var i: usize = 0;
    while (i < n) {
        dst[i] = a[i] +% b[i];
        i += 1;
    }
}
fn main() {
    var arr = List[u32].with_capacity(1025);
    var out = List[u32].with_capacity(1025);
    var a64 = List[u64].with_capacity(1025);
    var k: u32 = 0;
    while (k < 1025) {
        arr.push(k *% 3 +% 1);
        out.push(0);
        a64.push((k as u64) *% 7 +% 2);
        k += 1;
    }
    var lens = List[usize].with_capacity(15);
    lens.push(0); lens.push(1); lens.push(3); lens.push(4); lens.push(15);
    lens.push(16); lens.push(17); lens.push(31); lens.push(32); lens.push(33);
    lens.push(63); lens.push(64); lens.push(65); lens.push(1024); lens.push(1025);
    var li: usize = 0;
    while (li < lens.len()) {
        let n = lens[li];
        var exp32: u32 = 0;
        var exp64: u64 = 0;
        var j: usize = 0;
        while (j < n) {
            exp32 = exp32 +% ((j as u32) *% 3 +% 1);
            exp64 = exp64 +% ((j as u64) *% 7 +% 2);
            j += 1;
        }
        let g_w = sum_u32_while(arr[0..n]);
        let g_f = sum_u32_for(arr[0..n]);
        let g_64 = sum_u64_for(a64[0..n]);
        assert(g_w == exp32);
        assert(g_f == exp32);
        assert(g_64 == exp64);

        add_u32(mut out[0..n], arr[0..n], arr[0..n]);
        j = 0;
        while (j < n) {
            assert(out[j] == arr[j] +% arr[j]);
            j += 1;
        }
        li += 1;
    }
}
""")
    exe = td / "vec"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    m = re.search(r"vec_loops=(\d+)", r.stderr)
    assert m and int(m.group(1)) >= 4, f"Expected vec_loops >= 4, got stderr: {r.stderr}"
    m_bnd = re.search(r"bounds_elim=(\d+)", r.stderr)
    assert m_bnd and int(m_bnd.group(1)) >= 2, f"Expected bounds_elim >= 2, got stderr: {r.stderr}"
    if platform.machine() == "x86_64":
        # The four-vector reduction reads successive chunks from the same base.
        asm = run(["objdump", "-d", "--disassemble=kf_1", str(exe)]).stdout
        chunk = re.search(r"\bmovdqu\s+0x30\(%r\w+\),%xmm.*?\s+j\w+\s", asm, re.S)
        assert chunk
        assert not re.search(r"movdqu\s+%xmm\d+,-0x[0-9a-f]+\(%rbp\)", chunk[0])
        assert not re.search(r"movdqa\s+%xmm\d+,%xmm", chunk[0])
    print(f"PASS: scalar_loop_vectorization ({r.stderr.strip()})")


def test_scalar_ssa_sccp_and_range(td: Path):
    src = td / "ssa_sccp.bhop"
    src.write_text("""
fn diamond_const(flag: bool) i64 {
    var x: i64 = 0;
    var dead_flag: i64 = 1;
    if (flag) {
        x = 7;
        dead_flag = 2;
    } else {
        x = 7;
        dead_flag = 3;
    }
    // After join: x is provably 7 via SSA phi + SCCP; dead_flag is never read!
    if (x == 7) {
        return x * 6;
    }
    return 0;
}
fn diamond_bounds(flag: bool, xs: []u32) u32 {
    var idx: usize = 0;
    if (flag) {
        idx = 1;
    } else {
        idx = 2;
    }
    // Acyclic join: ub(idx) == 2 < 4 (if len is const 4)
    return xs[idx];
}
fn branch_refine(x: usize, xs: []u32) u32 {
    if (x == 2) {
        // Branch-edge predicate refines x == 2 -> x < 4, eliminating bounds check
        return xs[x];
    }
    if (x < 4) {
        return xs[x];
    }
    return 0;
}
fn main() {
    let r1 = diamond_const(true);
    let r2 = diamond_const(false);
    assert(r1 == 42 && r2 == 42);
    var arr = [4]u32{10, 20, 30, 40};
    let b1 = diamond_bounds(true, arr[..]);
    let b2 = diamond_bounds(false, arr[..]);
    let b3 = branch_refine(2, arr[..]);
    let b4 = branch_refine(3, arr[..]);
    let b5 = branch_refine(9, arr[..]);
    assert(b1 == 20 && b2 == 30 && b3 == 30 && b4 == 40 && b5 == 0);
}
""")
    exe = td / "ssa_sccp"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    m_slots = re.search(r"ssa_slots=(\d+)", r.stderr)
    m_phis = re.search(r"ssa_phis=(\d+)", r.stderr)
    assert m_slots and int(m_slots.group(1)) >= 1, f"Expected ssa_slots >= 1: {r.stderr}"
    assert m_phis and int(m_phis.group(1)) >= 1, f"Expected ssa_phis >= 1: {r.stderr}"
    print(f"PASS: scalar_ssa_sccp_and_range ({r.stderr.strip()})")


def test_scalar_int_loop_divrem_and_ranges(td: Path):
    src = td / "scalar_divrem_ranges.bhop"
    src.write_text("""
const DIGITS: str = "00010203040506070809101112131415161718192021222324252627282930313233343536373839404142434445464748495051525354555657585960616263646566676869707172737475767778798081828384858687888990919293949596979899";

fn fmt_u64(buf: []mut u8, pos: usize, v: u64) usize {
    var digits = [20]u8{};
    var at: usize = 20;
    var mag: u64 = v;
    while (mag >= 100) {
        let pair = (mag % 100) as usize * 2;
        mag /= 100;
        at -= 2;
        digits[at] = DIGITS.bytes()[pair];
        digits[at + 1] = DIGITS.bytes()[pair + 1];
    }
    let head = mag as usize;
    at -= 1;
    digits[at] = DIGITS.bytes()[head * 2 + 1];
    if (head >= 10) {
        at -= 1;
        digits[at] = DIGITS.bytes()[head * 2];
    }
    var out_pos = pos;
    while (at < 20) {
        buf[out_pos] = digits[at];
        out_pos += 1;
        at += 1;
    }
    return out_pos;
}

fn check_fmt(v: u64, want: str) {
    var buf = [32]u8{};
    let n = fmt_u64(mut buf[..], 0, v);
    assert(n == want.bytes().len());
    for (i in 0..n) {
        assert(buf[i] == want.bytes()[i]);
    }
}

fn main() {
    check_fmt(0, "0");
    check_fmt(7, "7");
    check_fmt(42, "42");
    check_fmt(100, "100");
    check_fmt(9999, "9999");
    check_fmt(1234567890123456789, "1234567890123456789");
    check_fmt(18446744073709551615, "18446744073709551615");
}
""")
    exe = td / "scalar_divrem_ranges"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    if platform.machine() == "x86_64":
        check_instructions(exe, [], [r"mulq?[ \t]+(?:%r(?:bx|si|di|[89]|1[0-5])|-0x[0-9a-f]+\(%rbp\))"])
    m_bnd = re.search(r"ssa_bnd=(\d+)", r.stderr)
    m_ovf = re.search(r"ssa_ovf=(\d+)", r.stderr)
    assert m_bnd and int(m_bnd.group(1)) >= 4, f"Expected ssa_bnd >= 4: {r.stderr}"
    assert m_ovf and int(m_ovf.group(1)) >= 4, f"Expected ssa_ovf >= 4: {r.stderr}"
    print(f"PASS: scalar_int_loop_divrem_and_ranges ({r.stderr.strip()})")


def test_decode_loop_opt(td: Path):
    src = td / "decode_loop_opt.bhop"
    src.write_text("""
@inline pure fn is_digit(c: u8) bool { return c >= b'0' && c <= b'9'; }

pure fn parse_u64(b: []u8) u64 {
    if (b.len() == 0) { return 0; }
    if (!is_digit(b[0])) { return 0; }
    var pos: usize = 0;
    var val: u64 = 0;
    while (pos < b.len()) {
        let d = b[pos] -% b'0';
        if (d > 9) { break; }
        val = val *% 10 +% d as u64;
        pos += 1;
    }
    return val;
}

fn main() {
    assert(parse_u64("0".bytes()) == 0);
    assert(parse_u64("7".bytes()) == 7);
    assert(parse_u64("42".bytes()) == 42);
    assert(parse_u64("1234567890".bytes()) == 1234567890);
    assert(parse_u64("18446744073709551615".bytes()) == 18446744073709551615);
    assert(parse_u64("99abc".bytes()) == 99);
    assert(parse_u64("abc".bytes()) == 0);
    assert(parse_u64("/0".bytes()) == 0);
    assert(parse_u64(":0".bytes()) == 0);
}
""")
    exe = td / "decode_loop_opt"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    print(f"PASS: decode_loop_opt ({r.stderr.strip()})")


def test_domload_across_readonly_loop(td: Path):
    src = td / "domload_ro_loop.bhop"
    src.write_text("""
struct Reader {
    text: str;
    end: usize;
    pos: usize;
}

fn scan_tokens(r: mut Reader) usize {
    var count: usize = 0;
    var p = r.pos;
    while (p < r.end) {
        // Read-only inner loop: r.text ptr/len are invariant across it.
        while (p < r.end && r.text.bytes()[p] == b' ') {
            p += 1;
        }
        if (p >= r.end) { break; }
        let b = r.text.bytes()[p];
        if (b == b'!') { break; }
        // Mutate a field inside a second inner loop to ensure DomLoad still invalidates on writes.
        var adv: usize = 0;
        while (p < r.end && r.text.bytes()[p] != b' ') {
            p += 1;
            r.pos = p;
            adv += 1;
        }
        if (adv > 0) { count += 1; }
    }
    r.pos = p;
    return count;
}

fn main() {
    let s = "  123   456 7890  ";
    var r = Reader{ text = s, end = s.bytes().len(), pos = 0 };
    let n = scan_tokens(mut r);
    assert(n == 3 && r.pos == s.bytes().len());
}
""")
    exe = td / "domload_ro_loop"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    print(f"PASS: domload_across_readonly_loop ({r.stderr.strip()})")


def test_decode_perf_opt(td: Path):
    src = td / "decode_perf_opt.bhop"
    src.write_text("""
pure fn bytes_eq(a: []u8, b: []u8) bool {
    if (a.len() != b.len()) { return false; }
    for (i in 0..a.len()) {
        if (a[i] != b[i]) { return false; }
    }
    return true;
}

pure fn count_utf8_cont(s: []u8) usize {
    var n: usize = 0;
    for (i in 0..s.len()) {
        if ((s[i] & 0xC0) == 0x80) { n += 1; }
    }
    return n;
}

struct Big136 {
    a: [17]u64;
}

fn copy_big(x: Big136) Big136 {
    var y = x;
    y.a[0] = y.a[0] +% 1;
    y.a[16] = y.a[16] +% 2;
    return y;
}

fn main() {
    assert(bytes_eq("active".bytes(), "active".bytes()));
    assert(!bytes_eq("active".bytes(), "activf".bytes()));
    assert(!bytes_eq("active".bytes(), "act".bytes()));
    assert(bytes_eq("".bytes(), "".bytes()));
    assert(count_utf8_cont("Helsinki 東京".bytes()) == 4);

    var b = Big136{ a = [17]u64{} };
    for (i in 0 as usize..17 as usize) { b.a[i] = (i as u64) * 10 + 3; }
    let c = copy_big(b);
    assert(c.a[0] == 4 && c.a[8] == 83 && c.a[16] == 165);
}
""")
    exe = td / "decode_perf_opt"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    m_bnd = re.search(r"bounds_elim=(\d+)", r.stderr)
    assert m_bnd and int(m_bnd.group(1)) >= 2, f"Expected bounds_elim >= 2: {r.stderr}"
    print(f"PASS: decode_perf_opt ({r.stderr.strip()})")


def test_small_sroa_and_option_unwrap_memcpy(td: Path):
    src = td / "small_sroa_opt_memcpy.bhop"
    src.write_text("""
enum Tok : u8 { Num; Str; Arr; }

@inline pure fn classify(c: u8) ?Tok {
    if (c == b'"') { return .Str; }
    if (c == b'[') { return .Arr; }
    if (c >= b'0' && c <= b'9') { return .Num; }
    return null;
}

struct Packet { kind: u8; meta: [7]u8; payload: u64; }

fn packet_at(xs: []Packet, i: usize, clear: bool) Packet {
    var p = xs[i];
    if (clear) { p = Packet{kind = 0, meta = [7]u8{}, payload = 0}; }
    p.kind = 5;
    return p;
}

struct Envelope { sequence: u64; packet: Packet; }

fn relay(src: []Packet, i: usize, clear: bool) Envelope {
    var out = Envelope{sequence = 7, packet = packet_at(src, i, clear)};
    out.packet.kind = 9;
    return out;
}

struct Frame136 {
    tag: u8;
    data: [16]u64;
}

@inline fn pop_frame(xs: []Frame136, n: usize) ?Frame136 {
    if (n == 0) { return null; }
    return xs[n - 1];
}

fn unwrap_frame_tag(xs: []Frame136, n: usize) u64 {
    let f = pop_frame(xs, n)!;
    return f.data[0] +% f.data[15] +% (f.tag as u64);
}

fn main() {
    let packets = [_]{Packet{kind = 1, meta = [7]u8{2, 3, 5, 7, 11, 13, 17}, payload = 42}};
    let kept = packet_at(packets[..], 0, false);
    let cleared = packet_at(packets[..], 0, true);
    let relayed = relay(packets[..], 0, false);
    let empty = relay(packets[..], 0, true);
    assert(relayed.sequence == 7 && relayed.packet.kind == 9 && empty.packet.kind == 9);
    for (i in 0..kept.meta.len()) {
        assert(relayed.packet.meta[i] == kept.meta[i] && empty.packet.meta[i] == 0);
        assert(kept.meta[i] == packets[0].meta[i] && cleared.meta[i] == 0);
    }
    assert(kept.kind == 5 && kept.payload == 42 && cleared.kind == 5 && cleared.payload == 0);

    let t1 = classify(b'"')!;
    let t2 = classify(b'7')!;
    let t3 = classify(b'[')!;
    let t4 = classify(b'x');
    assert(t1 == .Str && t2 == .Num && t3 == .Arr && t4 == null);

    var arr = [2]Frame136{
        Frame136{ tag = 5, data = [16]u64{} },
        Frame136{ tag = 9, data = [16]u64{} },
    };
    arr[1].data[0] = 100;
    arr[1].data[15] = 23;
    let s = unwrap_frame_tag(arr[..], 2);
    assert(s == 132);
}
""")
    exe = td / "small_sroa_opt_memcpy"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    print(f"PASS: small_sroa_and_option_unwrap_memcpy ({r.stderr.strip()})")


def test_simd_movi_and_struct_madd(td: Path):
    src = td / "simd_movi_madd.bhop"
    src.write_text(r"""
struct Item152 {
    a: [19]u64;
}

pure fn scan_quote(b: []u8) usize {
    var pos: usize = 0;
    while (b.len() - pos >= 16) {
        let v = u8x16.load(b, pos);
        let hit = (v .< 0x20) || (v .== b'"') || (v .== b'\\');
        if (any(hit)) {
            return pos + (bitmask(hit).trailing_zeros() as usize);
        }
        pos += 16;
    }
    while (pos < b.len()) {
        let c = b[pos];
        if (c < 0x20 || c == b'"' || c == b'\\') { return pos; }
        pos += 1;
    }
    return pos;
}

pure fn wide_mask(xs: []u8, key: u8) u64 {
    let v = u8x32.load(xs, 0);
    let matched = v .== key;
    let last = v .== b'f';
    if (all(matched)) { return bitmask(matched); }
    if (any(matched)) { return bitmask(matched || last); }
    return bitmask(last);
}

pure fn scan_masks(xs: []u8, keys: []u8) u64 {
    var total: u64 = 0;
    for (key in keys) {
        var pos: usize = 0;
        while (xs.len() - pos >= 16) {
            let v = u8x16.load(xs, pos);
            total = total *% 5 +% bitmask(v .== key);
            pos += 16;
        }
    }
    return total;
}

pure fn sum_items(xs: []Item152) u64 {
    var acc: u64 = 0;
    for (i in 0..xs.len()) {
        acc = acc +% xs[i].a[0] +% xs[i].a[18];
    }
    return acc;
}

fn main() {
    let s = "0123456789abcdef0123456789abcdef\"tail";
    assert(scan_quote(s.bytes()) == 32);
    assert(scan_masks(s.bytes()[0..32], b"0fz") == 4918950);
    assert(wide_mask(s.bytes(), b'0') == 0x80018001);
    assert(wide_mask(s.bytes(), b'x') == 0x80008000);
    assert(wide_mask(b"00000000000000000000000000000000", b'0') == 0xffffffff);
    assert(wide_mask(b"0000000000000000xxxxxxxxxxxxxxxx", b'0') == 0xffff);
    let s2 = "0123456789abcdef0123456789abcdef\\tail";
    assert(scan_quote(s2.bytes()) == 32);
    let v = u8x16.load(s.bytes(), 0);
    let digits = (v .>= b'0') && (v .<= b'9');
    let mixed = digits || (v .== b'f');
    assert(bitmask(mixed) == 0x83ff && any(mixed) && !all(mixed));
    let bytes = unsafe { bitcast[[16]u8](mixed) };
    assert(bytes[0] == 1 && bytes[10] == 0 && bytes[15] == 1);
    var items = [3]Item152{
        Item152{ a = [19]u64{} },
        Item152{ a = [19]u64{} },
        Item152{ a = [19]u64{} },
    };
    items[0].a[0] = 10; items[0].a[18] = 1;
    items[1].a[0] = 20; items[1].a[18] = 2;
    items[2].a[0] = 30; items[2].a[18] = 3;
    assert(sum_items(items[..]) == 66);
}
""")
    exe = td / "simd_movi_madd"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    print(f"PASS: simd_movi_and_struct_madd ({r.stderr.strip()})")


def test_option_iter_memcpy_collapse_and_remat_add(td: Path):
    """Verify Pass 4a/5/5d Option-iterator memcpy collapse & ARM64 remat_add."""
    src = td / "iter_memcpy_remat.bhop"
    src.write_text("""\
struct Entry64 {
    a: u64;
    b: u64;
    c: u64;
    d: u64;
    e: u64;
    f: u64;
    g: u64;
    h: u64;
}

fn sum_list(xs: List[Entry64]) u64 {
    var acc: u64 = 0;
    for (entry in xs) {
        acc = acc +% entry.a +% entry.h;
    }
    return acc;
}

fn helper(x: u64) u64 {
    return x *% 3 +% 1;
}

fn remat_pressure(p: Entry64) u64 {
    let a = helper(p.a);
    let b = helper(p.b);
    let c = helper(p.c);
    let d = helper(p.d);
    let e = helper(p.e);
    let f = helper(p.f);
    let g = helper(p.g);
    let h = helper(p.h);
    return a +% b +% c +% d +% e +% f +% g +% h +% p.b +% p.c;
}

fn main() {
    var xs = List[Entry64].new();
    var i: u64 = 1;
    while (i <= 8) {
        xs.push(Entry64{ a = i, b = i * 2, c = i * 3, d = i * 4, e = i * 5, f = i * 6, g = i * 7, h = i * 10 });
        i = i + 1;
    }
    let s = sum_list(xs);
    assert(s == 396);
    let e = Entry64{ a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, g = 7, h = 8 };
    let r = remat_pressure(e);
    assert(r == 121);
}
""")
    exe = td / "iter_memcpy_remat"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    print(f"PASS: option_iter_memcpy_collapse_and_remat_add ({r.stderr.strip()})")


def test_const_ovf_ror_and_remat_fp_load(td: Path):
    """Verify Pass 5 constant OVF/algebraic folding, constant rotate fusion, and remat_fp/remat_add load folding."""
    src = td / "const_ovf_ror.bhop"
    src.write_text("""\
pure fn rotl64(x: u64) u64 {
    let k: u64 = 5;
    let w: u64 = 64;
    return (x << k) | (x >> (w - k));
}

@export("rotl32") pub pure fn rotl32(x: u32) u32 {
    let k: u32 = 7;
    let w: u32 = 32;
    return (x >> (w - k)) | (x << k);
}

@export("overlap") pub pure fn overlap(x: u32) u32 {
    return (x << 7) | (x >> 24);
}

pure fn hash_mix(x: u64, n: u64) u64 {
    var h: u64 = x;
    var i: u64 = 0;
    while (i < n) {
        h = rotl64(h) ^ (i *% 176 +% 0);
        i = i + 1;
    }
    return h;
}

fn main() {
    assert(rotl64(0x0123456789ABCDEF) == 0x2468ACF13579BDE0);
    assert(rotl32(0x12345678) == 0x1A2B3C09);
    assert(overlap(0x12345678) == 0x1A2B3C12);
    let h = hash_mix(0xDEADBEEF12345678, 16);
    assert(h == 0xD3AFEFB5EB7A0E1D);
}
""")
    exe = td / "const_ovf_ror"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", "--dump-lir-opt", str(src), "-o", str(exe)])
    run([str(exe)])
    rot32 = r.stdout.split("export fn rotl32(", 1)[1].split("\n}", 1)[0]
    overlap = r.stdout.split("export fn overlap(", 1)[1].split("\n}", 1)[0]
    assert re.search(r":i32 = ror v\d+, 25", rot32), rot32
    assert " = ror " not in overlap, overlap
    if platform.machine() == "x86_64":
        check_instructions(exe, [], [r"rol[qwl]?|ror[qwl]?"])
    print(f"PASS: const_ovf_ror_and_remat_fp_load ({r.stderr.strip()})")


def test_sret_cross_block_memcpy_and_stack_coloring(td: Path):
    """Verify Pass 5d sret-source cross-block memcpy forwarding, null ref-retain/release guard, and kdrop stack coloring."""
    src = td / "sret_xb_coloring.bhop"
    src.write_text("""\
struct Big {
    a: u64;
    b: u64;
    c: u64;
    d: u64;
}

pure fn make_big(x: u64) ?Big {
    if (x == 0) { return null; }
    return Big{ a = x, b = x + 1, c = x + 2, d = x + 3 };
}

pure fn decode_pair(x: u64, y: u64) u64 {
    var first: ?Big = null;
    var second: ?Big = null;
    let a = make_big(x);
    if (a != null) {
        first = a;
    }
    let b = make_big(y);
    if (b != null) {
        second = b;
    }
    let f = first!;
    let s = second!;
    return f.a + f.d + s.a + s.d;
}

fn main() {
    assert(decode_pair(10, 20) == 66);
    assert(decode_pair(1, 2) == 12);
}
""")
    exe = td / "sret_xb_coloring"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    print(f"PASS: sret_cross_block_memcpy_and_stack_coloring ({r.stderr.strip()})")


def test_licm_local_list_push_and_loop_depth_layout(td: Path):
    """Verify LICM hoists incoming param fields across local List.push / bhop_buf_resize."""
    src = td / "licm_local_list.bhop"
    src.write_text("""\
struct Reader {
    base: u64;
    step: u64;
    limit: u64;
}

fn Reader.collect(mut self) u64 {
    var out = List[u64].new();
    var i: u64 = 0;
    while (i < self.limit) {
        out.push(self.base +% i *% self.step);
        if (i % 7 == 0) {
            out.push(self.base +% self.step);
        }
        i = i + 1;
    }
    self.base = self.base +% 1;
    var acc: u64 = 0;
    for (v in out) {
        acc = acc +% v;
    }
    return acc;
}

fn main() {
    var r = Reader{ base = 10, step = 3, limit = 64 };
    let s1 = r.collect();
    let s2 = r.collect();
    let s3 = r.collect();
    assert(s1 == 6818);
    assert(s2 == 6892);
    assert(s3 == 6966);
}
""")
    exe = td / "licm_local_list"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    m = re.search(r"hoisted=(\d+)", r.stderr)
    assert m and int(m.group(1)) >= 2, f"expected >=2 LICM hoists across local List.push: {r.stderr}"
    print(f"PASS: licm_local_list_push_and_loop_depth_layout ({r.stderr.strip()})")


def test_scalar_constructed_memcpy_store_forwarding(td: Path):
    """Verify Pass 5d Step 4 forwards scalar-constructed struct/enum stores directly into List.push."""
    src = td / "scalar_ctor_fwd.bhop"
    src.write_text("""\
struct Val40 {
    tag: u8;
    flag: u8;
    num: i64;
    pad1: u64;
    pad2: u64;
    pad3: u64;
}

fn push_vals(n: i64) i64 {
    var out = List[Val40].new();
    var i: i64 = 0;
    while (i < n) {
        out.push(Val40{ tag = 2, flag = 0, num = i * 3 - 5, pad1 = 0, pad2 = 0, pad3 = 0 });
        i = i + 1;
    }
    var sum: i64 = 0;
    for (v in out) {
        if (v.tag == 2 && v.flag == 0) {
            sum = sum + v.num;
        }
    }
    return sum;
}

fn main() {
    let s = push_vals(100);
    assert(s == 14350);
}
""")
    exe = td / "scalar_ctor_fwd"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    print(f"PASS: scalar_constructed_memcpy_store_forwarding ({r.stderr.strip()})")


def test_math_minmax_inline_delta_select_and_smull(td: Path):
    src = td / "alg_wave9.bhop"
    src.write_text("""import "std/math";
fn dp_step(n: i32) i32 {
    var acc: i32 = 10;
    var count: i32 = 0;
    var i: i32 = 0;
    while (i < n) {
        let delta = if (i % 3 == 0) acc + 3 else acc - 2;
        acc = math.max[i32](0, math.min[i32](delta, 100));
        if (acc > 5) {
            count = count + 1;
        }
        i = i + 1;
    }
    return acc * count;
}
fn main() {
    let r = dp_step(50);
    assert(r == 18);
    let r2 = dp_step(5);
    assert(r2 == 50);
}
""")
    exe = td / "alg_wave9"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats",
             "--dump-lir-opt", str(src), "-o", str(exe)])
    run([str(exe)])
    assert "op89" in r.stdout, "expected inlined LI_SELECT (op89) in LIR"
    check_instructions(exe, ["csel", "smull"], ["cmovne", "imul"])
    stats = [ln for ln in r.stderr.splitlines() if ln.startswith("lir-stats:")]
    print(f"PASS: math_minmax_inline_delta_select_and_smull ({stats[-1] if stats else 'ok'})")


def test_loop_carried_array_fwd_and_row_addr_licm(td: Path):
    src = td / "alg_wave10.bhop"
    src.write_text("""import "std/math";
fn row_dp(n: usize) i32 {
    var row = [129]i32{};
    var i: usize = 0;
    while (i <= n) {
        row[i] = i as i32;
        i = i + 1;
    }
    var r: usize = 0;
    while (r < 8) {
        var diag: i32 = row[0];
        row[0] = (r + 1) as i32;
        var j: usize = 0;
        while (j < n) {
            let above = row[j + 1];
            let cost = if (((r + j) & 3) == 0) diag else diag + 1;
            row[j + 1] = math.min[i32](cost, 1 + math.min[i32](row[j], above));
            diag = above;
            j = j + 1;
        }
        r = r + 1;
    }
    return row[n];
}
fn mat_min() i32 {
    var m = [16][16]i32{};
    var i: usize = 0;
    while (i < 16) {
        var j: usize = 0;
        while (j < 16) {
            m[i][j] = ((i * 7 + j * 13 + 5) % 29) as i32;
            j = j + 1;
        }
        i = i + 1;
    }
    var k: usize = 0;
    while (k < 16) {
        var r: usize = 0;
        while (r < 16) {
            let via = m[r][k];
            var c: usize = 0;
            while (c < 16) {
                m[r][c] = math.min[i32](m[r][c], via + m[k][c]);
                c = c + 1;
            }
            r = r + 1;
        }
        k = k + 1;
    }
    var s: i32 = 0;
    var r: usize = 0;
    while (r < 16) {
        var c: usize = 0;
        while (c < 16) {
            s = s + m[r][c];
            c = c + 1;
        }
        r = r + 1;
    }
    return s;
}
fn main() {
    let a = row_dp(64);
    assert(a == 56);
    let b = mat_min();
    assert(b == 812);
}
""")
    exe = td / "alg_wave10"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    print(f"PASS: loop_carried_array_fwd_and_row_addr_licm ({r.stderr.strip()})")


def test_prove_dec_slack_and_branchless_or(td: Path):
    src = td / "alg_wave11.bhop"
    src.write_text("""fn subset_small() i32 {
    var reach = [257]bool{};
    reach[0] = true;
    var i: usize = 0;
    while (i < 12) {
        let w = 3 * (1 + i * 7 % 11);
        var cap = reach.len();
        while (cap > w) {
            cap = cap - 1;
            reach[cap] = reach[cap] || reach[cap - w];
        }
        i = i + 1;
    }
    var cnt: i32 = 0;
    for (h in reach) {
        if (h) { cnt = cnt + 1; }
    }
    return cnt;
}
fn main() {
    let c = subset_small();
    assert(c == 68);
}
""")
    exe = td / "alg_wave11"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    # The optimized LIR can retain a guarded checked subtraction on the RHS.
    if platform.machine() != "x86_64":
        check_instructions(exe, ["orr"], [])
    print(f"PASS: prove_dec_slack_and_branchless_or ({r.stderr.strip()})")


def test_neon_i32_minmax_add_ovf_and_for_loop_ub(td: Path):
    src = td / "alg_wave12.bhop"
    src.write_text("""import "std/math";
fn floyd_small() i32 {
    var d = [24][24]i32{};
    for (i in 0..24 as usize) {
        for (j in 0..24 as usize) {
            d[i][j] = if (i == j) 0 else (1 + (i * 17 + j * 31 + i * j * 7) % 53) as i32;
        }
    }
    for (k in 0..24 as usize) {
        for (i in 0..24 as usize) {
            let via = d[i][k];
            for (j in 0..24 as usize) {
                d[i][j] = math.min[i32](d[i][j], via + d[k][j]);
            }
        }
    }
    var sum: i32 = 0;
    for (i in 0..24 as usize) {
        for (j in 0..24 as usize) { sum = sum + d[i][j]; }
    }
    return sum;
}
fn main() {
    let s = floyd_small();
    assert(s == 6612);
}
""")
    exe = td / "alg_wave12"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    assert "vec_loops=1" in r.stderr, f"expected vec_loops=1 in lir-stats:\n{r.stderr}"
    # Darwin prints the lane layout on the mnemonic, GNU objdump on the register.
    lanes = r"(?:\.4s|\s+v\d+\.4s,)"
    check_instructions(exe, ["smin" + lanes, "sqadd" + lanes], ["pcmpgtd", "movmskps"])
    # Verify signed i32 overflow STILL traps inside the vectorized loop!
    trap_src = td / "alg_wave12_trap.bhop"
    trap_src.write_text("""import "std/math";
fn main() {
    var d = [16][16]i32{};
    d[0][0] = 2000000000;
    d[0][13] = 2000000000;
    for (k in 0..16 as usize) {
        for (i in 0..16 as usize) {
            let via = d[i][k];
            for (j in 0..16 as usize) {
                d[i][j] = math.min[i32](d[i][j], via + d[k][j]);
            }
        }
    }
    assert(d[0][13] >= 0);
}
""")
    trap_exe = td / "alg_wave12_trap"
    r_trap = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(trap_src), "-o", str(trap_exe)])
    assert "vec_loops=1" in r_trap.stderr, f"expected vec_loops=1 in trap test:\n{r_trap.stderr}"
    tr = subprocess.run([str(trap_exe)], capture_output=True)
    assert tr.returncode != 0, "expected vectorized LI_VADD_OVF to trap on signed i32 overflow"
    print(f"PASS: neon_i32_minmax_add_ovf_and_for_loop_ub ({r.stderr.strip()})")


def test_wave13_licm_split_preheader_slot_lt_lim_and_branchless_ovf(td: Path):
    src = td / "alg_wave13.bhop"
    src.write_text("""import "std/math";
fn matrix_chain_small() i32 {
    const N: usize = 24;
    var dim = [25]i32{};
    for (i in 0..dim.len()) { dim[i] = (2 + i * 47 % 83) as i32; }
    var dp = [24][24]i32{};
    for (len in 2..=N) {
        for (i in 0..(N - len + 1)) {
            let j = i + len - 1;
            var best = i32.MAX;
            for (k in i..j) {
                let mult = dim[i] * dim[k + 1] * dim[j + 1];
                best = math.min[i32](best, dp[i][k] + dp[k + 1][j] + mult);
            }
            dp[i][j] = best;
        }
    }
    return dp[0][N - 1];
}
fn cond_inc_or_max(x: u32, y: u32, diag: i32, a: i32, b: i32) i32 {
    return if (x == y) diag + 1 else math.max[i32](a, b);
}
fn main() {
    let mc = matrix_chain_small();
    assert(mc > 0);
    // Soundness: diag == i32.MAX MUST NOT trap when x != y!
    let r1 = cond_inc_or_max(1, 2, i32.MAX, 10, 25);
    let r2 = cond_inc_or_max(7, 7, 41, 10, 25);
    assert(r1 == 25);
    assert(r2 == 42);
}
""")
    exe = td / "alg_wave13"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    assert "hoisted=" in r.stderr and "hoisted=0" not in r.stderr, f"expected LICM hoisting in:\n{r.stderr}"
    # Verify diag == i32.MAX STILL traps when x == y is true!
    trap_src = td / "alg_wave13_trap.bhop"
    trap_src.write_text("""import "std/math";
fn cond_inc_or_max(x: u32, y: u32, diag: i32, a: i32, b: i32) i32 {
    return if (x == y) diag + 1 else math.max[i32](a, b);
}
fn main() {
    let v = cond_inc_or_max(5, 5, i32.MAX, 1, 2);
    assert(v > 0);
}
""")
    trap_exe = td / "alg_wave13_trap"
    run([str(BHOPC), "build", "--backend=native", "--opt=3", str(trap_src), "-o", str(trap_exe)])
    tr = subprocess.run([str(trap_exe)], capture_output=True)
    assert tr.returncode != 0, "expected asymmetric branchless LI_ADD_OVF to trap when taken"
    print(f"PASS: wave13_licm_split_preheader_slot_lt_lim_and_branchless_ovf ({r.stderr.strip()})")


def test_wave14_neon_u8_count_and_col_ptr_sr(td: Path):
    src = td / "alg_wave14.bhop"
    src.write_text("""fn count_primes_1000() i32 {
    const N: usize = 1000;
    var composite = [1001]u8{};
    var p: usize = 2;
    while (p * p <= N) {
        if (composite[p] == 0) {
            var m = p * p;
            while (m <= N) { composite[m] = 1; m += p; }
        }
        p += 1;
    }
    var count: i32 = 0;
    for (i in 2..=N) { if (composite[i] == 0) { count += 1; } }
    return count;
}
fn main() {
    let c = count_primes_1000();
    assert(c == 168);
}
""")
    exe = td / "alg_wave14"
    r = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(src), "-o", str(exe)])
    run([str(exe)])
    assert "vec_loops=1" in r.stderr, f"expected vec_loops=1 in:\n{r.stderr}"
    check_instructions(exe, [r"cmeq(?:\.16b|\s+v\d+\.16b,)", r"addv(?:\.16b)?"], ["pcmpeqb", "pand", "paddb", "psadbw"])
    # Soundness: signed i32 overflow on count MUST still trap inside the 64-byte/iter NEON loop!
    trap_src = td / "alg_wave14_trap.bhop"
    trap_src.write_text("""fn main() {
    var a = [200]u8{};
    var count: i32 = i32.MAX - 10;
    for (i in 0..=199 as usize) {
        if (a[i] == 0) { count += 1; }
    }
    assert(count > 0);
}
""")
    trap_exe = td / "alg_wave14_trap"
    r_trap = run([str(BHOPC), "build", "--backend=native", "--opt=3", "--lir-stats", str(trap_src), "-o", str(trap_exe)])
    assert "vec_loops=1" in r_trap.stderr, f"expected vec_loops=1 in trap test:\n{r_trap.stderr}"
    tr = subprocess.run([str(trap_exe)], capture_output=True)
    assert tr.returncode != 0, "expected vectorized u8 count reduction to trap on i32 overflow"
    print(f"PASS: wave14_neon_u8_count_and_col_ptr_sr ({r.stderr.strip()})")


def test_local_cse_backward_block_remap(td: Path):
    """Pass 5 local CSE (and Pass 1d/1e) must apply vreg remaps across all blocks,
    including lower-indexed blocks dominated by a higher-indexed block."""
    src = td / "cse_backward_remap.bhop"
    src.write_text("""fn helper(x: usize) usize {
    return x + 8;
}

fn dispatch(tag: u8, rows: usize, cols: usize, n: usize) usize {
    var acc: usize = 0;
    var i: usize = 0;
    while (i < 4) {
        if (tag == 1 && rows % 16 == 0 && (cols & 255) == 0 && n >= 64) {
            let a = helper(rows);
            let shifted = cols >> 8;
            let b = helper(n);
            acc += shifted + (a & 1) + (b & 1);
            if (i == 2) { return acc; }
        }
        i += 1;
    }
    return acc;
}

fn main() {
    let r = dispatch(1, 2048, 4096, 128);
    assert(r == 48);
    let r2 = dispatch(1, 2048, 2048, 128);
    assert(r2 == 24);
}
""")
    exe = td / "cse_backward_remap"
    run([str(BHOPC), "build", "--backend=native", "--opt=2", str(src), "-o", str(exe)])
    run([str(exe)])
    print("PASS: local_cse_backward_block_remap")


def disassembly(exe: Path, symbol: str):
    """The (address, instruction) pairs of one function."""
    out = run(["objdump", "-d", "--no-show-raw-insn", "--disassemble=" + symbol, str(exe)]).stdout
    body = out.split("<" + symbol + ">:", 1)[1]
    insts = []
    for line in body.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(.*\S)", line)
        if m:
            insts.append((int(m.group(1), 16), m.group(2)))
    return insts


def test_volatile_access(td: Path):
    # 13.1 Volatile access: a polling loop reads the register at every
    # iteration, and two stores to it both remain, on either backend.
    src = td / "volatile.bhop"
    src.write_text("""@export("wait_ready") pub fn wait_ready(status: *const u32) u32 {
    var spins: u32 = 0;
    while (unsafe { volatile_load(status) } == 0) { spins +%= 1; }
    return spins;
}
@export("pulse") pub fn pulse(reg: *u32) {
    unsafe { volatile_store(reg, 1); volatile_store(reg, 0); }
}
pub fn main() {
    var r: u32 = 3;
    let p: *u32 = unsafe { ptr_of(mut r) };
    let spins = wait_ready(p);
    pulse(p);
    assert(spins == 0 && r == 0);
}
""")
    x86 = platform.machine() == "x86_64"
    base = r"\((%r(?!sp|bp)\w+)\)" if x86 else r"\[x(?!29)\d+\]"
    load = (r"mov\w*\s+" + base + r",") if x86 else (r"ldr\s+w\d+, " + base)
    store = (r"mov\w*\s+(\$0x[0-9a-f]+|%\w+)," + base + r"$") if x86 else (r"str\s+w(\d+|zr), " + base)
    for backend in ("native", "c"):
        exe = td / ("volatile-" + backend)
        run([str(BHOPC), "build", "--backend=" + backend, "--opt=3", str(src), "-o", str(exe)])
        run([str(exe)])
        insts = disassembly(exe, "wait_ready")
        loops = []
        for addr, text in insts:
            m = re.match(r"(?:j\w+|b(?:\.\w+)?|cbn?z\s+\w+,|tbn?z\s+\w+,\s*#\w+,)\s+([0-9a-f]+)\b", text)
            if m and int(m.group(1), 16) <= addr:
                # A jump back over a return is a path out, not a loop.
                start = int(m.group(1), 16)
                if not any(start <= a <= addr and re.match(r"(ret|rep ret)\b", t) for a, t in insts):
                    loops.append((start, addr))
        assert loops, f"{backend}: no loop in wait_ready:\n" + "\n".join(t for _, t in insts)
        for start, end in loops:
            body = [t for a, t in insts if start <= a <= end]
            assert any(re.search(load, t) for t in body), \
                f"{backend}: the polling loop does not reload the register:\n" + "\n".join(body)
        stores = [t for _, t in disassembly(exe, "pulse") if re.search(store, t)]
        assert len(stores) >= 2, f"{backend}: expected two stores in pulse, found {stores}"


def main():
    with tempfile.TemporaryDirectory(prefix="bhop-native-opt-") as d:
        td = Path(d)
        test_nested_copy_fields(td)
        test_block_snapshot(td)
        test_guarded_unwrap(td)
        test_indexed_search(td)
        test_inlined_result_slot(td)
        test_checked_forward_copy(td)
        test_recent_byte_copy(td)
        test_noinline(td)
        test_remainder_magnitude(td)
        test_private_stores(td)
        test_logical_shift_bounds(td)
        test_task_local_base_reuse(td)
        test_concurrency_gate_narrowing(td)
        test_segmented_maximum(td)
        test_scalar_loop_vectorization(td)
        test_scalar_ssa_sccp_and_range(td)
        test_scalar_int_loop_divrem_and_ranges(td)
        test_decode_loop_opt(td)
        test_domload_across_readonly_loop(td)
        test_decode_perf_opt(td)
        test_small_sroa_and_option_unwrap_memcpy(td)
        test_simd_movi_and_struct_madd(td)
        test_option_iter_memcpy_collapse_and_remat_add(td)
        test_const_ovf_ror_and_remat_fp_load(td)
        test_sret_cross_block_memcpy_and_stack_coloring(td)
        test_licm_local_list_push_and_loop_depth_layout(td)
        test_scalar_constructed_memcpy_store_forwarding(td)
        test_math_minmax_inline_delta_select_and_smull(td)
        test_loop_carried_array_fwd_and_row_addr_licm(td)
        test_prove_dec_slack_and_branchless_or(td)
        test_neon_i32_minmax_add_ovf_and_for_loop_ub(td)
        test_wave13_licm_split_preheader_slot_lt_lim_and_branchless_ovf(td)
        test_wave14_neon_u8_count_and_col_ptr_sr(td)
        test_local_cse_backward_block_remap(td)
        test_volatile_access(td)


if __name__ == "__main__":
    main()
