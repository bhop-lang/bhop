"""Format-string checking (std 5.2): a value nested n structs deep.

Study section 2, row "Format-string checking". Level i holds a level i-1
value and a `List` of them, all with derived `Format`, and one `io.print`
formats the deepest level with `{:x}`, which applies only if it applies to
every field and element. Checked once per type, that is O(n); unmemoized it
is 2^n. The `List` keeps the value's size linear in n, and named structs
have type depth 1. n is the depth (one line per level).
"""

SIZES = (6, 10)


def generate(n):
    out = [
        'import "std/io";',
        "",
        "struct L0: Format { v: u32; }",
    ]
    for i in range(1, n + 1):
        out.append(f"struct L{i}: Format {{ a: L{i - 1}; b: List[L{i - 1}]; }}")
    out += [
        "",
        f"fn show(x: L{n}) {{",
        '    io.print("{:x} {:>8}\\n", x, x);',
        "}",
        "",
        "pub fn main() {}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
