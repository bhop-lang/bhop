"""Deep paths through `ref` objects (spec 7.3, 7.6): a chain of n structs,
each holding a `ref` to the next and a `List[u8]`, read at full depth in
one expression, and sliced at every step of a chain of `let`s.

Study section 2, row "Borrow checking". Each slice through a `ref` is an
access whose place is as deep as its path; finding the place's top node,
its last dereference or whether it passes a container's data by walking
the path is O(depth) per access and O(n^2) in total. n counts the
structs.
"""

SIZES = (2000, 8000)


def generate(n):
    out = ['import "std/io";', "struct L { v: u64; }"]
    for k in range(n):
        nxt = f"N{k + 1}" if k + 1 < n else "L"
        out.append(f"struct N{k} {{ a: ref {nxt}; s: List[u8]; }}")
    path = "r" + ".a" * n
    out.append(f"fn get(r: ref N0) u64 {{ return {path}.v; }}")
    out.append("fn chain(r: ref N0) u64 {")
    out.append("    let b0 = r.a;")
    out.append("    let s0 = b0.s[..];")
    for k in range(1, n - 1):
        out.append(f"    let b{k} = b{k - 1}.a;")
        out.append(f"    let s{k} = b{k}.s[..];")
    out.append(f"    return b{n - 2}.a.v + (s0.len() as u64);")
    out.append("}")
    out.append('pub fn main() { io.print("ok\\n"); }')
    return "\n".join(out) + "\n"
