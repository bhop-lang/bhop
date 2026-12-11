"""Walks over view structs (spec 7.5, 3.7): a DAG of n view struct types.

Study section 2, row "Borrow checking". `V{k}` holds a `V{k-1}`, a
`[0]V{k-1}` and a `[]V{k-1}`, so the questions the rules ask of the
top type (whether it contains a `fn` type (3.7), which parts its values
have, whether a result can point at an argument) reach every type below it along 3^n paths when
they walk fields, elements and borrowed targets alike. Each walk must be
memoized per type; one that is not is exponential in n. The top type is
a `mut` parameter, a second-class result, and the argument of a call
through a function value. The zero-length array and the slice keep each
type's size linear in its level. n is the number of view struct types
(one line each), so the program is linear in n.
"""

SIZES = (6, 1000)


def generate(n):
    out = ["view struct V0 { s: []u8; }"]
    for k in range(1, n + 1):
        out.append(f"view struct V{k} {{ a: V{k - 1}; b: [0]V{k - 1}; c: []V{k - 1}; }}")
    t = f"V{n}"
    out += [
        "",
        f"fn idv(x: {t}) {t} {{ return x; }}",
        f"fn setv(o: mut @carries(x) {t}, x: {t}) @carries(x) {t} {{ o = x; return x; }}",
        f"fn call(g: fn({t}) {t}, x: {t}) @carries(g, x) {t} {{ return g(x); }}",
        f"fn use(x: {t}, y: {t}) usize {{",
        "    var a = x;",
        "    let b = setv(mut a, y);",
        "    let c = call(idv, b);",
        "    return c.c.len();",
        "}",
        "",
        "pub fn main() { kprint(\"{}\\n\", 0); }",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
