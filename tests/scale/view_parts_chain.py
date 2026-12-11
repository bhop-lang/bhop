"""Nested view structs (spec 7.5, loan clauses): depth n.

Study section 2, row "Borrow checking". `V{k}` holds `V{k-1}` and a `u64`,
and each level has a function taking a `V{k}` and returning a `&u64`
into it, written `@borrows(v)`, so the body check walks the argument's
nested fields at every level. A set of part types copied per type is O(k) for level k, O(n^2)
memory in all; an answer cached per (type, U) is linear in memory. Time
may grow faster, since a depth-k struct has k nested fields, but must stay
within the ratio. n counts the levels.
"""

SIZES = (500, 4000)


def generate(n):
    out = ["view struct V0 { s: []u8; n0: u64; }"]
    for k in range(1, n + 1):
        out.append(f"view struct V{k} {{ i: V{k - 1}; n{k}: u64; }}")
    out.append("fn get0(v: V0) @borrows(v) &u64 { return &v.n0; }")
    for k in range(1, n + 1):
        out.append(f"fn get{k}(v: V{k}) @borrows(v) &u64 {{ return &v.n{k}; }}")
    out.append("pub fn main() {")
    out.append("    var a = List[u8].new();")
    out.append("    a.push(1);")
    out.append("    let v0 = V0{ s = a[..], n0 = 0 };")
    out.append("    var t: u64 = *get0(v0) + 0;")
    for k in range(1, n + 1):
        out.append(f"    let v{k} = V{k}{{ i = v{k - 1}, n{k} = {k % 7} }};")
        out.append(f"    t +%= *get{k}(v{k});")
    out.append('    kprint("{}\\n", t);')
    out.append("}")
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
