"""Conversions to `dyn I` of one wide interface (spec 8.6): n of each.

Study section 2, row "Conformance". Interface `I` has n methods, struct
`S` conforms to it, and n functions each convert an `S` to `dyn I` and
call one method through it. Building the method table, or checking
conformance, once per conversion is O(n^2); once per (type, interface) is
linear. n counts the methods and the conversions.
"""

SIZES = (1000, 8000)


def generate(n):
    out = ['import "std/io";', "interface I {"]
    for k in range(n):
        out.append(f"    fn m{k}(self, x: u64) u64;")
    out.append("}")
    out.append("struct S: I { v: u64; }")
    for k in range(n):
        out.append(f"fn S.m{k}(self, x: u64) u64 {{ return self.v +% x +% {k}; }}")
    for k in range(n):
        out.append(f"fn cv{k}(s: S) u64 {{ let d: dyn I = s; return d.m{k}(1); }}")
    out.append("pub fn main() {")
    out.append("    let s = S{ v = 1 };")
    out.append("    var t: u64 = 0;")
    for k in range(0, n, max(1, n // 8)):
        out.append(f"    t +%= cv{k}(s);")
    out.append('    io.print("{}\\n", t);')
    out.append("}")
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
