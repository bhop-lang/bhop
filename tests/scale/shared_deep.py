"""Reads through `shared` along a long path (spec 7.7, 3.5): a chain of n struct types linked by `ref`, frozen and read down the whole chain.

Study section 2, row "Conformance, kinds, sendability". Reading a field
through a `shared T` gives a sendable value at every component (7.7): a
`ref U` field gives a `shared U` and a `?Weak[U]` field a `?shared U`, so
`s.next.next ... .v` converts the type of every step, and `freeze` checks
the object graph of the whole chain. The type of each field read through
`shared` must be formed once per type, not once per step of the path or
per enclosing type. The path is split into `let`s of 32 steps, so no
expression nests deeper than a parser allows. n is the number of types,
and the length of the path.
"""

SIZES = (250, 4000)
BUILD = True


def generate(n):
    out = [f"struct T{n} {{ v: i64; }}"]
    for i in range(n - 1, -1, -1):
        out.append(f"struct T{i} {{ next: ref T{i+1}; w: ?Weak[T{i+1}]; }}")
    out += ["", "pub fn main() {", f"    let x{n} = new(T{n}{{ v = 7 }});"]
    for i in range(n - 1, -1, -1):
        out.append(f"    let x{i} = new(T{i}{{ next = x{i+1}, w = null }});")
    out.append("    let p0 = freeze(x0);")
    k = 0
    for j in range(0, n, 32):
        out.append(f"    let p{k+1} = p{k}" + ".next" * min(32, n - j) + ";")
        k += 1
    out.append(f"    kprint(\"{{}}\\n\", p{k}.v);")
    out += ["}", ""]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
