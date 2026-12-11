"""Rebuild after editing a private body of a widely imported module (10.4).

Study section 2, row "Interface extraction and early cutoff". A build
scaling generator: n modules of two files each import the module core,
whose pub functions call a private helper, and main imports the n
modules. The edit changes the body of core's private helper on the same
line. core's check interface is unchanged, so no importer is checked or
generated again: the rebuild's work is the same at every n, and its time
and memory must stay flat. The build from an empty cache must be linear
in n. n is the number of modules importing core.
"""

SIZES = (100, 1600)


def core_files(add):
    return {
        "core/point.bhop": "\n".join([
            "pub struct Pt { pub x: i64; pub y: i64; }",
            "",
            "pub fn norm(p: Pt) i64 {",
            "    return abs1(p.x) + abs1(p.y);",
            "}",
            "",
            "fn abs1(v: i64) i64 {",
            "    return if (v < 0) -v else v;",
            "}",
            "",
        ]),
        "core/mix.bhop": "\n".join([
            "pub fn mix(x: i64) i64 {",
            "    return helper(x) * 2;",
            "}",
            "",
            "fn helper(x: i64) i64 {",
            f"    return x % 97 + {add};",
            "}",
            "",
        ]),
    }


def generate(n):
    files = core_files(3)
    for i in range(n):
        files[f"u{i}/run.bhop"] = "\n".join([
            'import "core";',
            "",
            "pub fn run(x: i64) i64 {",
            "    return core.mix(x) + local(x);",
            "}",
            "",
        ])
        files[f"u{i}/local.bhop"] = "\n".join([
            'import "core";',
            "",
            "fn local(x: i64) i64 {",
            f"    return core.norm(core.Pt{{ x = x, y = -{i % 50} }});",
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
    """The files the edit replaces: helper's body in core changes."""
    return {"core/mix.bhop": core_files(4)["core/mix.bhop"]}


if __name__ == "__main__":
    import os
    import sys
    n, dest = int(sys.argv[1]), sys.argv[2]
    for rel, text in generate(n).items():
        os.makedirs(os.path.dirname(os.path.join(dest, rel)) or ".",
                    exist_ok=True)
        with open(os.path.join(dest, rel), "w") as fh:
            fh.write(text)
