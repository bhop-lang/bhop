"""Nested borrowed closures (spec 3.7, 5.11): n `fn` literals, each inside the last.

Literal k takes `x{k}` and passes literal k+1 down to `apply` with
`x{k} + 1`; the innermost literal adds the local `c` of `main`, which every
enclosing literal therefore captures to form the next one. Each literal
borrows only what its body uses, and a call through it borrows what it
captures, so the captures and borrows of the whole nest are linear in n:
finding a literal's captures must not rescan the literals inside it once
per enclosing level. n is the depth (one line per level); the program
prints n + 7.
"""

SIZES = (50, 400)
BUILD = True


def generate(n):
    lines = ["    let c: i64 = 7;", "    let r = apply("]
    for k in range(n):
        lines.append("        " + f"fn(x{k}: i64) => apply(")
    lines.append("        " + f"fn(x{n}: i64) => x{n} +% c,")
    for k in range(n - 1, -1, -1):
        lines.append("        " + f"x{k} +% 1),")
    lines.append("        0);")
    lines.append("    kprint(\"{}\\n\", r);")
    return "\n".join([
        "fn apply(f: fn(i64) i64, x: i64) i64 { return f(x); }",
        "",
        "pub fn main() {",
        "\n".join(lines),
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
