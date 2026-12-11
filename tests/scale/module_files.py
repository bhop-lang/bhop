"""A module of many files (spec 10.1): n files in one program directory.

Study section 2, row "Module = directory". All files of a directory form one
module, so a compiler reads all of them; the cost must stay linear in their
total size. n is the number of files (ten functions each).
"""

SIZES = (200, 3200)


def generate(n):
    files = {}
    for f in range(n):
        lines = []
        for k in range(10):
            lines.append(f"fn f{f}_{k}(x: u32) u32 {{ return x +% {k}; }}")
        lines.append(f"fn file{f}(x: u32) u32 {{")
        lines.append("    var t = x;")
        for k in range(10):
            lines.append(f"    t = f{f}_{k}(t);")
        lines.append("    return t;")
        lines.append("}")
        files[f"part{f}.bhop"] = "\n".join(lines) + "\n"
    main = ["pub fn main() {", "    var t: u32 = 0;"]
    for f in range(n):
        main.append(f"    t = file{f}(t);")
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
