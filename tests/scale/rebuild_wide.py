"""Rebuild after one body edit in a wide program (spec 10.4, test-contract 6).

Study section 2, row "Interface extraction and early cutoff". A build
scaling generator: main imports n leaf modules of three files each, and
the edit changes the body of a private function in leaf0, on the same
line. The build from an empty cache must be linear in n; the rebuild after
the edit must check and generate the same few units at every n, and its
time and memory must stay flat. n is the number of leaf modules.
"""

SIZES = (100, 1600)


def leaf_files(i, add):
    return {
        f"leaf{i}/types.bhop": "\n".join([
            "pub struct Item { pub id: i64; pub w: i64; }",
            "",
            "pub const SCALE: i64 = 3;",
            "",
        ]),
        f"leaf{i}/ops.bhop": "\n".join([
            "pub fn make(id: i64) Item {",
            "    return Item{ id = id, w = weight(id) };",
            "}",
            "",
            "fn weight(x: i64) i64 {",
            f"    return x % 7 + {add};",
            "}",
            "",
        ]),
        f"leaf{i}/score.bhop": "\n".join([
            "pub fn score(it: Item) i64 {",
            "    return it.id * it.w + SCALE;",
            "}",
            "",
        ]),
    }


def generate(n):
    files = {}
    for i in range(n):
        files.update(leaf_files(i, 1))
    main = [f'import "leaf{i}";' for i in range(n)]
    main += ["", "pub fn main() {", "    var t: i64 = 0;"]
    for i in range(n):
        main.append(f"    t += leaf{i}.score(leaf{i}.make({i % 100}));")
    main += ['    kprint("{}\\n", t);', "}", ""]
    files["main.bhop"] = "\n".join(main)
    return files


def edit(n):
    """The files the edit replaces: weight's body in leaf0 changes."""
    return {"leaf0/ops.bhop": leaf_files(0, 2)["leaf0/ops.bhop"]}


if __name__ == "__main__":
    import os
    import sys
    n, dest = int(sys.argv[1]), sys.argv[2]
    for rel, text in generate(n).items():
        os.makedirs(os.path.dirname(os.path.join(dest, rel)) or ".",
                    exist_ok=True)
        with open(os.path.join(dest, rel), "w") as fh:
            fh.write(text)
