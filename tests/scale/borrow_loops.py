"""Borrow checking (spec 7.3, 7.5): one function with n loops, each borrowing inside its body and writing after.

Study section 2, row "Borrow checking"; section 3.12. n is the number of
borrows (about one statement each).
"""

SIZES = (4000, 64000)


def generate(n):
    s = ["    var t: i32 = 0;"]
    for i in range(n):
        s.append(f"    for (j{i} in 0..2) {{ let s{i} = a[0..2]; t += sum(s{i}); a[j{i}] = t; }}")
    s.append("    return t;")
    return "\n".join([
        "fn sum(xs: []i32) i32 { return xs[0]; }",
        "fn work(a: mut [4]i32, b: [4]i32) i32 {",
        "\n".join(s),
        "}",
        "pub fn main() {",
        "    var a = [4]i32{};",
        "    let b = [4]i32{};",
        "    _ = work(mut a, b);",
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
