"""Optional chaining (spec 5.5, 7.3): one `?.` chain of n links through
`?ref` fields, read by value while a borrow of a slice parameter is live
across it.

Study section 2, row "Borrow checking". The borrow `s` is live at every
step of the chain, so no step has an empty set of live loans. A checker
that, at each step, visits every loan held so far, or every loan it has
flagged, rather than only what the step changes, does O(n) work per link
and O(n^2) in total. n counts the links of the chain.
"""

import sys

SIZES = (2000, 4000)


def generate(n):
    path = "?.a" * n
    return "\n".join([
        'import "std/io";',
        "struct N { a: ?ref N; v: u64; }",
        "fn read(r: ref N, xs: []u64) u64 {",
        "    let s = xs[1..];",
        f"    let v = r.a{path}?.v ?? 0;",
        "    return v + s[0];",
        "}",
        "pub fn main() {",
        "    let r = new(N{ a = null, v = 1 });",
        "    let xs = [_]u64{ 1, 2 };",
        '    io.print("{}\\n", read(r, xs));',
        "}",
    ]) + "\n"


if __name__ == "__main__":
    sys.stdout.write(generate(int(sys.argv[1])))
