"""Stored borrows (spec 7.5, 7.6): one holder borrowed again and again in straight-line code.

Study section 2, row "Borrow checking". Each function pushes, or has a
call store, n borrows into one list. In `push_one` and `call_one` every
borrow is of the same local or the same field of one `ref` object, so a
checker that compares each new loan with every loan the list already
holds, or re-walks the list's loans at each store, is quadratic. In
`push_many` and `ref_many` each borrow is of a new local, whose loans
the list then holds together, with a 7.6 mark for each `ref` object in
`ref_many`. n is the number of stores per function (five functions of
about n statements each).
"""

SIZES = (2000, 32000)


def generate(n):
    out = [
        "struct B { l: List[u8]; }",
        "fn putl(out: mut @carries(x) List[[]u8], x: []u8) { out.push(x); }",
        "fn put2(out: mut @carries(x, y) List[[]u8], x: []u8, y: []u8) { out.push(x); out.push(y[1..]); }",
    ]

    body = ["    var out = List[[]u8].new();",
            "    let l = List.from([_]u8{ 1, 2, 3 });"]
    body += ["    out.push(l[1..]);"] * n
    out.append("fn push_one() usize {\n" + "\n".join(body)
               + "\n    return out.len();\n}")

    body = ["    var out = List[[]u8].new();",
            "    let b = new(B{ l = List.from([_]u8{ 1, 2 }) });"]
    body += ["    putl(mut out, b.l[..]);\n    out.push(b.l[1..]);"] * n
    out.append("fn call_one() usize {\n" + "\n".join(body)
               + "\n    return out.len();\n}")

    body = ["    var out = List[[]u8].new();",
            "    let l = List.from([_]u8{ 1, 2, 3 });"]
    body += [f"    let s{i} = l[..];\n    put2(mut out, s{i}, l[1..]);"
             for i in range(n)]
    out.append("fn store_sources() usize {\n" + "\n".join(body)
               + "\n    return out.len();\n}")

    body = ["    var out = List[[]u8].new();"]
    body += [f"    let l{i} = List.from([_]u8{{ 1, 2, 3 }});\n    out.push(l{i}[1..]);"
             for i in range(n)]
    out.append("fn push_many() usize {\n" + "\n".join(body)
               + "\n    return out.len();\n}")

    body = ["    var out = List[[]u8].new();"]
    body += [f"    let b{i} = new(B{{ l = List.from([_]u8{{ 1, 2 }}) }});\n"
             f"    putl(mut out, b{i}.l[..]);\n    out.push(b{i}.l[1..]);"
             for i in range(n)]
    out.append("fn ref_many() usize {\n" + "\n".join(body)
               + "\n    return out.len();\n}")

    out.append("pub fn main() {\n"
               "    let t = push_one() + call_one() + store_sources() + push_many() + ref_many();\n"
               "    kprint(\"{}\\n\", t);\n}\n")
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
