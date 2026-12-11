"""Long chains of binary operators (spec 5.2; diagnostics.md, nesting-too-deep).

Study section 2, row "Expressions" (parsing and checking one expression).
One function returns a left-associative sum of n terms, and another a `&&`
chain of n comparisons. A chain is not nesting, so a compiler that walks
the left spine recursively, or counts each operator as a level, fails or
grows its stack with n. n counts the terms of each chain.
"""

SIZES = (4000, 64000)


def generate(n):
    terms = " + ".join("a" for _ in range(n))
    ands = " && ".join("a > 0" for _ in range(n))
    return (
        "fn sum(a: i64) i64 {\n"
        f"    return {terms};\n"
        "}\n"
        "\n"
        "fn all(a: i64) bool {\n"
        f"    return {ands};\n"
        "}\n"
        "\n"
        "pub fn main() {\n"
        '    kprint("{} {}\\n", sum(1), all(1));\n'
        "}\n"
    )


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
