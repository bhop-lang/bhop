"""Conversions of a generic struct to `dyn I` of one wide interface (spec 8.6): n of each.

Study section 2, row "Conformance". As `dyn_conversion_wide`, but the
struct is generic, `S[T]`, and every conversion is of the one instance
`S[u64]`: interface `I` has n methods, and n functions each convert an
`S[u64]` to `dyn I` and call one method through it. Instantiating the
methods, or building the method table, once per conversion is O(n^2);
once per (instance, interface) is linear. n counts the methods and the
conversions.
"""

SIZES = (1000, 8000)


def generate(n):
    out = ['import "std/io";', "interface I {"]
    for k in range(n):
        out.append(f"    fn m{k}(self, x: u64) u64;")
    out.append("}")
    out.append("struct S[T]: I { v: T; }")
    for k in range(n):
        out.append(f"fn S[T].m{k}(self, x: u64) u64 {{ return x +% {k}; }}")
    for k in range(n):
        out.append(f"fn cv{k}(s: S[u64]) u64 {{ let d: dyn I = s; return d.m{k}(1); }}")
    out.append("pub fn main() {")
    out.append("    let s = S[u64]{ v = 1 };")
    out.append("    var t: u64 = 0;")
    for k in range(0, n, max(1, n // 8)):
        out.append(f"    t +%= cv{k}(s);")
    out.append('    io.print("{}\\n", t);')
    out.append("}")
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
