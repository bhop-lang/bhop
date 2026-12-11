"""Optional chaining, run time (spec 5.5, 7.6): read-only `?.` and `!`
chains through `?ref` fields, evaluated in a loop, cost what a path of
plain `ref` fields costs.

Study section 2, row "Borrow checking; mark omission", at run time. A
chain that only reads makes no borrow that outlives it, and no code runs
while its links are evaluated, so nothing can reach the objects through
another path: 7.6 needs no mark for it, as for a read through plain `ref`
fields. A compiler that pushes and pops a mark for each link does constant
work per link several times that of the load. n counts the links of each
chain. RUN: the program is built and run, and its time stays within the
runner's BASELINE_RATIO of baseline(n), which reads two paths of n plain
`ref` fields (one struct type per level) the same number of times. Both
grow faster than n once the nodes leave the cache, so only the ratio is
checked.
"""

import sys

SIZES = (25, 200)
RUN = True
ITERATIONS = 4000000


def _main(roots, body):
    return [
        "pub fn main() {",
        f"    let roots = {roots};",
        "    var t: u64 = 0;",
        f"    for (i in 0..{ITERATIONS}) {{",
        "        let r = roots[(t & 1) as usize];",
        "        let s = roots[((t + 1) & 1) as usize];",
        f"        t += {body};",
        "    }",
        '    io.print("{}\\n", t);',
        "}",
    ]


def generate(n):
    opt = "?.a" * (n - 1)
    unw = "!.a" * (n - 1)
    return "\n".join([
        'import "std/io";',
        "struct N { a: ?ref N; v: u64; }",
        "fn chain(n: u64, v: u64) ref N {",
        "    var cur = new(N{ a = null, v = v });",
        "    for (i in 0..n) { cur = new(N{ a = cur, v = i }); }",
        "    return cur;",
        "}",
        f"fn read(r: ref N, s: ref N) u64 {{ return (r.a{opt}?.v ?? 0) + s.a{unw}!.v; }}",
    ] + _main(f"List.from([_]{{ chain({n}, 1), chain({n}, 2) }})",
              "read(r, s)")) + "\n"


def baseline(n):
    lines = ['import "std/io";', "struct T0 { v: u64; }"]
    for k in range(1, n + 1):
        lines.append(f"struct T{k} {{ n: ref T{k - 1}; v: u64; }}")
    lines.append(f"fn build(v: u64) ref T{n} {{")
    lines.append("    let c0 = new(T0{ v = v });")
    for k in range(1, n + 1):
        lines.append(f"    let c{k} = new(T{k}{{ n = c{k - 1}, v = {k} }});")
    lines.append(f"    return c{n};")
    lines.append("}")
    path = ".n" * n
    lines.append(f"fn read(r: ref T{n}, s: ref T{n}) u64 {{ return r{path}.v + s{path}.v; }}")
    return "\n".join(lines + _main("List.from([_]{ build(1), build(2) })",
                                   "read(r, s)")) + "\n"


if __name__ == "__main__":
    if len(sys.argv) > 2 and sys.argv[2] == "baseline":
        sys.stdout.write(baseline(int(sys.argv[1])))
    else:
        sys.stdout.write(generate(int(sys.argv[1])))
