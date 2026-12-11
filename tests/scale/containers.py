"""Std container instances (std, spec 8.7): n element types in `List` and `Map`.

Study section 2, row "Std containers"; section 3.10. Each of n struct types
is used as the element of a `List` and the value of a `Map`, so the program
has 2n container instances. Each instance's cost must be bounded by a
constant, not by the number of instances so far. n is the number of types
(about eight lines each).
"""

SIZES = (250, 2000)


def generate(n):
    out = []
    for k in range(n):
        out.append(f"struct E{k} {{ a: u32; b: i64; }}")
        out.append(f"fn use{k}() usize {{")
        out.append(f"    var xs = List[E{k}].new();")
        out.append(f"    xs.push(E{k}{{ a = {k}, b = 1 }});")
        out.append(f"    var m = Map[u32, E{k}].new();")
        out.append(f"    _ = m.insert({k}, E{k}{{ a = 1, b = 2 }});")
        out.append("    return xs.len() + m.len();")
        out.append("}")
    out.append("pub fn main() {")
    out.append("    var t: usize = 0;")
    for k in range(n):
        out.append(f"    t += use{k}();")
    out.append("}")
    out.append("")
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
