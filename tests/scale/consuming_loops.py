"""Consuming loops (spec 6.5), built: n pairs of nested loops whose inner body moves an element out.

A loop consumes its operand when the operand is written `move e` (6.5,
"Consuming loops"): the outer loop consumes `hs`, its owned `h` lets the
inner loop consume `move h.items`, a part of it, whose owned `r` the body
moves out, and the body's read of `h.n` reads a part not moved. Each loop's
checking and lowering must cost the same whatever the number of loops
before it. n is the number of loop pairs (three lines each).
"""

SIZES = (500, 8000)
BUILD = True


def generate(n):
    s = ["    var out = List[R].new();"]
    for i in range(n):
        s.append(f"    var hs{i} = List[H].new();")
        s.append(f"    hs{i}.push(H{{ items = List[R].new(), n = {i} }});")
        s.append(f"    for (h in move hs{i}) {{ for (r in move h.items) {{ if (r.id > h.n) {{ out.push(r); }} }} }}")
    s.append("    return out.len();")
    return "\n".join([
        "struct R { id: i64; }",
        "",
        "fn R.drop(mut self) {}",
        "",
        "struct H { items: List[R]; n: i64; }",
        "",
        "fn work() usize {",
        "\n".join(s),
        "}",
        "",
        "pub fn main() {",
        "    _ = work();",
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
