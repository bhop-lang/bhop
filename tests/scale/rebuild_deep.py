"""Rebuild after one body edit at the bottom of an import chain (spec 10.4).

Study section 2, row "Interface extraction and early cutoff". A build
scaling generator: module m{i} imports m{i-1}, and main imports the last
one, so the chain is n modules deep. Each module has two files. The edit
changes the body of the private function base in m0, at the bottom of the
chain, on the same line: no interface changes, so the rebuild must check
and generate the same few units at every depth, and its time and memory
must stay flat. The build from an empty cache must be linear in n. n is
the number of modules in the chain.
"""

SIZES = (100, 1600)


def module_files(i, base_add):
    if i == 0:
        step = [
            "pub fn step(x: i64) i64 {",
            "    return base(x) % 1000;",
            "}",
            "",
            "fn base(x: i64) i64 {",
            f"    return x + {base_add};",
            "}",
            "",
        ]
    else:
        step = [
            f'import "m{i - 1}";',
            "",
            "pub fn step(x: i64) i64 {",
            f"    return m{i - 1}.step(x) % 1000 + {i % 7};",
            "}",
            "",
        ]
    rec = [
        "pub struct Rec { pub v: i64; pub depth: i64; }",
        "",
        "pub fn rec(x: i64) Rec {",
        f"    return Rec{{ v = step(x), depth = {i} }};",
        "}",
        "",
    ]
    return {f"m{i}/step.bhop": "\n".join(step),
            f"m{i}/rec.bhop": "\n".join(rec)}


def generate(n):
    files = {}
    for i in range(n):
        files.update(module_files(i, 1))
    files["main.bhop"] = "\n".join([
        f'import "m{n - 1}";',
        "",
        "pub fn main() {",
        f"    let r = m{n - 1}.rec(1);",
        '    kprint("{} {}\\n", r.v, r.depth);',
        "}",
        "",
    ])
    return files


def edit(n):
    """The files the edit replaces: base's body in m0 changes."""
    return {"m0/step.bhop": module_files(0, 2)["m0/step.bhop"]}


if __name__ == "__main__":
    import os
    import sys
    n, dest = int(sys.argv[1]), sys.argv[2]
    for rel, text in generate(n).items():
        os.makedirs(os.path.dirname(os.path.join(dest, rel)) or ".",
                    exist_ok=True)
        with open(os.path.join(dest, rel), "w") as fh:
            fh.write(text)
