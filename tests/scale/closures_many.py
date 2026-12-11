"""Stored closures with managed captures (spec 3.7, 5.11, 7.8): n `ref fn` literals in one function, each capturing a `ref` and a `str`.

Study section 2, row "Drops, `defer`, `errdefer` at exits", for captured
values. Each literal captures two of the function's n x 2 managed locals
and is pushed into a list, so each needs its own environment, retaining
its captures and releasing them when the closure is destroyed. Finding a
literal's captures must not walk every local of the enclosing function.
n is the number of closures (three statements each).
"""

SIZES = (500, 8000)
BUILD = True


def generate(n):
    s = ["    var fs: List[ref fn() i64] = .new();"]
    for i in range(n):
        s.append(f"    let o{i} = new(N{{ v = {i} }});")
        s.append(f"    let k{i} = \"x{i}\";")
        s.append(f"    fs.push(fn() => o{i}.v +% k{i}.len() as i64);")
    s += [
        "    var t: i64 = 0;",
        "    for (f in fs) { t +%= f(); }",
        "    kprint(\"{}\\n\", t);",
    ]
    return "\n".join([
        "struct N { v: i64; }",
        "",
        "pub fn main() {",
        "\n".join(s),
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
