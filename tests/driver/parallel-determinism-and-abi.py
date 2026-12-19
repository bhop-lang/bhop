#!/usr/bin/env python3
"""Parallel determinism and host C ABI round-trip tests (#76).

1. Parallel determinism: compiles a 40-function fixture at --jobs=1, 2, 8 under
   both default and --opt=3 policies, asserting bit-for-bit identical object
   bytes (including symbol and relocation order) and identical ordered
   diagnostics for invalid input.
2. Host C ABI round trips: links a BunnyHopper object with a C harness and
   executes spilled integer args (10+), mixed FP/integer args (10+), pointer/
   struct aggregates, C->Bhop->C indirect callbacks, callee-saved register
   preservation under pressure, large stack frames, and 16-byte stack alignment.
"""
import argparse
import hashlib
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile


def generate_parallel_fixture(n_fns=40):
    lines = ['import "std/io";', ""]
    for i in range(n_fns):
        lines.append(
            f"@noinline fn worker_{i}(n: i64) i64 {{\n"
            f"    var acc: i64 = {i + 1};\n"
            f"    var k: i64 = 0;\n"
            f"    while (k < n) {{\n"
            f"        if ((k & 1) == 0) {{ acc = acc + k * {(i % 7) + 1}; }}\n"
            f"        else {{ acc = acc ^ (k + {i}); }}\n"
            f"        k += 1;\n"
            f"    }}\n"
            f"    return acc;\n"
            f"}}\n"
        )
    calls = " + ".join(f"worker_{i}(12)" for i in range(n_fns))
    lines.append(f'pub fn main() {{ io.print("{{}}\\n", {calls}); }}\n')
    return "\n".join(lines)


def generate_invalid_fixture(n_fns=24):
    lines = []
    for i in range(n_fns):
        lines.append(
            f"fn bad_{i}(x: i64) i64 {{\n"
            f"    let v: i64 = \"wrong_{i}\";\n"
            f"    return x + v;\n"
            f"}}\n"
        )
    lines.append("pub fn main() { let _ = bad_0(1); }\n")
    return "\n".join(lines)


def first_diff_offset(a, b):
    n = min(len(a), len(b))
    for i in range(n):
        if a[i] != b[i]:
            return i
    return n if len(a) != len(b) else None


def test_parallel_determinism(compiler):
    host_desc = f"{platform.system()}/{platform.machine()}"
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        src = d / "parallel_det.bhop"
        src.write_text(generate_parallel_fixture(40), encoding="utf-8")

        for opt_label, opt_flags in (("default", []), ("opt3", ["--opt=3"])):
            objs = {}
            for jobs in (1, 2, 8):
                obj = d / f"det_{opt_label}_j{jobs}.o"
                cmd = [str(compiler), "build", f"--jobs={jobs}", "--emit-obj", str(obj), str(src)] + opt_flags
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
                assert r.returncode == 0, (host_desc, opt_label, jobs, r.stderr)
                objs[jobs] = obj.read_bytes()

            ref = objs[1]
            for jobs in (2, 8):
                if objs[jobs] != ref:
                    off = first_diff_offset(ref, objs[jobs])
                    h1 = hashlib.sha256(ref).hexdigest()[:16]
                    hj = hashlib.sha256(objs[jobs]).hexdigest()[:16]
                    raise AssertionError(
                        f"parallel determinism mismatch ({host_desc}, {opt_label}): "
                        f"jobs=1 ({len(ref)}B {h1}) vs jobs={jobs} ({len(objs[jobs])}B {hj}) "
                        f"first diff at byte {off}"
                    )

        # Ordered diagnostics determinism on invalid multi-function fixture
        bad = d / "parallel_bad.bhop"
        bad.write_text(generate_invalid_fixture(24), encoding="utf-8")
        diags = {}
        for jobs in (1, 2, 8):
            r = subprocess.run(
                [str(compiler), "check", f"--jobs={jobs}", "--diagnostics=json", str(bad)],
                capture_output=True,
                text=True,
                timeout=60,
            )
            assert r.returncode == 1, (jobs, r.returncode, r.stderr)
            diags[jobs] = r.stderr
        for jobs in (2, 8):
            if diags[jobs] != diags[1]:
                raise AssertionError(f"diagnostic order mismatch between jobs=1 and jobs={jobs}")


