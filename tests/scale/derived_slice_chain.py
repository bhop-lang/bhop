"""Derived slices in a chain (spec 7.5, borrows of borrows): length n.

Study section 2, row "Borrow checking". `s{k}` is `s{k-1}[0..]`, so every
slice borrows what the one before it borrows, down to the `List` at the
start of the chain. Copying the set of sources per local, or walking the
chain back at every use, is O(n^2); sharing the answer is linear. n counts
the slices.
"""

SIZES = (4000, 64000)


def generate(n):
    out = ['import "std/io";', "pub fn main() {"]
    out.append("    let l = List.from([_]u64{ 1, 2, 3 });")
    out.append("    let s0 = l[..];")
    for k in range(1, n):
        out.append(f"    let s{k} = s{k - 1}[0..];")
    out.append(f'    io.print("{{}}\\n", s{n - 1}[2]);')
    out.append("}")
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
