"""Structural `==` on a large array (spec 5.4): `[n]u32 == [n]u32`.

Study section 2, row "Structural ==, derived methods"; section 3.5. The
source has a constant size; the generated code must compare in a loop, not
once per element. n is the array length.
"""

SIZES = (4000, 64000)
BUILD = True


def generate(n):
    return "\n".join([
        f"fn same(a: [{n}]u32, b: [{n}]u32) bool {{ return a == b; }}",
        "",
        "pub fn main() {",
        f"    let a = [{n}]u32{{}};",
        "    let b = a;",
        "    if (!same(a, b)) { panic(\"different\"); }",
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
