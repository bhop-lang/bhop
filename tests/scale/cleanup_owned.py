"""Cleanup at exits (spec 7.4, 9.2): n owned locals, each followed by a `try`.

Study section 2, row "Drops, defer, errdefer at exits"; section 3.3. Every
`try` must drop every live `List` declared before it, and one of them is
moved on one path only, so it needs a drop flag. n is the number of lists
(three statements each).
"""

SIZES = (1000, 16000)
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
        "fn consume(xs: move List[i64]) usize { return xs.len(); }",
        "",
        "fn chain(x: i64) usize ! StepError {",
        "    var t: usize = 0;",
    ]
    for i in range(n):
        out.append(f"    var l{i} = List[i64].new();")
        out.append(f"    l{i}.push(try step(x));")
        if i % 16 == 0:
            out.append(f"    if (x > {i}) {{ t += consume(l{i}); }}")
        else:
            out.append(f"    t += l{i}.len();")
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
