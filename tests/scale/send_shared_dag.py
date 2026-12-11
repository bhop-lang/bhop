"""Sendability and frozen field types (spec 3.1, 7.7, 4.6): n types in a DAG.

Study section 2, row "Conformance, kinds, sendability". Each type `S{k}`
refers to `S{k-1}` three times, through a `List` and two `shared`
references, so a sendability check that walks components without
memoizing per type takes 3^k steps. Each type is checked as `Send` by a
generic call and by `share`, holds a `once let` (whose type must be
sendable and immutable), and has a field read through `shared`, which
retypes `ref` fields. n is the number of types (about eight lines each).
"""

SIZES = (500, 8000)


def generate(n):
    out = [
        "fn need[T: Send]() {}",
        "",
        "struct R0 { v: i64; }",
        "struct S0 { v: i64; name: str; }",
        "once let O0: shared S0 = share(S0{ v = 0, name = \"s\" });",
        "",
    ]
    for k in range(1, n):
        p = k - 1
        out.append(f"struct S{k} {{ a: List[S{p}]; b: ?shared S{p}; c: ?shared S{p}; v: i64; }}")
        out.append(f"struct R{k} {{ up: ref R0; v: i64; }}")
        out.append(f"once let O{k}: shared S{k} = share(S{k}{{ a = .new(), b = null, c = O{p}, v = {k} }});")
        out.append(f"fn use{k}(s: shared S{k}, r: shared R{k}) i64 {{")
        out.append(f"    need[S{k}]();")
        out.append("    let u: shared R0 = r.up;")
        out.append("    return s.v +% u.v +% r.v;")
        out.append("}")
        out.append("")
    out.append("pub fn main() {")
    out.append("    var t: i64 = O0.v;")
    for k in range(1, n):
        out.append(f"    t +%= use{k}(O{k}, freeze(new(R{k}{{ up = new(R0{{ v = {k} }}), v = {k} }})));")
    out.append("}")
    out.append("")
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
