"""Select arms and cancellation exits (spec 11.5, 7.4): n selects, each an exit.

A select without a cancelled arm propagates cancellation and drops every
live owned local. Each round declares one more
`List` that stays live to the end, so a compiler that copies its cleanup
list to every exit does quadratic work. n is the number of rounds (about
five statements each).
"""

SIZES = (1000, 16000)
BUILD = True


def generate(n):
    out = [
        'import "std/time";',
        'import "std/runtime";',
        "fn pump() i64 ! runtime.Cancelled {",
        "    var total: i64 = 0;",
        "    var keep: usize = 0;",
    ]
    for i in range(n):
        out.append(f"    var l{i} = List[i64].new();")
        out.append("    select {")
        out.append(f"        time.after(0 * time.SECOND) => {{ l{i}.push({i}); total += {i}; }},")
        out.append("        _ => {},")
        out.append("    }")
    for i in range(n):
        out.append(f"    keep += l{i}.len();")
    out += [
        "    return total + keep as i64;",
        "}",
        "",
        "pub fn main() {",
        "    _ = pump() catch 0;",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
