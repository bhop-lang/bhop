"""Borrow checking (spec 7.3, 7.5): n small functions of ten borrows each.

Study section 2, row "Borrow checking": per-function state must be freed
when the function is done. n is the number of functions (about 30
statements each).
"""

SIZES = (500, 8000)


def generate(n):
    out = ["fn sum(xs: []i32) i32 { return xs[0]; }"]
    for j in range(n):
        body = ["    var t: i32 = 0;"]
        for i in range(10):
            body.append(f"    let s{i} = a[0..2];\n    t += sum(s{i});\n    a[0] = t;")
        body.append("    return t;")
        out.append(f"fn work_{j}(a: mut [4]i32) i32 {{\n" + "\n".join(body) + "\n}")
    out.append("pub fn main() {\n    var a = [4]i32{};")
    for j in range(n):
        out.append(f"    _ = work_{j}(mut a);")
    out.append("}\n")
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
