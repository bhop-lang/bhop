"""`where` on constants (spec 2.7, 3.3, 14.4): n constants of a refined type.

Study section 2, row "where on constants"; section 3.8. The type's
predicate is a constant expression over `self`, so every constant is checked
at compile time, half at module level and half as locals. n is the number of
constants (one line each). refined_const_pure covers predicates that call a
`pure` function.
"""

SIZES = (4000, 64000)


def generate(n):
    out = [
        "type Percent = distinct u8 where self <= 100 && self != 13;",
        "",
    ]
    m = n // 2
    for i in range(m):
        out.append(f"const P{i}: Percent = {i % 13};")
    out += [
        "",
        "fn locals() u32 {",
        "    var t: u32 = 0;",
    ]
    for i in range(m):
        out.append(f"    let p{i}: Percent = {i % 13};")
        out.append(f"    t +%= (p{i} as u8) as u32 +% (P{i} as u8) as u32;")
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
