"""Expected types into generic calls (spec 8.2 rules 1 and 2): n calls.

Study section 2, row "Expected types, generic inference"; section 3.6.
Each round calls a generic function with a plain expected type, and one
whose expected type is an optional around the result, which rule 1 strips.
A checker that undoes a failed equation by copying every inference
variable of the body does n * n work. n is the number of rounds (four
statements each).
"""

SIZES = (2000, 32000)


def generate(n):
    out = [
        "fn id[T: Plain](x: T) T { return x; }",
        "fn pair[T: Plain](x: T) (T, T) { return (x, x); }",
        "",
        "fn work(i: u64) u64 {",
        "    var t: u64 = 0;",
    ]
    for k in range(n):
        out.append(f"    let x{k}: u64 = id(i);")
        out.append(f"    let p{k}: ?(u64, u64) = pair(x{k});")
        out.append(f"    let q{k} = p{k} ?? (0, 0);")
        out.append(f"    t +%= x{k} +% q{k}.1;")
    out += [
        "    return t;",
        "}",
        "",
        "pub fn main() {",
        "    _ = work(1);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
