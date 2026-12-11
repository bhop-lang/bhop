"""Call results borrowing captured slices (spec 7.5, CL3, CL12): length n.

Study section 2, row "Borrow checking". `s{k}` is the result of a call
through a literal that captures `s{k-1}` and returns a slice of it, so
the result borrows what `s{k-1}` borrows (not the local itself), and each
literal is checked as a borrow of the one slice before it. Copying the
sources along the chain is O(n^2); sharing them is linear. n counts the
slices.
"""

SIZES = (4000, 64000)


def generate(n):
    out = ['import "std/io";', "fn calls(f: fn() []u64) []u64 { return f(); }",
           "pub fn main() {"]
    out.append("    let l = List.from([_]u64{ 1, 2, 3 });")
    out.append("    let s0 = l[..];")
    for k in range(1, n):
        out.append(f"    let s{k} = calls(fn() => s{k - 1}[0..]);")
    out.append(f'    io.print("{{}}\\n", s{n - 1}[2]);')
    out.append("}")
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
