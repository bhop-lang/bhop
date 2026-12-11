"""Task borrows held to the end of a scope (spec 11.2, 7.3): n tasks in one scope.

Study section 2, row "scope, spawn"; section 3.12. A task's borrow of a
value of the enclosing function lasts until its scope exits, not until its
last use, so here all n borrows are live together through the rest of the
scope: n tasks each borrow a different local `List` read-only, then the block
reads each local (allowed under a read-only borrow), and after the scope
each local is written. A checker that tests every access against every
live borrow, rather than against the borrows of the place it touches, or
that copies the live set to every point of the scope, is quadratic here.
n is the number of spawns (four statements each).
"""

SIZES = (1000, 16000)


def generate(n):
    out = [
        "fn total(xs: []u32) u32 {",
        "    var t: u32 = 0;",
        "    for (x in xs) { t +%= x; }",
        "    return t;",
        "}",
        "",
        "fn work() u32 {",
        "    var t: u32 = 0;",
    ]
    for i in range(n):
        out.append(f"    var a{i} = List.from([_]u32{{ {i % 7}, 1 }});")
    out.append("    scope {")
    for i in range(n):
        out.append(f"        _ = spawn total(a{i});")
    for i in range(n):
        out.append(f"        t +%= a{i}[1];")
    out.append("    }")
    for i in range(n):
        out.append(f"    a{i}[0] = t;")
    out.append(f"    return t +% a{n - 1}[0];")
    out += [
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
