"""Stores in a function literal with many captures (spec 5.11, 7.5): one `fn` literal capturing n slices, n `u64`s and n `str`s.

Study section 2, row "Borrow checking", for function literals. The
literal reads every captured slice and stores plain and managed values
into the other captures: each `u64` receives the next one plus a slice's
length, a running total receives every length, and each `str` the next
one. A literal may store no value that holds a borrow into a capture
(7.5), so each store is checked on its own, where it is written, and
neither the stores nor the captures may be compared with each other.
n is the number of captured slices (six statements each).
"""

SIZES = (500, 8000)


def generate(n):
    s = [
        "    var a = List[u8].new();",
        "    a.push(1);",
        "    var total: u64 = 0;",
    ]
    for i in range(n + 1):
        s.append(f"    let s{i} = a[..];")
        s.append(f"    var n{i}: u64 = {i};")
        s.append(f"    var k{i} = \"k{i}\";")
    s.append("    let f = fn() {")
    for i in range(n):
        s.append(f"        n{i} = n{i + 1} +% s{i}.len() as u64;")
        s.append(f"        total +%= s{i + 1}.len() as u64;")
        s.append(f"        k{i} = k{i + 1};")
    s.append("    };")
    s += [
        "    f();",
        "    f();",
        "    kprint(\"{} {} {}\\n\", n0, total, k0.len());",
    ]
    return "\n".join([
        "pub fn main() {",
        "\n".join(s),
        "}",
        "",
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
