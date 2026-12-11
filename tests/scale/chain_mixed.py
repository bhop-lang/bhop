"""Optional chains and unwraps mixed (spec 5.5, 7.6): one postfix
expression of n steps through `?ref` fields, alternating a `?.` link, a
`!` unwrap, and both of them followed by an index of an optional `List` of
`ref`s, read by value and used as a call's receiver.

Study section 2, row "Borrow checking". Every step continues from the
payload of the one before; a compiler that derives a step's place again
from the root does O(n) work per step and O(n^2) in total. n counts the
steps of each expression.
"""

import sys

SIZES = (1000, 1400)
BUILD = True

STEPS = ("?.a", "!.b", "?.c?[0].a", "!.c![0].b")


def generate(n):
    path = "".join(STEPS[k % len(STEPS)] for k in range(n))
    return "\n".join([
        'import "std/io";',
        "struct N { a: ?ref N; b: ?ref N; c: ?List[ref N]; v: u64; l: List[u64]; }",
        "fn N.get(self, k: u64) u64 { return self.v + k; }",
        f"fn read(r: ref N) ?u64 {{ return r.a{path}?.v; }}",
        f"fn call(r: ref N) ?u64 {{ return r.a{path}?.get(r.v); }}",
        f"fn push(r: ref N) {{ r.a{path}?.l.push(r.v); }}",
        "pub fn main() {",
        "    let r = new(N{ a = null, b = null, c = null, v = 1, l = .new() });",
        "    push(r);",
        '    io.print("{} {}\\n", read(r) ?? 0, call(r) ?? 0);',
        "}",
    ]) + "\n"


if __name__ == "__main__":
    sys.stdout.write(generate(int(sys.argv[1])))
