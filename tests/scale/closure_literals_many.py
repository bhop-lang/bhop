"""Borrowed closures (spec 3.7, 5.11, 7.5): n `fn` literals in one function.

Each of the n steps declares two locals, passes one literal that assigns a
captured variable and one that reads two captures down to a function, and
adds up the results. Every literal borrows its captures as `&x` or `&mut x`
(5.11), and every call's result borrows what the closure captures (7.5,
"Functions as values"), so each literal adds a few borrows, live for one
statement. Checking a literal must not walk the other literals or every
local of the function, and the placement check of 3.7 reads one bit per
type. n is the number of steps (four statements each); the program prints
n * n.
"""

SIZES = (500, 8000)
BUILD = True


def generate(n):
    s = ["    var t: i64 = 0;"]
    for i in range(n):
        s.append(f"    let a{i}: i64 = {i};")
        s.append(f"    var c{i}: i64 = 0;")
        s.append(f"    bump(fn(x) {{ c{i} +%= x +% a{i}; }}, 1);")
        s.append(f"    t +%= apply(fn(x) => x +% c{i}, a{i});")
    s.append("    kprint(\"{}\\n\", t);")
    return "\n".join([
        "fn apply(f: fn(i64) i64, x: i64) i64 { return f(x); }",
        "",
        "fn bump(f: fn(i64), x: i64) { f(x); }",
        "",
        "pub fn main() {",
        "\n".join(s),
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
