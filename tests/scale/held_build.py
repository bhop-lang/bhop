"""Borrows into a managed object held in locals (spec 7.6), built: n borrows of one field, all live to the end, a branch with a call after each.

Study section 2, rows "Borrow checking" and "Mark omission, cycle tracking".
Each `let s = &o.items;` holds a mark on `o`'s object until its last use
(7.6), and a call that can reach the object follows it on one branch only.
`borrow_managed` checks the same kind of program; this one builds it, and
the branches give the lowering n blocks, each with n marks held. Copying
the set of held marks into every block is quadratic; sharing it is not.
n is the number of borrows (about three statements each).
"""

SIZES = (500, 8000)
BUILD = True


def generate(n):
    s = ["    var t: i64 = 0;"]
    for i in range(n):
        s.append(f"    let s{i} = &o.items;")
        s.append(f"    if (t > {i}) {{ t += touch(p); }}")
    for i in range(n):
        s.append(f"    t += s{i}.len() as i64;")
    s.append("    return t;")
    return "\n".join([
        "struct Node { a: i64; items: List[i64]; }",
        "",
        "fn touch(n: ref Node) i64 { return n.a; }",
        "",
        "fn work(o: ref Node, p: ref Node) i64 {",
        "\n".join(s),
        "}",
        "",
        "pub fn main() {",
        "    let o = new(Node{ a = 1, items = .new() });",
        "    _ = work(o, o);",
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
