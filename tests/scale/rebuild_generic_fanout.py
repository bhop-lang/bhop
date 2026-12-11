"""Rebuild after editing a generic instantiated once per module (8.7, 10.4).

Study section 2, row "Monomorphization". A build scaling generator for
the fan-out shape: each of n modules of two files declares a struct type
of its own and instantiates the pub generic core.pick with it, so pick has
n instances. The edit changes pick's body on the same line. Each of the n
instances must be generated again (test-contract 7.3 rule 8), and nothing
else may be: no importer is checked or generated, and no other interface
is computed. So the rebuild's codegen count, less n, and every other
count are the same at every size (REBUILD_PER_N), and its time and memory
may grow linearly. The build from an empty cache must be linear in n. n is
the number of modules instantiating pick.
"""

SIZES = (100, 1600)

REBUILD_PER_N = {"codegen": 1}


def core_file(body):
    return "\n".join([
        "pub fn pick[T](a: move T, b: move T, first: bool) @carries(a, b) T {",
        f"    return {body};",
        "}",
        "",
    ])


def generate(n):
    files = {"core/pick.bhop": core_file("if (first) a else b")}
    for i in range(n):
        files[f"u{i}/run.bhop"] = "\n".join([
            'import "core";',
            "",
            "pub fn run(x: i64) i64 {",
            "    let s = core.pick(S{ v = x }, S{ v = x + 1 }, x > 50);",
            "    return s.v + local(x);",
            "}",
            "",
        ])
        files[f"u{i}/types.bhop"] = "\n".join([
            "pub struct S { pub v: i64; }",
            "",
            "fn local(x: i64) i64 {",
            f"    return x % {i % 50 + 2};",
            "}",
            "",
        ])
    main = [f'import "u{i}";' for i in range(n)]
    main += ["", "pub fn main() {", "    var t: i64 = 0;"]
    for i in range(n):
        main.append(f"    t += u{i}.run({i % 100});")
    main += ['    kprint("{}\\n", t);', "}", ""]
    files["main.bhop"] = "\n".join(main)
    return files


def edit(n):
    """The files the edit replaces: pick's body in core changes."""
    return {"core/pick.bhop": core_file("if (first) b else a")}


if __name__ == "__main__":
    import os
    import sys
    n, dest = int(sys.argv[1]), sys.argv[2]
    for rel, text in generate(n).items():
        os.makedirs(os.path.dirname(os.path.join(dest, rel)) or ".",
                    exist_ok=True)
        with open(os.path.join(dest, rel), "w") as fh:
            fh.write(text)
