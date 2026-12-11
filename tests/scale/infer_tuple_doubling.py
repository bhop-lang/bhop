"""Inferred types that share structure (spec 8.2, 2.7): depth n.

Study section 2, row "Type inference"; section 3. Local i is a tuple of
two copies of local i-1, starting from an untyped constant, so every
local's type is inferred, and the number type is defaulted at the end of
the body. The source and the type's graph are linear in n, while the type
written out as a tree has 2^n leaves: a compiler that resolves the
inferred types without sharing does 2^n work, one that resolves each
distinct type once does n. 32 stays within the type depth limit of 64
(spec 3.10).
"""

SIZES = (8, 16, 32)


def generate(n):
    out = ["fn deep() {", "    let t0 = 1;"]
    for i in range(1, n + 1):
        out.append(f"    let t{i} = (t{i - 1}, t{i - 1});")
    out += [
        f"    _ = t{n};",
        "}",
        "",
        "pub fn main() { deep(); }",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
