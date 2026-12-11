"""Type reachability for marks across many calls (spec 7.6): n functions, each borrowing into an object beside a `ref` to the rest of a chain of n types.

Study section 2, row "Mark omission, cycle tracking". `g<i>` passes
`mut x.v`, a borrow into a `T<i>`, beside `x.next`, a `?ref T<i+1>`, so
whether the mark is needed depends on whether `T<i+1>` can reach `T<i>`
(7.6). It cannot, but finding that out walks the chain from `T<i+1>` to
its end. Without remembering what each type reaches, the n calls walk
n^2 / 2 types in all. n is the number of types and of functions.
"""

SIZES = (500, 8000)
BUILD = True


def generate(n):
    out = [f"struct T{n} {{ v: i64; }}"]
    for i in range(n - 1, -1, -1):
        out.append(f"struct T{i} {{ next: ?ref T{i+1}; v: i64; }}")
    out.append("")
    for i in range(n):
        out.append(f"fn h{i}(v: mut i64, t: ?ref T{i+1}) {{ v += 1; }}")
        out.append(f"fn g{i}(x: ref T{i}) {{ h{i}(mut x.v, x.next); }}")
    out += ["", "pub fn main() {"]
    for i in range(n):
        out.append(f"    g{i}(new(T{i}{{ next = null, v = 0 }}));")
    out += ["}", ""]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
