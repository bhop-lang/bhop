"""Rebuild after editing the generic at the bottom of a chain (8.7, 10.4).

Study section 2, row "Monomorphization". A build scaling generator for
the chain shape: module c{i} has a pub generic g whose body calls the g of
c{i-1}, and main instantiates the g of the last module with i64, f64 and
i32, so every g in the chain has three instances. The edit changes the
body of g in c0, at the bottom, on the same line. An instance's key holds
its own body and the definitions of its arguments, never the bodies of the
generics it instantiates (spec 8.7), so only the three instances of c0's
g are generated again, at every depth, and the rebuild's work, time and
memory must stay flat. A key that holds callee bodies regenerates all 3n
instances. The build from an empty cache must be linear in n. n is the
number of modules in the chain.
"""

SIZES = (100, 1600)


def module_files(i, leaf_body):
    if i == 0:
        g = [
            "pub fn g[T: Number](x: T) T {",
            f"    return {leaf_body};",
            "}",
            "",
        ]
    else:
        g = [
            f'import "c{i - 1}";',
            "",
            "pub fn g[T: Number](x: T) T {",
            f"    return c{i - 1}.g(x) + x;",
            "}",
            "",
        ]
    info = [
        "pub fn depth() i64 {",
        f"    return {i};",
        "}",
        "",
    ]
    return {f"c{i}/g.bhop": "\n".join(g), f"c{i}/info.bhop": "\n".join(info)}


def generate(n):
    files = {}
    for i in range(n):
        files.update(module_files(i, "x + x"))
    last = f"c{n - 1}"
    files["main.bhop"] = "\n".join([
        f'import "{last}";',
        "",
        "pub fn main() {",
        "    let f: f64 = 0.5;",
        "    let s: i32 = 1;",
        f'    kprint("{{}} {{}} {{}} {{}}\\n", {last}.g(1), {last}.g(f), '
        f"{last}.g(s), {last}.depth());",
        "}",
        "",
    ])
    return files


def edit(n):
    """The files the edit replaces: g's body in c0 changes."""
    return {"c0/g.bhop": module_files(0, "x + x + x")["c0/g.bhop"]}


if __name__ == "__main__":
    import os
    import sys
    n, dest = int(sys.argv[1]), sys.argv[2]
    for rel, text in generate(n).items():
        os.makedirs(os.path.dirname(os.path.join(dest, rel)) or ".",
                    exist_ok=True)
        with open(os.path.join(dest, rel), "w") as fh:
            fh.write(text)
