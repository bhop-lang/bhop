"""Kernel subset checks (spec 12.1, 12.2): n kernel functions in a layered call DAG.

Study section 2, row "Kernel subset". Kernel functions sit in layers of
16, and each calls two functions of the next layer, so every function
reaches every function below it along exponentially many paths. The
recursion check (12.2: not recursive through other kernel functions) and
the capability summary (12.3, 10.3) must visit each function and call
once, with strongly connected components or a memoized walk; a walk of
call paths without memoization is exponential in the depth, and one per
function is quadratic. A sequential kernel loop calls the top layer; this
no longer covers parallel lowering. n is the number of kernel functions
(one line each).
"""

SIZES = (1000, 16000)

WIDTH = 16


def generate(n):
    layers = max(2, n // WIDTH)
    out = []
    last = layers - 1
    for j in range(WIDTH):
        out.append(f"kernel fn k{last}_{j}(x: f32) f32 {{ return x * {j + 1}.0; }}")
    for layer in range(last - 1, -1, -1):
        for j in range(WIDTH):
            a = f"k{layer + 1}_{j}"
            b = f"k{layer + 1}_{(j + 1) % WIDTH}"
            out.append(f"kernel fn k{layer}_{j}(x: f32) f32 {{ return {a}(x) + {b}(x * 0.5); }}")
    out += ["", "kernel fn run(xs: []f32, ys: []mut f32, n: usize) {",
            "    for (i in 0..n) {"]
    for j in range(WIDTH):
        out.append(f"        ys[i] = ys[i] + k0_{j}(xs[i]);")
    out += [
        "    }",
        "}",
        "",
        "pub fn main() {",
        "    let xs = [4]f32{};",
        "    var ys = [4]f32{};",
        "    run(xs, mut ys, 4);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
