"""A loan on every prefix of a deep path (spec 7.3, the copy rule): a
chain of n view structs, each holding a `&` to the next, read by
`let bK = rK-1.a; let rK = &*bK;`, so each step reads through a reference
whose target's place, a path through the step before, is borrowed. (There
is no reference to a reference, so the target is borrowed with `&*`.)

Study section 2, row "Borrow checking". A value read from a place drops
the loans of the places that contain it. Visiting every ancestor that
has loans is O(depth) per read and O(n^2) here, where every prefix has
one; one intersection with a set kept per place keeps a read
proportional to the loans the value holds. n counts the view structs.
"""

SIZES = (4000, 16000)


def generate(n):
    out = ['import "std/io";', "struct L { v: u64; }"]
    for k in range(n):
        nxt = f"V{k + 1}" if k + 1 < n else "L"
        out.append(f"view struct V{k} {{ a: &{nxt}; }}")
    out.append("fn V0.chain(self) u64 {")
    out.append("    let b0 = self.a;")
    out.append("    let r0 = &*b0;")
    for k in range(1, n - 1):
        out.append(f"    let b{k} = r{k - 1}.a;")
        out.append(f"    let r{k} = &*b{k};")
    out.append(f"    return b{n - 2}.a.v + r{n - 2}.a.v;")
    out.append("}")
    out.append('pub fn main() { io.print("ok\\n"); }')
    return "\n".join(out) + "\n"
