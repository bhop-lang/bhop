"""Kernel closure specialization (spec 12.2): n kernel functions in short chains.

Study section 2, row "Kernel closure specialization"; section 3.11. Kernel
function i of a chain takes a closure, wraps it in a new literal and passes
it to function i+1, so each is compiled once per closure that reaches it.
Chains are 8 deep, below the planned specialization depth limit, so the
number of specializations is linear in n. n is the number of kernel
functions (one line each).
"""

SIZES = (1000, 16000)
BUILD = True

DEPTH = 8


def generate(n):
    out = []
    chains = max(1, n // DEPTH)
    for c in range(chains):
        out.append(f"kernel fn k{c}_{DEPTH}(x: f32, f: fn(f32) f32) f32 {{ return f(x); }}")
        for d in range(DEPTH - 1, -1, -1):
            out.append(f"kernel fn k{c}_{d}(x: f32, f: fn(f32) f32) f32 {{"
                       f" return k{c}_{d + 1}(x, fn(y) => f(y) + {d}.0); }}")
    out += ["", "fn run(xs: []f32, ys: []mut f32) {"]
    for c in range(chains):
        out.append("    for (i in 0..xs.len()) {")
        out.append(f"        ys[i] = k{c}_0(xs[i], fn(v) => v * 2.0);")
        out.append("    }")
    out += [
        "}",
        "",
        "pub fn main() {",
        "    let xs = [4]f32{};",
        "    var ys = [4]f32{};",
        "    run(xs, mut ys);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
