"""Borrows into managed objects (spec 7.6): one function with n borrows of a field of a `ref` object, all live until the end, with a call that can reach the object after each.

Study section 2, rows "Borrow checking" and "Mark omission, cycle tracking".
For a borrow held in a local, whether its mark can be omitted depends on
everything the function does while the borrow is live (7.6), so a checker
that walks each borrow's live range on its own is quadratic in this shape.
n is the number of borrows (about two statements each).
"""

SIZES = (4000, 64000)


def generate(n):
    s = ["    var t: i64 = 0;"]
    for i in range(n):
        s.append(f"    let s{i} = &o.items;\n    t += touch(p);")
    for i in range(n):
        s.append(f"    t += s{i}.len() as i64;")
    s.append("    return t;")
    return "\n".join([
        "struct Node { a: i64; items: List[i64]; }",
        "fn touch(n: ref Node) i64 { return n.a; }",
        "fn work(o: ref Node, p: ref Node) i64 {",
        "\n".join(s),
        "}",
        "pub fn main() {",
        "    let o = new(Node{ a = 1, items = .new() });",
        "    _ = work(o, o);",
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
