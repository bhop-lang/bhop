#!/usr/bin/env python3
"""Targeted bootstrap finite-instantiation regression, never run without limits.

Run after a serial bootstrap build:
  python3 tools/test_bootstrap_instantiation.py [bootstrap/build/bhopc]

Exit 125 means the host cannot enforce hard address-space limits; no compiler
was launched. Linux is required on hosts where macOS rejects RLIMIT_AS.
Cases with a main call seed concrete instances, unlike unused-declaration-only
cycle tests, and catch expansion after the graph has already been rejected.
"""
import pathlib
import sys
import tempfile

from run_bounded import LimitsUnavailable, run_bounded, verify_address_space_limit


CASES = {
    "tuple-growing-called": (True, """
fn nest[T: Plain](x: T, n: u32) u32 {
    if (n == 0) { return 0; }
    return nest((x, x), n - 1);
}
fn main() { _ = nest(1 as i32, 2); }
"""),
    "array-growing-called": (True, """
fn nest[T: Plain](x: T, n: u32) u32 {
    if (n == 0) { return 0; }
    let a: [2]T = [_]{ x, x };
    return nest(a, n - 1);
}
fn main() { _ = nest(1 as i32, 2); }
"""),
    "array-growing-original-unconstrained": (True, """
fn nest[T](x: T, n: u32) u32 {
    if (n == 0) { return 0; }
    let a: [2]T = [_]{ x, x };
    return nest(a, n - 1);
}
fn main() { _ = nest(1 as i32, 2); }
"""),
    "mutual-growing-called": (True, """
fn ping[T: Plain](x: T, n: u32) u32 {
    if (n == 0) { return 0; }
    return pong(x, n - 1);
}
fn pong[U: Plain](y: U, n: u32) u32 {
    return ping([_]{ y, y }, n);
}
fn main() { _ = ping(1 as i32, 2); }
"""),
    "finite-permutation": (False, """
fn swap_args[A: Plain, B: Plain](a: A, b: B, n: u32) u32 {
    if (n == 0) { return 0; }
    return swap_args(b, a, n - 1);
}
fn main() { _ = swap_args(1 as i32, true, 2); }
"""),
    "acyclic-growing": (False, """
fn leaf[T: Plain](x: T) u32 { _ = x; return 0; }
fn wrap[T: Plain](x: T) u32 { return leaf((x, x)); }
fn main() { _ = wrap(1 as i32); }
"""),
}


def main():
    compiler = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else
                            "bootstrap/build/bhopc").resolve()
    try:
        verify_address_space_limit()
        with tempfile.TemporaryDirectory(prefix="bhop-instantiation-") as tmp:
            for name, (reject, source) in CASES.items():
                path = pathlib.Path(tmp) / (name + ".bhop")
                path.write_text(source)
                result = run_bounded([str(compiler), "check", str(path)],
                                     memory_mib=1024, cpu_seconds=5, wall_seconds=10)
                output = result["stdout"] + result["stderr"]
                expected = 1 if reject else 0
                if (result["timed_out"] or result["returncode"] != expected or
                        (reject and "error[instantiation-cycle]" not in output)):
                    print(f"FAIL {name}: {result}", file=sys.stderr)
                    return 1
                print(f"PASS {name}")
    except LimitsUnavailable as exc:
        print(f"SKIP (unsafe host): {exc}", file=sys.stderr)
        return 125
    print("All six bootstrap instantiation cases passed (1 GiB AS, 5s CPU, 10s wall each).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
