"""Type reachability for marks (spec 7.6): a chain of n struct types, each with three `ref`s to the next.

Study section 2, row "Mark omission, cycle tracking". Whether a borrow's
mark can be omitted depends on whether the call's arguments can reach the
borrowed object's type (7.6). Here a borrow into an `O` is passed beside a
`ref T0`, whose type reaches `T1` three times, each of which reaches `T2`
three times, and so on to `Tn`, which points back to `T0`; none reaches
`O`. A search that walks paths instead of types, without memoizing per
type, takes 3^n steps. n is the number of types in the chain, so the
program is linear in n.
"""

SIZES = (12, 1000)
BUILD = True


def generate(n):
    out = []
    for i in range(n):
        out.append(f"struct T{i} {{ a: ?ref T{i+1}; b: ?ref T{i+1}; c: ?ref T{i+1}; }}")
    out.append(f"struct T{n} {{ back: ?ref T0; }}")
    out += [
        "struct O { v: i64; }",
        "",
        "fn f(v: mut i64, t: ref T0) { v += 1; }",
        "",
        "pub fn main() {",
        "    let o = new(O{ v = 1 });",
        "    let t = new(T0{ a = null, b = null, c = null });",
        "    f(mut o.v, t);",
        "    kprint(\"{}\\n\", o.v);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
