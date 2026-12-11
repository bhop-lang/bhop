"""Rebuild after editing a pub generic body imported everywhere (8.7, 10.4).

Study section 2, rows "Monomorphization" and "Interface extraction and
early cutoff". A build scaling generator: n modules of two files each
import the module core and call its pub generic twice with an i64 and an
f64, so the program has the two instances twice[i64] and twice[f64]
whatever n is. The edit changes twice's body on the same line. That
changes core's instantiation interface but no check interface, so the two
instances are generated again and no importer is checked or generated
again, nor is any importer's interface computed again: the rebuild's work
is the same at every n, and its time and memory must stay flat. The build
from an empty cache must be linear in n. n is the number of modules
calling twice.
"""

SIZES = (100, 1600)


def core_files(body):
    return {
        "core/twice.bhop": "\n".join([
            "pub fn twice[T: Number](x: T) T {",
            f"    return {body};",
            "}",
            "",
        ]),
        "core/box.bhop": "\n".join([
            "pub struct Box { pub v: i64; pub f: f64; }",
            "",
            "pub fn boxed(v: i64, f: f64) Box {",
            "    return Box{ v = v, f = f };",
            "}",
            "",
        ]),
    }


def generate(n):
    files = core_files("x + x")
    for i in range(n):
        files[f"u{i}/run.bhop"] = "\n".join([
            'import "core";',
            "",
            "pub fn run(x: i64) core.Box {",
            "    let f: f64 = 0.5;",
            "    return core.boxed(core.twice(x) + local(x), core.twice(f));",
            "}",
            "",
        ])
        files[f"u{i}/local.bhop"] = "\n".join([
            "fn local(x: i64) i64 {",
            f"    return x % {i % 50 + 2};",
            "}",
            "",
        ])
    main = [f'import "u{i}";' for i in range(n)]
    main += ["", "pub fn main() {", "    var t: i64 = 0;",
             "    var s: f64 = 0;"]
    for i in range(n):
        main.append(f"    let b{i} = u{i}.run({i % 100});")
        main.append(f"    t += b{i}.v;")
        main.append(f"    s += b{i}.f;")
    main += ['    kprint("{} {}\\n", t, s);', "}", ""]
    files["main.bhop"] = "\n".join(main)
    return files


def edit(n):
    """The files the edit replaces: twice's body in core changes."""
    return {"core/twice.bhop": core_files("x + x + x")["core/twice.bhop"]}


if __name__ == "__main__":
    import os
    import sys
    n, dest = int(sys.argv[1]), sys.argv[2]
    for rel, text in generate(n).items():
        os.makedirs(os.path.dirname(os.path.join(dest, rel)) or ".",
                    exist_ok=True)
        with open(os.path.join(dest, rel), "w") as fh:
            fh.write(text)
