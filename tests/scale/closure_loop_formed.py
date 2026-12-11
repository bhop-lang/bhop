"""Borrowed closures formed in loops (spec 3.7, 5.11, 7.3): n loops, each forming literals.

Each of the n loops forms, in every iteration, a literal that captures a
variable of the loop's body and one that mutably captures a variable
declared before the loop, and calls both through a function the literals
are passed to. A literal formed in an iteration borrows the body's
variables only for that iteration (7.3), so the loop check reaches its
fixed point in a bounded number of passes over each loop whatever n is,
and the borrows of one loop do not reach the next. n is the number of
loops (six lines each); the program prints n * (n - 1) / 2 + 6 * n.
"""

SIZES = (500, 8000)
BUILD = True


def generate(n):
    s = ["    var t: i64 = 0;"]
    for i in range(n):
        s.append(f"    var s{i}: i64 = {i};")
        s.append(f"    for (k in 0..3) {{")
        s.append(f"        let v{i} = k as i64 +% 1;")
        s.append(f"        each3(fn(x) {{ s{i} +%= x; }}, fn() => v{i});")
        s.append(f"    }}")
        s.append(f"    t +%= s{i};")
    s.append("    kprint(\"{}\\n\", t);")
    return "\n".join([
        "fn each3(f: fn(i64), g: fn() i64) { f(g()); }",
        "",
        "pub fn main() {",
        "\n".join(s),
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
