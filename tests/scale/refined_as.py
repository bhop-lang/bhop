"""`where` checks at `as` (spec 14.4, 5.6): n conversions into refined types.

Study section 2, row "where checks at as"; sections 3.8 and 3.9. Each
conversion of a run-time value into a refined distinct type checks the
type's predicate; 14.4 says the predicate compiles to one check per type,
not one copy per site. n is the number of conversions (two statements
each).
"""

SIZES = (2000, 32000)
BUILD = True


def generate(n):
    out = [
        "type Percent = distinct u8 where self <= 100 && self != 13;",
        "",
        "pure fn even(x: u32) bool { return x % 2 == 0; }",
        "type Even = distinct u32 where even(self as u32) && self as u32 < 1_000_000;",
        "",
        "fn convert(xs: []u8) u32 {",
        "    var t: u32 = 0;",
    ]
    for i in range(n):
        if i % 2 == 0:
            out.append(f"    let p{i} = xs[{i % 4}] as Percent;")
            out.append(f"    t +%= (p{i} as u8) as u32;")
        else:
            out.append(f"    let e{i} = (xs[{i % 4}] as u32 * 2) as Even;")
            out.append(f"    t +%= e{i} as u32;")
    out += [
        "    return t;",
        "}",
        "",
        "pub fn main() {",
        "    let xs = [_]u8{ 1, 2, 3, 4 };",
        "    _ = convert(xs);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
