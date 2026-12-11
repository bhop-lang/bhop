"""Optional chaining, run time (spec 5.5, 7.6): `?.` and `!` chains whose
links all reach one object, used as the receiver of a call whose argument
can reach that object.

Study section 2, row "Borrow checking; mark omission", at run time. The
object refers to itself, so every link of a chain unwraps a field of the
same object, and the call's argument (a `ref` to it) keeps the marks of
7.6. Each link's mark is pushed while the earlier ones are live; a runtime
that tests a new mark against every live mark of the object does O(n)
work per link and O(n^2) per chain. n counts the links of each chain.
RUN: the program is built and run, and its time must grow linearly with n.
"""

import sys

SIZES = (50, 400)
RUN = True
ITERATIONS = 50000


def generate(n):
    opt = "?.a" * (n - 1)
    unw = "!.a" * (n - 1)
    return "\n".join([
        'import "std/io";',
        "struct N { a: ?ref N; v: u64; l: List[u64]; }",
        "fn N.get(self, k: u64) u64 { return self.v + k; }",
        "fn touch(r: ref N) u64 { return r.v; }",
        f"fn call(r: ref N) ?u64 {{ return r.a{opt}?.get(touch(r)); }}",
        f"fn push(r: ref N) {{ r.a{unw}!.l.push(touch(r)); }}",
        "pub fn main() {",
        "    let s = new(N{ a = null, v = 1, l = .new() });",
        "    s.a = s;",
        "    var t: u64 = 0;",
        f"    for (i in 0..{ITERATIONS}) {{ t += call(s) ?? 0; push(s); }}",
        '    io.print("{} {}\\n", t, s.l.len());',
        "    s.a = null;",
        "}",
    ]) + "\n"


if __name__ == "__main__":
    sys.stdout.write(generate(int(sys.argv[1])))
