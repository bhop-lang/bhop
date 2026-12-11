"""Keep-alive retains of loaded `ref`s (spec 7.6), built: n borrows through a `ref` loaded from a field, all live to the end.

Study section 2, rows "Borrow checking" and "Mark omission, cycle tracking".
Each `let s = &h.c.items;` passes through `h.c`, a `ref` loaded from a
field, which stays retained while the borrow is live (7.6, Keeping the
object alive), and a call that can reach the objects follows it. Every
retain must be released once, at the borrow's last use, and every mark
popped there; finding those points per borrow by walking the rest of the
function is quadratic. n is the number of borrows (about two statements
each).
"""

SIZES = (500, 8000)
BUILD = True


def generate(n):
    s = ["    var t: i64 = 0;"]
    for i in range(n):
        s.append(f"    let s{i} = &h.c.items;")
        s.append(f"    t += touch(p);")
    for i in range(n):
        s.append(f"    t += s{i}.len() as i64;")
    s.append("    return t;")
    return "\n".join([
        "struct C { items: List[i64]; }",
        "",
        "struct H { a: i64; c: ref C; }",
        "",
        "fn touch(n: ref H) i64 { return n.a; }",
        "",
        "fn work(h: ref H, p: ref H) i64 {",
        "\n".join(s),
        "}",
        "",
        "pub fn main() {",
        "    let h = new(H{ a = 1, c = new(C{ items = .new() }) });",
        "    _ = work(h, h);",
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
