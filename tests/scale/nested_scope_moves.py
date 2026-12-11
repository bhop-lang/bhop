"""Drop flags in nested scopes (spec 7.2, 7.4, 9.2): n levels, each owning a value moved on one branch.

Study section 2, row "Drops, defer, errdefer at exits". Every level of
the nesting declares an owned `List`, moves it into `eat` on one branch
only, so it needs a drop flag, and opens the next level inside an `if`.
The `try` at the bottom must release every list still owned on the way out
through all n scopes. Cleanup code emitted per scope must not repeat the
cleanup of the enclosing scopes, and the generated C must not grow faster
than the source (gcc's jump threading made one such shape grow about 3
times per doubling). n is the nesting depth (three statements per level).
"""

SIZES = (60, 60)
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
        "fn eat(l: move List[i64]) i64 { return l.len() as i64; }",
        "",
        "fn nest(x: i64) i64 ! StepError {",
        "    var t: i64 = 0;",
    ]
    for i in range(n):
        pad = "    " * (i + 1)
        out.append(f"{pad}var l{i} = List[i64].new();")
        out.append(f"{pad}if (x > {i}) {{ t += eat(l{i}); }}")
        out.append(f"{pad}if (x != {i}) {{")
    out.append("    " * (n + 1) + "t += try step(x);")
    for i in reversed(range(n)):
        out.append("    " * (i + 1) + "}")
    out += [
        "    return t;",
        "}",
        "",
        "pub fn main() void ! StepError {",
        "    _ = try nest(1);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
