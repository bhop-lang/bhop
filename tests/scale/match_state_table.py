"""Match exhaustiveness through tuples (spec 6.6): an n-state table.

Study section 2, row "Match exhaustiveness and unreachable arms"; section
3.4. A `match` on a `(State, State)` pair with one arm per diagonal pair and
a final `_`, the shape of a generated state machine. The work measure of 6.6
grows linearly with n here, far below its limit. n is the number of states
(two lines each).
"""

SIZES = (500, 8000)


def generate(n):
    variants = " ".join(f"S{i};" for i in range(n))
    out = [
        f"enum State {{ {variants} }}",
        "",
        "fn step(a: State, b: State) u32 {",
        "    var r: u32 = 0;",
        "    match ((a, b)) {",
    ]
    for i in range(n):
        out.append(f"        (.S{i}, .S{i}) => {{ r = {i}; }},")
    out += [
        "        _ => { r = 0; },",
        "    }",
        "    return r;",
        "}",
        "",
        "pub fn main() {",
        "    _ = step(.S0, .S1);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
