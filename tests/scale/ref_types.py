"""Managed object graphs (spec 7.6, 7.9): n types linked by `ref` and `Weak`.

Study section 2, row "Mark omission, cycle tracking". Each type holds a
`ref` to the next and a `Weak` back pointer, and every eighth closes a
cycle. Whether a type can be part of a cycle, and which marks it needs, is a
property of the type graph and must be computed once per type. n is the
number of types (about six lines each).
"""

SIZES = (500, 8000)


def generate(n):
    out = []
    for k in range(n):
        nxt = k + 1 if k + 1 < n and (k + 1) % 8 else k - k % 8
        out.append(f"struct N{k} {{ v: i64; next: ?ref N{nxt}; back: ?Weak[N{k}]; kids: List[ref N{nxt}]; }}")
        out.append(f"fn make{k}() ref N{k} {{")
        out.append(f"    let o = new(N{k}{{ v = {k}, next = null, back = null, kids = .new() }});")
        out.append("    o.back = weak(o);")
        out.append("    return o;")
        out.append("}")
    out.append("pub fn main() {")
    out.append("    var t: i64 = 0;")
    for k in range(n):
        out.append(f"    t +%= make{k}().v;")
    out.append("}")
    out.append("")
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