ABI_BHOP = r"""
struct Vec4 {
    a: i64;
    b: i64;
    c: f64;
    d: f64;
}

extern fn c_check_spilled_ints(
    a0: i64, a1: i64, a2: i64, a3: i64, a4: i64,
    a5: i64, a6: i64, a7: i64, a8: i64, a9: i64
) i64;

extern fn c_check_mixed_fp(
    i0: i64, f0: f64, i1: i64, f1: f64, i2: i64, f2: f64,
    i3: i64, f3: f64, i4: i64, f4: f64, f5: f64, f6: f64,
    f7: f64, f8: f64, f9: f64
) f64;

extern fn c_check_stack_align_and_cb(cb: extern fn(i64, i64) i64, x: i64, y: i64) i64;
extern fn c_mutate_vec4(p: *Vec4) i64;
extern fn c_run_abi_tests() i32;

@export("bhop_spilled_ints")
pub fn bhop_spilled_ints(
    a0: i64, a1: i64, a2: i64, a3: i64, a4: i64,
    a5: i64, a6: i64, a7: i64, a8: i64, a9: i64
) i64 {
    return a0 * 1 + a1 * 2 + a2 * 3 + a3 * 4 + a4 * 5 +
           a5 * 6 + a6 * 7 + a7 * 8 + a8 * 9 + a9 * 10;
}

@export("bhop_mixed_fp")
pub fn bhop_mixed_fp(
    i0: i64, f0: f64, i1: i64, f1: f64, i2: i64, f2: f64,
    i3: i64, f3: f64, i4: i64, f4: f64, f5: f64, f6: f64,
    f7: f64, f8: f64, f9: f64
) f64 {
    let isum = (i0 + i1 + i2 + i3 + i4) as f64;
    return isum + f0 + f1 + f2 + f3 + f4 + f5 + f6 + f7 + f8 + f9;
}

@export("bhop_cb_mul_add")
pub fn bhop_cb_mul_add(x: i64, y: i64) i64 {
    return x * 100 + y;
}

@export("bhop_large_frame_and_pressure")
pub fn bhop_large_frame_and_pressure(seed: i64) i64 {
    var buf = [4096]u8{};
    buf[0] = (seed & 0xFF) as u8;
    buf[2047] = ((seed + 3) & 0xFF) as u8;
    buf[4095] = ((seed + 7) & 0xFF) as u8;

    let r0 = seed + 1;
    let r1 = seed + 2;
    let r2 = seed + 3;
    let r3 = seed + 4;
    let r4 = seed + 5;
    let r5 = seed + 6;
    let r6 = seed + 7;
    let r7 = seed + 8;
    let r8 = seed + 9;
    let r9 = seed + 10;

    let from_ints = unsafe { c_check_spilled_ints(r0, r1, r2, r3, r4, r5, r6, r7, r8, r9) };
    let from_fp = unsafe { c_check_mixed_fp(1, 0.5, 2, 1.5, 3, 2.5, 4, 3.5, 5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5) };
    let from_cb = unsafe { c_check_stack_align_and_cb(bhop_cb_mul_add, r2, r7) };

    var v = Vec4{ a = r0, b = r9, c = 1.25, d = 2.75 };
    let vres = unsafe { c_mutate_vec4(ptr_of(mut v)) };

    let live_sum = r0 + r1 + r2 + r3 + r4 + r5 + r6 + r7 + r8 + r9;
    let buf_sum = (buf[0] as i64) + (buf[2047] as i64) + (buf[4095] as i64);
    return from_ints + (from_fp as i64) + from_cb + vres + v.a + v.b + live_sum + buf_sum;
}

pub fn main() i32 {
    return unsafe { c_run_abi_tests() };
}
"""

ABI_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int64_t a;
    int64_t b;
    double c;
    double d;
} Vec4;

extern int64_t bhop_spilled_ints(
    int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4,
    int64_t a5, int64_t a6, int64_t a7, int64_t a8, int64_t a9);

extern double bhop_mixed_fp(
    int64_t i0, double f0, int64_t i1, double f1, int64_t i2, double f2,
    int64_t i3, double f3, int64_t i4, double f4, double f5, double f6,
    double f7, double f8, double f9);

extern int64_t bhop_large_frame_and_pressure(int64_t seed);

