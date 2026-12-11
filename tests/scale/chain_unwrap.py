"""Asserting unwrap (spec 5.5, 7.6): one path of n `!` unwraps through
`?ref` fields, read by value and used as the receiver of a call.

Study section 2, row "Borrow checking". Each `!` tests one optional and
continues from its payload; a compiler that derives each unwrap's place
again from the root, in the checker, in definite-assignment uses, in the
marks of 7.6 or in the generated C, does O(n) work per unwrap and O(n^2) in
total. n counts the unwraps of each path.
"""

import sys

SIZES = (1000, 2000)
BUILD = True


def generate(n):
    path = ".a!" * n
    return "\n".join([
        'import "std/io";',
        "struct N { a: ?ref N; v: u64; l: List[u64]; }",
        "fn N.get(self, k: u64) u64 { return self.v + k; }",
        f"fn read(r: ref N) u64 {{ return r{path}.v; }}",
        f"fn call(r: ref N) u64 {{ return r{path}.get(r.v); }}",
        f"fn push(r: ref N) {{ r{path}.l.push(r.v); }}",
        "pub fn main() {",
        "    let r = new(N{ a = null, v = 1, l = .new() });",
        '    io.print("{}\\n", r.v);',
        "}",
    ]) + "\n"


if __name__ == "__main__":
    sys.stdout.write(generate(int(sys.argv[1])))
