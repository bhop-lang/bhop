"""Lane-wise vector operations (spec 3.3): n statements on `vec[f32, 64]`.

Study section 2, row "Lane-wise operations". Each round compares, blends
and adds 64-lane vectors. Code must stay O(n): one vector operation per
statement, not one branch per lane. n is the number of rounds (three
statements each).
"""

SIZES = (500, 8000)
BUILD = True


def generate(n):
    out = [
        "fn lanes(a: vec[f32, 64], b: vec[f32, 64]) vec[f32, 64] {",
        "    var v = a;",
    ]
    for i in range(n):
        out.append(f"    let m{i} = v .< b;")
        out.append(f"    let w{i} = blend(m{i}, b, v);")
        out.append(f"    v = w{i} + a;")
    out += [
        "    return v;",
        "}",
        "",
        "pub fn main() {",
        "    let a = vec[f32, 64](1);",
        "    let b = vec[f32, 64](2);",
        "    _ = lanes(a, b);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
