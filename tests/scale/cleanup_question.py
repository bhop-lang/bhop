"""Cleanup at exits (spec 6.8, 7.4, 9.2): one function with n `let v = try f();`.

Study section 2, row "Drops, defer, errdefer at exits"; section 3.3. Every
`try` is an exit, and every earlier local is in scope at it, so a compiler
that copies the cleanup of each scope to each exit does n * n work. n is the
number of `try` statements (two statements each).
"""

SIZES = (2000, 32000)
BUILD = True


def generate(n):
    out = [
        "enum StepError: Format { Negative; }",
        "",
        "fn step(i: i64) i64 ! StepError {",
        "    if (i < 0) { fail .Negative; }",
        "    return i;",
        "}",
        "",
        "fn chain(x: i64) i64 ! StepError {",
        "    var t: i64 = 0;",
    ]
    for i in range(n):
        out.append(f"    let v{i} = try step(x);")
        out.append(f"    t +%= v{i};")
    out += [
        "    return t;",
        "}",
        "",
        "pub fn main() void ! StepError {",
        "    _ = try chain(1);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
