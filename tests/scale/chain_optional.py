"""Optional chaining (spec 5.5, 7.6): one `?.` chain of n links through
`?ref` fields, read by value and used as the receiver of a call.

Study section 2, row "Borrow checking". Each link tests one optional and
continues from its payload; a compiler that derives each link's place again
from the root, in the checker, in definite-assignment uses, in the marks of
7.6 or in the generated C, does O(n) work per link and O(n^2) in total. n
counts the links of each chain.
"""

import sys

SIZES = (1000, 4000)
BUILD = True


def generate(n):
    path = "?.a" * n
    return "\n".join([
        'import "std/io";',
        "struct N { a: ?ref N; v: u64; l: List[u64]; }",
        "fn N.get(self, k: u64) u64 { return self.v + k; }",
        f"fn read(r: ref N) ?u64 {{ return r.a{path}?.v; }}",
        f"fn call(r: ref N) ?u64 {{ return r.a{path}?.get(r.v); }}",
        f"fn push(r: ref N) {{ r.a{path}?.l.push(r.v); }}",
        "pub fn main() {",
        "    let r = new(N{ a = null, v = 1, l = .new() });",
        "    push(r);",
        '    io.print("{} {}\\n", read(r) ?? 0, call(r) ?? 0);',
        "}",
    ]) + "\n"


if __name__ == "__main__":
    sys.stdout.write(generate(int(sys.argv[1])))
