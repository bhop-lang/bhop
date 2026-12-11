"""Managed locals at last uses and exits (spec 7.2, 7.4, 7.8): n `ref` locals in one function.

Study section 2, row "Drops, defer, errdefer at exits", for managed values.
Every `ref` local is copied, moved at its last use (7.2, Last-use moves),
passed to a `move` parameter on one branch only, or kept in a list, and
each is followed by a `try`, which must release every `ref` still held at
that point. Finding last uses and the references live at each exit must be
done once per function, not once per local and exit. n is the number of
`ref` locals (three to four statements each).
"""

SIZES = (1000, 16000)
BUILD = True


def generate(n):
    out = [
        "enum StepError: Format { Negative; }",
        "",
        "struct Obj { v: i64; }",
        "",
        "fn step(i: i64) i64 ! StepError {",
        "    if (i < 0) { fail .Negative; }",
        "    return i;",
        "}",
        "",
        "fn sink(r: move ref Obj) i64 { return r.v; }",
        "",
        "fn chain(x: i64) i64 ! StepError {",
        "    var keep = List[ref Obj].new();",
        "    var t: i64 = 0;",
    ]
    for i in range(n):
        out.append(f"    let r{i} = new(Obj{{ v = try step(x) }});")
        k = i % 4
        if k == 0:
            out.append(f"    keep.push(r{i});")
        elif k == 1:
            out.append(f"    let s{i} = r{i};")
            out.append(f"    t +%= s{i}.v;")
        elif k == 2:
            out.append(f"    if (x > {i}) {{ t +%= sink(r{i}); }} else {{ t +%= r{i}.v; }}")
        else:
            out.append(f"    t +%= r{i}.v;")
            out.append(f"    t +%= sink(r{i});")
        out.append(f"    t +%= try step(x);")
    out += [
        "    return t +% keep.len() as i64;",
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
