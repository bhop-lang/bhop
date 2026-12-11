"""Conformance through constrained methods (spec 8.3, 3.1): nesting depth n.

Study section 2, row "Conformance, kinds, sendability"; section 3.5. Level i
is `Pair[L(i-1), Many[L(i-1)]]`, which conforms to `Eq` only through the
constrained methods `Pair[A: Eq, B: Eq].eq` and `Many[T: Eq].eq`; one
generic call asks whether the deepest level conforms. Unmemoized, that
question is asked 2^n times. `Many` holds its values in a `List`, which
keeps the value's size linear in n. n is the depth (two lines per level); level i has type depth 2i + 1,
so 4n stays within the type depth limit of 64 (spec 3.10).
"""

SIZES = (4, 7)


def generate(n):
    out = [
        "struct Pair[A, B] { a: A; b: B; }",
        "",
        "pure fn Pair[A: Eq, B: Eq].eq(self, other: Pair[A, B]) bool {",
        "    return self.a == other.a && self.b == other.b;",
        "}",
        "",
        "struct Many[T] { items: List[T]; }",
        "",
        "pure fn Many[T: Eq].eq(self, other: Many[T]) bool {",
        "    for (i, x in self.items) {",
        "        if (x != other.items[i]) { return false; }",
        "    }",
        "    return true;",
        "}",
        "",
        "fn needs_eq[T: Eq](x: T, y: T) bool { return x == y; }",
        "",
        "type L0 = u32;",
    ]
    for i in range(1, n + 1):
        out.append(f"type L{i} = Pair[L{i - 1}, Many[L{i - 1}]];")
        out.append(f"fn check{i}(x: L{i}) bool {{ return needs_eq(x, x); }}")
    out += [
        "",
        "pub fn main() {}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
