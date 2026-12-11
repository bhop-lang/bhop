"""Structured tasks (spec 11.2): n borrowing tasks in scopes.

Study section 2, row "scope, spawn"; section 3.12. Each scope spawns tasks
that borrow disjoint parts of one array, mutably and immutably; their
borrows end together at the scope's end, so one borrow set per scope is
enough. n is the number of spawns (one statement each).
"""

SIZES = (2000, 32000)


def generate(n):
    out = [
        "fn fill(xs: []mut u32, v: u32) { for (mut x in xs) { x = v; } }",
        "fn total(xs: []u32) u32 {",
        "    var t: u32 = 0;",
        "    for (x in xs) { t +%= x; }",
        "    return t;",
        "}",
        "",
        "fn work(data: []mut u32, other: []u32) u32 {",
        "    var t: u32 = 0;",
    ]
    for s in range(max(1, n // 4)):
        out.append("    scope {")
        out.append("        var (lo, hi) = data.split_at(2);")
        out.append(f"        spawn fill(mut lo, {s});")
        out.append(f"        spawn fill(mut hi, {s + 1});")
        out.append("        let a = spawn total(other);")
        out.append("        let b = spawn total(other);")
        out.append("        t +%= a.join() +% b.join();")
        out.append("    }")
    out += [
        "    return t;",
        "}",
        "",
        "pub fn main() {",
        "    var data = [4]u32{};",
        "    let other = [4]u32{};",
        "    _ = work(mut data, other);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
