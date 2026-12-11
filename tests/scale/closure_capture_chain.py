"""Closures capturing closures (spec 7.5, CL3): a chain of length n.

Study section 2, row "Borrow checking". `f{k}` is a `fn` literal that
calls `f{k-1}`, so it borrows the closure before it, and a call through
the last one borrows what the whole chain captures. Flattening the
captures per closure is O(n^2); keeping them as a link to the previous
closure is linear. n counts the closures.
"""

SIZES = (4000, 64000)


def generate(n):
    out = ['import "std/io";', "fn call(f: fn() u64) u64 { return f(); }",
           "pub fn main() {"]
    out.append("    let f0 = fn() u64 { return 1; };")
    for k in range(1, n):
        out.append(f"    let f{k} = fn() => f{k - 1}() +% 1;")
    out.append(f'    io.print("{{}}\\n", call(f{n - 1}));')
    out.append("}")
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