int64_t c_check_spilled_ints(
    int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4,
    int64_t a5, int64_t a6, int64_t a7, int64_t a8, int64_t a9) {
    return a0 * 1 + a1 * 2 + a2 * 3 + a3 * 4 + a4 * 5 +
           a5 * 6 + a6 * 7 + a7 * 8 + a8 * 9 + a9 * 10;
}

double c_check_mixed_fp(
    int64_t i0, double f0, int64_t i1, double f1, int64_t i2, double f2,
    int64_t i3, double f3, int64_t i4, double f4, double f5, double f6,
    double f7, double f8, double f9) {
    return (double)(i0 + i1 + i2 + i3 + i4) + f0 + f1 + f2 + f3 + f4 + f5 + f6 + f7 + f8 + f9;
}

int64_t c_check_stack_align_and_cb(int64_t (*cb)(int64_t, int64_t), int64_t x, int64_t y) {
    _Alignas(16) volatile uint8_t probe[16];
    probe[0] = 1;
    if (((uintptr_t)&probe[0] & 15u) != 0) {
        fprintf(stderr, "stack alignment violation: %p\n", (void *)&probe[0]);
        abort();
    }
    return cb(x, y);
}

int64_t c_mutate_vec4(Vec4 *p) {
    int64_t before = p->a + p->b + (int64_t)(p->c + p->d);
    p->a += 100;
    p->b += 200;
    return before;
}

int c_run_abi_tests(void) {
    int64_t s = bhop_spilled_ints(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
    if (s != 385) { fprintf(stderr, "spilled_ints=%lld\n", (long long)s); return 1; }

    double f = bhop_mixed_fp(1, 0.5, 2, 1.5, 3, 2.5, 4, 3.5, 5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5);
    if (f != 65.0) { fprintf(stderr, "mixed_fp=%f\n", f); return 2; }

    int64_t seed = 10;
    int64_t got = bhop_large_frame_and_pressure(seed);
    /* Expected:
       r0..r9 = 11..20
       from_ints = sum_{k=1..10} (10+k)*k = 10*55 + 385 = 935
       from_fp = 65
       from_cb = 13*100 + 18 = 1318
       vres = 11 + 20 + 4 = 35; v.a = 111, v.b = 220
       live_sum = 155
       buf_sum = 10 + 13 + 17 = 40
       total = 935 + 65 + 1318 + 35 + 111 + 220 + 155 + 40 = 2879
    */
    if (got != 2879) { fprintf(stderr, "large_frame_and_pressure=%lld expected 2879\n", (long long)got); return 3; }
    printf("abi-ok\n");
    return 0;
}
"""


def test_host_abi_roundtrips(compiler, rt_archive):
    host_desc = f"{platform.system()}/{platform.machine()}"
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        bhop_src = d / "abi.bhop"
        c_src = d / "abi_harness.c"
        bhop_src.write_text(ABI_BHOP, encoding="utf-8")
        c_src.write_text(ABI_C, encoding="utf-8")

        for opt_label, opt_flags in (("debug", ["--opt=debug"]), ("default", []), ("opt3", ["--opt=3", "--verify-lir"])):
            obj = d / f"abi_{opt_label}.o"
            exe = d / f"abi_{opt_label}"
            r_b = subprocess.run(
                [str(compiler), "build", "--emit-obj", str(obj), str(bhop_src)] + opt_flags,
                capture_output=True,
                text=True,
                timeout=60,
            )
            assert r_b.returncode == 0, (host_desc, opt_label, r_b.stderr)
            r_cc = subprocess.run(
                [os.environ.get("CC", "cc"), "-O2", str(c_src), str(obj), str(rt_archive), "-lm", "-pthread", "-o", str(exe)],
                capture_output=True,
                text=True,
                timeout=60,
            )
            assert r_cc.returncode == 0, (host_desc, opt_label, r_cc.stderr)
            r_run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            assert r_run.returncode == 0 and r_run.stdout.strip() == "abi-ok", (host_desc, opt_label, r_run.returncode, r_run.stdout, r_run.stderr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--rt", default="bootstrap/build/runtime/libbhop_rt.a")
    args = ap.parse_args()
    compiler = Path(args.compiler).resolve()
    rt = Path(args.rt).resolve()
    host_desc = f"{platform.system()}/{platform.machine()}"
    test_parallel_determinism(compiler)
    test_host_abi_roundtrips(compiler, rt)
    print(f"parallel-determinism-and-abi: all passed (executed host ABI: {host_desc})")


if __name__ == "__main__":
    main()
