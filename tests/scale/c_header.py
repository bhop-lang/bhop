"""C header import (spec 13.4): a header of n function declarations.

Study section 2, row "C header import"; section 3.13. The program imports
one local header declaring n functions and calls each. Translating the
header and resolving the calls must be linear in the header's size. Only
`check` runs, since the functions have no definitions to link. n is the
number of functions (one header line and one call each).
"""

SIZES = (2000, 32000)


def generate(n):
    header = ["#ifndef SCALE_H", "#define SCALE_H", "typedef int scale_int;"]
    for i in range(n):
        if i % 2 == 0:
            header.append(f"int scale_f{i}(int x, long y);")
        else:
            header.append(f"scale_int scale_f{i}(scale_int x, double w);")
    header.append("#endif")
    main = [
        'import c "scale.h" as h;',
        "",
        "pub fn main() {",
        "    var t: i32 = 0;",
    ]
    for i in range(n):
        if i % 2 == 0:
            main.append(f"    t = unsafe {{ h.scale_f{i}(t, {i}) }};")
        else:
            main.append(f"    t = unsafe {{ h.scale_f{i}(t, 1.5) }};")
    main.append("}")
    return {"scale.h": "\n".join(header) + "\n",
            "main.bhop": "\n".join(main) + "\n"}


if __name__ == "__main__":
    import os
    import sys
    n, dest = int(sys.argv[1]), sys.argv[2]
    for rel, text in generate(n).items():
        os.makedirs(os.path.dirname(os.path.join(dest, rel)) or ".",
                    exist_ok=True)
        with open(os.path.join(dest, rel), "w") as fh:
            fh.write(text)
