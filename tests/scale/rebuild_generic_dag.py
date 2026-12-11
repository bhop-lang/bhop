"""Rebuild after editing the generic under a layered DAG (8.7, 10.4).

Study section 2, row "Monomorphization", and section 3.2. A build scaling
generator for the DAG shape: module d{i} has four pub generics f0 to f3,
two in each of its two files, and each instantiates two of the layer
below (f{j} calls f{j} and f{j+1 mod 4} of d{i-1}); the generics of d0
call the pub generic core.leaf. main instantiates the top layer with i64
and f64, so every generic has two instances, and the number of paths from
the top to leaf is 2^n. The edit changes leaf's body on the same line.
An instance's key holds no callee body (spec 8.7), so only leaf's two
instances are generated again, and the rebuild's work, time and memory
must stay flat. A key that holds callee bodies regenerates all 8n + 2
instances, and one computed by walking the paths without memoizing is
exponential. Each call picks one of its two callees at run time, so the
program runs in linear time. The build from an empty cache must be
linear in n. n is the number of layers.
"""

SIZES = (100, 1600)

WIDTH = 4


def leaf_file(body):
    return "\n".join([
        "pub fn leaf[T: Number](x: T) T {",
        f"    return {body};",
        "}",
        "",
    ])


def fn_text(i, j):
    if i == 0:
        a = b = "core.leaf(x)"
    else:
        a = f"d{i - 1}.f{j}(x, !left)"
        b = f"d{i - 1}.f{(j + 1) % WIDTH}(x, !left)"
    return [
        f"pub fn f{j}[T: Number](x: T, left: bool) T {{",
        f"    if (left) {{ return {a} + x; }}",
        f"    return {b} + x;",
        "}",
        "",
    ]


def generate(n):
    files = {"core/leaf.bhop": leaf_file("x + x")}
    for i in range(n):
        imp = 'import "core";' if i == 0 else f'import "d{i - 1}";'
        for name, js in (("a", (0, 1)), ("b", (2, 3))):
            text = [imp, ""]
            for j in js:
                text += fn_text(i, j)
            files[f"d{i}/{name}.bhop"] = "\n".join(text)
    top = f"d{n - 1}"
    calls = []
    for j in range(WIDTH):
        calls.append(f"    t += {top}.f{j}({j + 1}, {'true' if j % 2 else 'false'});")
        calls.append(f"    s += {top}.f{j}(f, {'false' if j % 2 else 'true'});")
    files["main.bhop"] = "\n".join([
        f'import "{top}";',
        "",
        "pub fn main() {",
        "    let f: f64 = 0.25;",
        "    var t: i64 = 0;",
        "    var s: f64 = 0;",
    ] + calls + [
        '    kprint("{} {}\\n", t, s);',
        "}",
        "",
    ])
    return files


def edit(n):
    """The files the edit replaces: leaf's body in core changes."""
    return {"core/leaf.bhop": leaf_file("x + x + x")}


if __name__ == "__main__":
    import os
    import sys
    n, dest = int(sys.argv[1]), sys.argv[2]
    for rel, text in generate(n).items():
        os.makedirs(os.path.dirname(os.path.join(dest, rel)) or ".",
                    exist_ok=True)
        with open(os.path.join(dest, rel), "w") as fh:
            fh.write(text)
