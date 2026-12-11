"""Early exits from a scope (spec 11.3): n `try` exits inside one `scope` block.

Study section 2, rows "scope, spawn" and "Drops, defer, errdefer at exits";
section 3.3. Every `try` in the block exits it early, so each must cancel
the scope, wait for its tasks (whose borrows of `data` stay live until
then), and destroy the block's locals, owned `List`s among them. A
compiler that copies this cancel-and-wait, or the cleanup of the enclosing
scopes, to each exit does n * n work. n is the number of `try` statements
(three statements each).
"""

SIZES = (1500, 21000)
BUILD = True


def generate(n):
    out = [
        "enum StepError: Format { Negative; }",
        "",
        "fn step(i: i64) i64 ! StepError {",
        "    if (i < 0) { fail .Negative; }",
        "    return i;",
        "}",
        "",
        "fn total(xs: []u32) u32 {",
        "    var t: u32 = 0;",
        "    for (x in xs) { t +%= x; }",
        "    return t;",
        "}",
        "",
        "fn chain(x: i64, data: []u32) i64 ! StepError {",
        "    var t: i64 = 0;",
        "    scope {",
        "        let a = spawn total(data);",
        "        let b = spawn total(data);",
    ]
    for i in range(n):
        out.append(f"        var l{i} = List[i64].new();")
        out.append(f"        l{i}.push(try step(x));")
        out.append(f"        t +%= l{i}.len() as i64;")
    out += [
        "        t +%= (a.join() +% b.join()) as i64;",
        "    }",
        "    return t;",
        "}",
        "",
        "pub fn main() void ! StepError {",
        "    let data = [4]u32{ 1, 2, 3, 4 };",
        "    _ = try chain(1, data);",
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
