"""Literal typing by a later use (spec 2.7, 8.2 rule 3): n bindings.

Study section 2, row "Literal typing, later-use inference". Each binding's
literal type is fixed only by a use several statements later, and some
lists get their element type from a later `push`, so the body's inference
state stays live until the body ends. It must stay linear. n is the number
of rounds (four statements each).
"""

SIZES = (2000, 32000)


def generate(n):
    out = [
        "fn take8(x: u8) u32 { return x as u32; }",
        "fn take16(x: i16) u32 { return (x + 1000) as u32; }",
        "",
        "fn work() u32 {",
        "    var t: u32 = 0;",
    ]
    for i in range(n):
        out.append(f"    let a{i} = {i % 200};")
        out.append(f"    let b{i} = a{i};")
        if i % 8 == 0:
            out.append(f"    var l{i} = List.new();")
            out.append(f"    l{i}.push(b{i}); t +%= take8(l{i}.pop() ?? 0);")
        elif i % 2 == 0:
            out.append(f"    let c{i} = b{i} + 1;")
            out.append(f"    t +%= take8(c{i});")
        else:
            out.append(f"    let c{i} = -b{i};")
            out.append(f"    t +%= take16(c{i});")
    out += [
        "    return t;",
        "}",
        "",
        "pub fn main() {",
        "    _ = work();",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
