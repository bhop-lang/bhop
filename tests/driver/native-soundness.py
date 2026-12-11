#!/usr/bin/env python3
"""Regression tests for native backend and driver soundness.

    python3 tests/driver/native-soundness.py [--compiler PATH]

Covers:
1. Dead checked negation (`let unused = -x` with `x == i64.MIN`) must trap.
2. SIMD f32 `a * b + c` must not implicitly contract to FMA (`fmla`).
3. Float-to-integer casts must enforce destination range and NaN checks.
4. `--backend=native --cache=<dir>` must not bypass the native backend via C cache.
5. `while (i != C)` starting at `u64.MAX` must not elide overflow checking on `i + 1`.
"""
import argparse
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def run_build(compiler: str, src: Path, out: Path, extra_args: list[str]) -> None:
    res = subprocess.run(
        [compiler, "build", str(src), "-o", str(out), *extra_args],
        capture_output=True, text=True, timeout=60,
    )
    assert res.returncode == 0, (
        f"build failed ({extra_args}):\n{res.stdout}\n{res.stderr}"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path,
                        default=ROOT / "bootstrap/build/bhopc")
    args = parser.parse_args()
    arm = platform.machine() in ("arm64", "aarch64") and platform.system() in ("Darwin", "Linux")
    if not arm and (platform.system(), platform.machine()) != ("Linux", "x86_64"):
        print("skip: requires a supported native host")
        return 0
    compiler = str(args.compiler.resolve())

    with tempfile.TemporaryDirectory(prefix="bhop-native-soundness-") as td:
        d = Path(td)

        # 1. Dead checked negation (-i64.MIN) must trap.
        t1 = d / "t1_neg.bhop"
        t1.write_text(
            'import "std/io";\n'
            "fn check_neg(x: i64) void { let unused = -x; }\n"
            "pub fn main() void {\n"
            "    var x: i64 = -9223372036854775807;\n"
            "    x = x - 1;\n"
            "    check_neg(x);\n"
            '    io.print("SURVIVED\\n");\n'
            "}\n",
            encoding="utf-8",
        )
        b1 = d / "t1_nat"
        run_build(compiler, t1, b1, ["--backend=native", "--opt=2"])
        r1 = subprocess.run([str(b1)], capture_output=True, text=True, timeout=10)
        assert r1.returncode != 0 and "SURVIVED" not in r1.stdout, (
            f"dead checked -i64.MIN did not trap: rc={r1.returncode} out={r1.stdout!r}"
        )

        # 2. SIMD f32 rounding: a*b + (-1) with a=1+2^-13, b=1-2^-13 must be 0.0 (no fmla).
        t2 = d / "t2_simd.bhop"
        t2.write_text(
            'import "std/io";\n'
            "fn eval_vec(a: vec[f32, 4], b: vec[f32, 4], c: vec[f32, 4]) f32 {\n"
            "    let r = a * b + c;\n"
            "    return r[0];\n"
            "}\n"
            "pub fn main() void {\n"
            "    let eps: f32 = 1.0 / 8192.0;\n"
            "    let a = vec[f32, 4](1.0 + eps);\n"
            "    let b = vec[f32, 4](1.0 - eps);\n"
            "    let c = vec[f32, 4](-1.0);\n"
            "    let v = eval_vec(a, b, c);\n"
            '    if (v == 0.0) { io.print("ZERO\\n"); } else { io.print("NONZERO {}\\n", v); }\n'
            "}\n",
            encoding="utf-8",
        )
        b2 = d / "t2_nat"
        run_build(compiler, t2, b2, ["--backend=native", "--opt=2"])
        r2 = subprocess.run([str(b2)], capture_output=True, text=True, timeout=10)
        assert r2.returncode == 0 and r2.stdout.strip() == "ZERO", (
            f"SIMD f32 rounding mismatch: rc={r2.returncode} out={r2.stdout!r}"
        )
        dis_cmd = ["otool", "-tV", str(b2)] if platform.system() == "Darwin" else ["objdump", "-d", str(b2)]
        dis = subprocess.run(dis_cmd, capture_output=True, text=True, timeout=30)
        fused = ("fmla", "fmls") if arm else ("vfmadd", "vfmsub", "vfnmadd", "vfnmsub")
        assert dis.returncode == 0 and not any(op in dis.stdout for op in fused), (
            "native SIMD disassembly unexpectedly contains fmla/fmls"
        )

        # 3. Float-to-int range check: 4294967296.0 as i32 must panic[conversion-out-of-range],
        #    and valid boundary casts must succeed.
        t3 = d / "t3_ftoi.bhop"
        t3.write_text(
            "fn cast_i32(x: f64) i32 { return x as i32; }\n"
            "pub fn main() void {\n"
            "    var x: f64 = 4294967296.0;\n"
            "    let unused = cast_i32(x);\n"
            "}\n",
            encoding="utf-8",
        )
        b3 = d / "t3_nat"
        run_build(compiler, t3, b3, ["--backend=native", "--opt=2"])
        r3 = subprocess.run([str(b3)], capture_output=True, text=True, timeout=10)
        assert r3.returncode == 101 and "conversion-out-of-range" in r3.stderr, (
            f"f64->i32 out-of-range did not panic: rc={r3.returncode} err={r3.stderr!r}"
        )

        t3v = d / "t3_valid.bhop"
        t3v.write_text(
            'import "std/io";\n'
            "fn check_valid(a: f64, b: f64, c: f64, d: f64) void {\n"
            "    let u0: u32 = a as u32;\n"
            "    let i0: i8  = b as i8;\n"
            "    let i1: i8  = c as i8;\n"
            "    let i2: i64 = d as i64;\n"
            '    if (u0 == 0 && i0 == -128 && i1 == 127 && i2 < 0) { io.print("OK\\n"); }\n'
            "}\n"
            "pub fn main() void {\n"
            "    var a: f64 = -0.9;\n"
            "    var b: f64 = -128.9;\n"
            "    var c: f64 = 127.9;\n"
            "    var d: f64 = -9223372036854775808.0;\n"
            "    check_valid(a, b, c, d);\n"
            "}\n",
            encoding="utf-8",
        )
        b3v = d / "t3_valid_nat"
        run_build(compiler, t3v, b3v, ["--backend=native", "--opt=2"])
        r3v = subprocess.run([str(b3v)], capture_output=True, text=True, timeout=10)
        assert r3v.returncode == 0 and r3v.stdout.strip() == "OK", (
            f"valid boundary ftoi failed: rc={r3v.returncode} out={r3v.stdout!r} err={r3v.stderr!r}"
        )

        # 4. --backend=native --cache=<dir> must still use the native backend (not build_cached C).
        b4 = d / "t4_nat_cache"
        run_build(compiler, t3, b4, ["--backend=native", "--opt=2", f"--cache={d / 'cache'}"])
        r4 = subprocess.run([str(b4)], capture_output=True, text=True, timeout=10)
        symbols = subprocess.check_output(["nm", str(b4)], text=True)
        assert re.search(rf" [tT] _?{re.escape(t3.stem)}\.main$", symbols, re.M), "cached build lost native entry symbol"
        assert r4.returncode == 101 and f"{t3}:1:" in r4.stderr, (
            f"--backend=native --cache bypassed native backend: rc={r4.returncode} err={r4.stderr!r}"
        )

        # 5. while (i != 7) starting at u64.MAX must trap on i + 1 overflow.
        t5 = d / "t5_loop.bhop"
        t5.write_text(
            'import "std/io";\n'
            "fn bump_ne(start: u64) u64 {\n"
            "    var i: u64 = start;\n"
            "    while (i != 7) { i = i + 1; }\n"
            "    return i;\n"
            "}\n"
            "pub fn main() void {\n"
            "    var x: u64 = 18446744073709551615;\n"
            "    let r = bump_ne(x);\n"
            '    io.print("SURVIVED {}\\n", r);\n'
            "}\n",
            encoding="utf-8",
        )
        b5 = d / "t5_nat"
        run_build(compiler, t5, b5, ["--backend=native", "--opt=2"])
        r5 = subprocess.run([str(b5)], capture_output=True, text=True, timeout=10)
        assert r5.returncode != 0 and "SURVIVED" not in r5.stdout, (
            f"while (i != 7) at u64.MAX did not trap: rc={r5.returncode} out={r5.stdout!r}"
        )

        # Check both halves of a SIMD load's bounds proof with runtime inputs.
        src = d / "vector_bounds.bhop"
        src.write_text(
            'import "std/os";\n'
            'pub fn main() {\n'
            '    let args = os.args() catch panic("args");\n'
            '    let pos = args[2].len();\n'
            '    let v = u8x16.load(args[1].bytes(), pos);\n'
            "    assert(all(v .== b'x'));\n"
            '}\n',
            encoding="utf-8",
        )
        exe = d / "vector_bounds"
        run_build(compiler, src, exe, ["--backend=native", "--opt=3"])
        for length, pos in ((16, 0), (17, 1), (16, 1), (4, 4), (4, 5), (0, 0)):
            r = subprocess.run([exe, "x" * length, "y" * pos], capture_output=True,
                               text=True, timeout=10)
            if pos + 16 <= length:
                assert r.returncode == 0, (length, pos, r.stderr)
            else:
                assert r.returncode == 101 and "index-out-of-bounds" in r.stderr, (
                    length, pos, r.stderr)
                assert "vector_bounds.bhop:5" in r.stderr, r.stderr

        for name, expected in (("immutable-once-root", ""),
                               ("immutable-once-graph", "leak: 1 counted objects alive at exit\n")):
            exe = d / name
            run_build(compiler, ROOT / "tests/leaks" / (name + ".bhop"), exe, ["--backend=native", "--opt=3"])
            result = subprocess.run([exe], capture_output=True, text=True, timeout=10,
                                    env=dict(os.environ, BHOP_REPORT_LEAKS="1"))
            assert (result.returncode, result.stderr) == (0, expected), (name, result.stderr)

        # Keep multiple live scalar values across a call that changes a local.
        # Rotate argument positions and alternate which indexed value survives.
        source = ROOT / "tests/driver/native-register-lifetimes.bhop"
        for level in (1, 3):
            exe = d / f"lifetimes-{level}"
            run_build(compiler, source, exe, ["--backend=native", f"--opt={level}"])
            output = subprocess.check_output([str(exe)], timeout=10)
            assert output == b"47118064676 -302417545197\n9223372036854775806 8\n", (level, output)

        # Exercise exact-sized aggregate copies on both sides of each transfer
        # width. Neighboring array elements detect writes beyond the object.
        for size in (1, 2, 3, 5, 7, 8, 9, 15, 16, 17, 31, 33, 63, 64, 65):
            src = d / "copy.bhop"
            src.write_text(
                f"fn copy(dst: mut [{size}]u8, src: [{size}]u8) {{ dst = src; }}\n"
                "pub fn main() {\n"
                f"    var src = [{size}]u8{{}}; var rows = [3][{size}]u8{{}};\n"
                f"    for (i in 0..src.len()) {{ src[i] = (i + 1) as u8; }}\n"
                "    copy(mut rows[1], src);\n"
                f"    for (i in 0..src.len()) {{\n"
                "        assert(rows[1][i] == (i + 1) as u8);\n"
                "        assert(rows[0][i] == 0 && rows[2][i] == 0);\n"
                "    }\n}\n",
                encoding="utf-8",
            )
            exe = d / "copy"
            run_build(compiler, src, exe, ["--backend=native", "--opt=2"])
            subprocess.run([str(exe)], check=True, timeout=10)

    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
