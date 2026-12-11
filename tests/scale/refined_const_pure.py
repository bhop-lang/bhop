"""`where` on constants (spec 2.7, 14.4): n constants whose predicate calls `pure`.

Study section 2, row "where on constants"; section 3.8. The predicate calls
a `pure` function, so it is not a constant expression over `self`, and each
constant is checked at run time: in the function for locals, before `main`
for module-level ones. Nothing is evaluated at compile time. n is the number
of constants (one line each).
"""

SIZES = (4000, 64000)
BUILD = True


def generate(n):
    out = [
        "pure fn even(x: u32) bool { return x % 2 == 0; }",
        "type Even = distinct u32 where even(self as u32);",
        "",
    ]
    m = n // 2
    for i in range(m):
        out.append(f"let E{i}: Even = {2 * i};")
    out += [
        "",
        "fn locals() u32 {",
        "    var t: u32 = 0;",
    ]
    for i in range(m):
        out.append(f"    let e{i}: Even = {2 * i};")
        out.append(f"    t +%= e{i} as u32 +% E{i} as u32;")
    out += [
        "    return t;",
        "}",
        "",
        "pub fn main() {",
        "    _ = locals();",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
