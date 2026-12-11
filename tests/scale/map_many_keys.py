"""Map and Set with many keys, run time (std.md 3, spec 8.5): inserting,
finding and removing keys costs constant time each on average.

Study section 2, row "Std containers", at run time. `Map` and `Set` are
hash tables: a key is hashed and found without comparing it with the
other keys, a removal leaves a tombstone, and the entries are compacted
once half of them are removed, so a program that inserts n keys, looks
each up, removes every other one and inserts them again does work linear
in n. A map that searches its entries, or that compacts after every
removal, does quadratic work. n counts the keys, half `i64` and half
`str`. RUN: the program is built and run, and its time and memory grow
linearly with n.
"""

import sys

SIZES = (50000, 1000000)
RUN = True


def generate(n):
    return "\n".join([
        'import "std/io";',
        "import \"std/fmt\";",
        "",
        "pub fn main() {",
        f"    let n: i64 = {n // 2};",
        "    var m: Map[i64, i64] = .new();",
        "    var names: Map[str, i64] = .new();",
        "    var seen: Set[i64] = .new();",
        "    for (i in 0..n) {",
        "        let k = i *% 7919 % (n * 4);",
        "        _ = m.insert(k, i);",
        "        _ = names.insert(fmt.str(\"key{}\", k), i);",
        "        _ = seen.insert(k);",
        "    }",
        "    var sum: i64 = 0;",
        "    for (i in 0..n) {",
        "        let k = i *% 7919 % (n * 4);",
        "        if let (v = m.get(k)) { sum += *v; }",
        "        if let (v = names.get(fmt.str(\"key{}\", k))) { sum += *v; }",
        "        if (seen.contains(k + 1)) { sum += 1; }",
        "    }",
        "    var i: i64 = 0;",
        "    while (i < n) {",
        "        let k = i *% 7919 % (n * 4);",
        "        _ = m.remove(k);",
        "        _ = seen.remove(k);",
        "        i += 2;",
        "    }",
        "    i = 0;",
        "    while (i < n) {",
        "        let k = i *% 7919 % (n * 4);",
        "        _ = m.insert(k, i);",
        "        i += 2;",
        "    }",
        "    var first: i64 = -1;",
        "    for ((k, v) in m) {",
        "        if (first < 0) { first = k + v; }",
        "    }",
        '    io.print("{} {} {} {} {}\\n", m.len(), names.len(), seen.len(), sum, first);',
        "}",
    ]) + "\n"


if __name__ == "__main__":
    sys.stdout.write(generate(int(sys.argv[1]) if len(sys.argv) > 1 else SIZES[0]))
