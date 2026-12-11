"""Conflict checks against a live borrow beside a deep path (spec 7.3):
a chain of n view structs, each holding a `&` to the next, read by a
chain of `let`s that starts at `arr[1].v` while `&mut arr[0].x` is live.

Study section 2, row "Borrow checking". Every read is checked against the
live mutable loan of `arr[0].x`. Deciding whether two places overlap by
walking each up to their common ancestor is O(depth) per check and O(n^2)
for the chain; cached jump pointers keep it O(log n). n counts the view
structs.
"""

SIZES = (4000, 16000)


def generate(n):
    out = ['import "std/io";', "struct L { v: u64; }"]
    for k in range(n):
        nxt = f"V{k + 1}" if k + 1 < n else "L"
        out.append(f"view struct V{k} {{ a: &{nxt}; }}")
    out.append("view struct W { x: u64; v: V0; }")
    out.append("fn f(w0: W, w1: W) u64 {")
    out.append("    var arr = [2]W{ w0, w1 };")
    out.append("    let m = &mut arr[0].x;")
    out.append("    let b0 = arr[1].v.a;")
    for k in range(1, n - 1):
        out.append(f"    let b{k} = b{k - 1}.a;")
    out.append("    *m += 1;")
    out.append(f"    return b{n - 2}.a.v;")
    out.append("}")
    out.append('pub fn main() { io.print("ok\\n"); }')
    return "\n".join(out) + "\n"
