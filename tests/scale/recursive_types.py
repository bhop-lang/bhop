"""Recursive generic types (spec 3.1, 8.3): n types like `Tree[T]`.

Study section 2, row "Conformance, kinds, sendability"; section 3.5. Each
`Tree{k}[T]` holds a `List` of itself, so its kind and its conformance to
`Clone` and `Format` depend on themselves and are decided coinductively; each is asked once
per type. n is the number of types (five lines each).
"""

SIZES = (250, 4000)


def generate(n):
    out = ["fn dup[T: Clone](x: T) T { return x.clone(); }", ""]
    for k in range(n):
        out.append(f"struct Tree{k}[T]: Clone, Format {{ v: T; kids: List[Tree{k}[T]]; }}")
        out.append(f"fn use{k}(t: Tree{k}[u32]) usize {{")
        out.append("    let c = dup(t);")
        out.append("    return c.kids.len();")
        out.append("}")
    out += ["", "pub fn main() {}", ""]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
