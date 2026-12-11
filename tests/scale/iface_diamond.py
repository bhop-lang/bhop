"""Interface includes in diamonds (spec 8.1, 8.6): depth n.

Study section 2, row "Conformance, kinds, sendability". Level k has two
interfaces `A{k}` and `B{k}` that both include `I{k-1}`, and `I{k}`, which
includes both, so the include graph of `Top` has 2^n paths down to `I0`.
A struct conforms to `Top`, a generic function constrained by `Top` calls a
method of `I0` and one of `W`, and `dyn` values upcast from `Top` to `I0` and
to every `I{k}`. Walking includes without a visited set, or without a
memoized include set per interface, is exponential here. n is the depth
(four lines per level).
"""

SIZES = (500, 8000)


def generate(n):
    out = [
        "interface W { fn w(self) i32; }",
        "interface I0 { fn f0(self) i32; }",
    ]
    for k in range(1, n + 1):
        out.append(f"interface A{k}: I{k - 1} {{ fn a{k}(self) i32; }}")
        out.append(f"interface B{k}: I{k - 1} {{ fn b{k}(self) i32; }}")
        out.append(f"interface I{k}: A{k}, B{k} {{ }}")
    out.append(f"interface Top: I{n}, W {{ }}")
    out.append("")
    out.append("struct S: Top { v: i32; }")
    out.append("fn S.w(self) i32 { return 1; }")
    out.append("fn S.f0(self) i32 { return 0; }")
    for k in range(1, n + 1):
        out.append(f"fn S.a{k}(self) i32 {{ return {k % 7}; }}")
        out.append(f"fn S.b{k}(self) i32 {{ return {k % 5}; }}")
    out.append("")
    out.append("fn use_top[T: Top](t: T) i32 { return t.f0() + t.w(); }")
    out.append("")
    out.append("fn down(x: dyn Top) i32 {")
    out.append("    var s: i32 = 0;")
    for k in range(n, -1, -1):
        out.append(f"    let d{k}: dyn I{k} = x;")
        out.append(f"    s +%= d{k}.f0();")
    out.append("    return s;")
    out.append("}")
    out += [
        "",
        "pub fn main() {",
        "    let s = S{ v = 1 };",
        '    kprint("{} {}\\n", use_top(s), down(s));',
        "}",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
