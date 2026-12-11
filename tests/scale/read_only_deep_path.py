"""Deep field paths through references (spec 7.3, 7.5): a chain of n
view structs, each holding a `&` to the next, read through a read-only
`self` at full depth in one expression, `self.a.a. ... .a.v`, plus a
chain of n `let`s, each reading the next `&` field from the one before.

Study section 2, row "Borrow checking". Each field step of a path
dereferences one reference and extends the place by one projection. Storing each prefix of the path as a place of its own, with
all of its projections copied, is O(n) per step and O(n^2) for one
path; sharing the prefix, or a temporary per dereference, keeps a step
O(1). n counts the view structs.
"""

SIZES = (4000, 16000)


def generate(n):
    out = ['import "std/io";', "struct L { v: u64; }"]
    for k in range(n):
        nxt = f"V{k + 1}" if k + 1 < n else "L"
        out.append(f"view struct V{k} {{ a: &{nxt}; }}")
    path = "self" + ".a" * n
    out.append(f"fn V0.get(self) u64 {{ return {path}.v; }}")
    out.append("fn V0.chain(self) u64 {")
    out.append("    let b0 = self.a;")
    for k in range(1, n - 1):
        out.append(f"    let b{k} = b{k - 1}.a;")
    out.append(f"    return b{n - 2}.a.v;")
    out.append("}")
    out.append('pub fn main() { io.print("ok\\n"); }')
    return "\n".join(out) + "\n"
