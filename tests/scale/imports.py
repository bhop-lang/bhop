"""Many imported modules (spec 10.1-10.4): n modules imported by one program.

Study section 2, row "Interface extraction and early cutoff". Each module
declares `pub` types, constants and functions; the program imports every
one and uses its interface. Interface extraction and import resolution must
be linear in the number of modules. (Early cutoff on edits is not a
single-compile cost, so it is not measured here.) n is the number of
modules (about ten lines each).
"""

SIZES = (200, 3200)


def generate(n):
    files = {}
    for m in range(n):
        files[f"mod{m}/mod{m}.bhop"] = "\n".join([
            f"pub struct Item: Eq {{ pub id: u32; pub weight: i64; }}",
            f"pub const LIMIT: u32 = {m + 100};",
            "pub fn make(id: u32) Item { return Item{ id = id, weight = 1 }; }",
            "pub fn Item.heavier(self, other: Item) bool {",
            "    return self.weight > other.weight;",
            "}",
            "",
        ])
    main = [f'import "mod{m}";' for m in range(n)]
    main += ["", "pub fn main() {", "    var t: u32 = 0;"]
    for m in range(n):
        main.append(f"    let a{m} = mod{m}.make(mod{m}.LIMIT);")
        main.append(f"    if (!a{m}.heavier(a{m}) && a{m} == a{m}) {{ t +%= a{m}.id; }}")
    main.append("}")
    files["main.bhop"] = "\n".join(main) + "\n"
    return files


if __name__ == "__main__":
    import os
    import sys
    n, dest = int(sys.argv[1]), sys.argv[2]
    for rel, text in generate(n).items():
        os.makedirs(os.path.dirname(os.path.join(dest, rel)) or ".",
                    exist_ok=True)
        with open(os.path.join(dest, rel), "w") as fh:
            fh.write(text)
