"""Postconditions in debug builds (spec 14.2): n returns under eight `ensures`.

Study section 2, row "requires, ensures, invariant in debug"; section 3.9.
Every return must check every `ensures` clause; 14.2 says the clauses
compile to one check reached from every return, so code stays O(n). n is the
number of returns (one line each).
"""

SIZES = (1000, 16000)
BUILD = True

CLAUSES = [
    "result <= x + 1",
    "result >= x || result == 0",
    "old(x) == x",
    "result != 4_000_000_000",
    "result % 1 == 0",
    "x < 1_000_000_000 || result == x",
    "result <= 2_000_000_000",
    "result == x || result == 0 || result == x + 1",
]


def generate(n):
    out = [
        "fn pick(x: u32) u32",
        "    requires (x < 1_000_000_000)",
    ]
    out += [f"    ensures ({c})" for c in CLAUSES]
    out.append("{")
    for i in range(n):
        out.append(f"    if (x == {i}) {{ return {i if i % 3 else i + 1}; }}")
    out += [
        "    return x;",
        "}",
        "",
        "pub fn main() {",
        f"    _ = pick({n // 2});",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
