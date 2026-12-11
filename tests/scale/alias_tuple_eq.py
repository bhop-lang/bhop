"""Structural `==` through deep type aliases (spec 5.4, 4.6): depth n.

Study section 2, row "Structural ==, derived methods"; section 3.5. Alias
level i is a tuple of two level i-1 values, and one function compares the
deepest level with `==`. The source is linear in n; a compiler that inlines
`==` through every level does 2^n work, one that generates one comparison
per type does n. 4n stays within the type depth limit of 64 (spec 3.10).
"""

SIZES = (4, 6)
BUILD = True


def generate(n):
    out = ["type T0 = u32;"]
    for i in range(1, n + 1):
        out.append(f"type T{i} = (T{i - 1}, T{i - 1});")
    out += [
        "",
        f"fn same(a: T{n}, b: T{n}) bool {{ return a == b; }}",
        "",
        "pub fn main() {}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
