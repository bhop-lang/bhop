"""Cleanup at exits (spec 6.8, 9.6): n rounds of `try`, `defer` and `errdefer`.

Study section 2, row "Drops, defer, errdefer at exits"; section 3.3. Every
`try` must run every earlier `defer` and `errdefer`; spec 6.8 says each is
compiled once per scope, not once per exit. n is the number of rounds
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
        "fn sink(v: i64) { _ = v; }",
        "",
        "fn chain(x: i64) i64 ! StepError {",
        "    var t: i64 = 0;",
    ]
    for i in range(n):
        out.append(f"    let v{i} = try step(x);")
        out.append(f"    defer sink(v{i});")
        out.append(f"    errdefer sink(v{i} + 1);")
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
