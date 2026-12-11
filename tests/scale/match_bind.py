"""Match bindings into a managed object (spec 6.6, 7.6), built: n `match` statements on a field of a `ref` object.

Study section 2, rows "Match exhaustiveness and unreachable arms" and "Mark
omission, cycle tracking". Each `match (h.s)` borrows the payload while its
binding is live, which marks `h`'s object (7.6), and a call that can reach
the object comes before the binding's last use. Each scrutinee's mark
must cost the same whatever the number of matches before it. n is the
number of `match` statements (one line each).
"""

SIZES = (500, 8000)
BUILD = True


def generate(n):
    s = ["    var t: i64 = 0;"]
    for i in range(n):
        s.append("    match (h.s) { A(a) => { t += touch(p); t += a.v; }, B => {}, }")
    s.append("    return t;")
    return "\n".join([
        "enum S { A { v: i64; } B; }",
        "",
        "struct H { a: i64; s: S; }",
        "",
        "fn touch(n: ref H) i64 { return n.a; }",
        "",
        "fn work(h: ref H, p: ref H) i64 {",
        "\n".join(s),
        "}",
        "",
        "pub fn main() {",
        "    let h = new(H{ a = 1, s = .A{ v = 2 } });",
        "    _ = work(h, h);",
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
