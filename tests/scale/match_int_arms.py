"""Match exhaustiveness on integers (spec 6.6): n literal and range arms.

Study section 2, row "Match exhaustiveness and unreachable arms"; section
3.4. A `match` on a `u32` with n arms, alternating literals and ranges,
then `_`. Interval splitting makes this O(n log n). n is the number of arms
(one line each).
"""

SIZES = (2000, 32000)


def generate(n):
    out = [
        "fn classify(x: u32) u32 {",
        "    var r: u32 = 0;",
        "    match (x) {",
    ]
    for i in range(n):
        if i % 2 == 0:
            out.append(f"        {4 * i} => {{ r = {i}; }},")
        else:
            out.append(f"        {4 * i}..={4 * i + 2} => {{ r = {i}; }},")
    out += [
        "        _ => { r = 1; },",
        "    }",
        "    return r;",
        "}",
        "",
        "pub fn main() {",
        "    _ = classify(7);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
