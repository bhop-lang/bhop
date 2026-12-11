"""Exact constant expressions (spec 2.7, 5.9): n constants within the limits.

Study section 2, row "Exact constants"; section 3.7. Three chains of
untyped constants, each defined from the one before: small integers,
integers near the 2^512 bound, and fractions whose denominators stay small;
plus one long sum of fractions per 64 constants. Every value stays within
the bounds of 2.7, so each operation costs a bounded amount. n is the number
of constants (one line each).
"""

SIZES = (4000, 64000)


def generate(n):
    out = [
        "const C0 = 1;",
        "const B0 = (1 << 500) - 1;",
        "const R0 = 0.5;",
        "const S0 = 0.25;",
    ]
    for i in range(1, n // 4 + 1):
        out.append(f"const C{i} = (C{i - 1} * 7 + {i}) % 1_000_003;")
        out.append(f"const B{i} = (B{i - 1} * 3 + {i}) % (1 << 500);")
        out.append(f"const R{i} = R{i - 1} * 0.5 + R{i - 1} * 0.5 + 0.125 * {i % 7}.0;")
        if i % 64 == 0:
            terms = " + ".join(f"{k % 9 + 1}.0 / {1 << (k % 11)}"
                               for k in range(64))
            out.append(f"const S{i} = {terms};")
        else:
            out.append(f"const S{i} = R{i} - R{i - 1} / 4.0;")
    m = n // 4
    out += [
        "",
        "pub fn main() {",
        f"    let c: u64 = C{m};",
        f"    let b = (B{m} % 1000) as u32;",
        f"    let r: f64 = R{m} + S{m};",
        "    if (c == 0 && b == 0 && r == 0.0) { panic(\"zero\"); }",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
