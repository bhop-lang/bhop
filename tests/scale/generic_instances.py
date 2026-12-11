"""Monomorphization (spec 8.2, 8.7): n struct types, each instantiating generics.

Study section 2, row "Monomorphization"; section 3.2. Each type
instantiates a generic function, a generic struct and a constrained method,
so the program has about 3n instances, each checked once. n is the number
of types (about six lines each).
"""

SIZES = (500, 8000)


def generate(n):
    out = [
        "struct Wrap[T] { inner: T; tag: u32; }",
        "",
        "fn Wrap[T: Eq].same(self, other: Wrap[T]) bool {",
        "    return self.inner == other.inner && self.tag == other.tag;",
        "}",
        "",
        "fn both[T: Eq + Plain](a: T, b: T) bool { return a == b; }",
        "",
    ]
    for k in range(n):
        out.append(f"struct S{k}: Eq {{ a: u32; b: i64; }}")
        out.append(f"fn use{k}() bool {{")
        out.append(f"    let s = S{k}{{ a = {k}, b = 1 }};")
        out.append(f"    let w = Wrap{{ inner = s, tag = 1 }};")
        out.append(f"    return both(s, s) && w.same(w);")
        out.append("}")
    out.append("pub fn main() {")
    out.append("    var t: u32 = 0;")
    for k in range(n):
        out.append(f"    if (use{k}()) {{ t +%= 1; }}")
    out.append("}")
    out.append("")
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
