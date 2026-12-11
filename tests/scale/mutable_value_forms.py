"""Mutable value semantics at scale (spec 3.6, 7.5, 8.6): the forms that
replace mutable borrows held in values, each n times in one function.

Study section 2, row "Borrow checking". A function makes n calls of a
`mut self` method through a `dyn mut Sink` parameter, each passing the
same `str`: a `dyn mut I` holds no borrow, so such a call makes no loans
of its arguments' places, and tracking one per call against the others
would be O(n^2). A view struct holding n view structs by value advances
each one's slice, and then reads each one's slice into a local and stores
it back, where a scan of the other fields per access would be O(n^2). A
function pushes n slices of one parameter into a `mut List[[]u8]`
parameter, each a loan the list takes from the same source. n counts the
calls, the fields, and the pushes.
"""

SIZES = (4000, 16000)


def generate(n):
    out = ['import "std/io";',
           "interface Sink { fn puts(mut self, s: str); }",
           "struct Acc { n: usize; }",
           "fn Acc.puts(mut self, s: str) { self.n += s.len(); }",
           "fn run(v: mut dyn Sink, s: str) {"]
    for _ in range(n):
        out.append("    v.puts(s);")
    out.append("}")
    out.append("view struct W { s: []u8; }")
    out.append("view struct V {")
    for k in range(n):
        out.append(f"    f{k}: W;")
    out.append("}")
    out.append("fn V.adv(mut self) {")
    for k in range(n):
        out.append(f"    self.f{k}.s = self.f{k}.s[1..];")
    out.append("}")
    out.append("fn V.reread(mut self) {")
    for k in range(n):
        out.append(f"    let t{k} = self.f{k}.s;")
    for k in range(n):
        out.append(f"    self.f{k}.s = t{k};")
    out.append("}")
    out.append("fn collect(x: []u8, out: mut @carries(x) List[[]u8]) {")
    for k in range(n):
        out.append(f"    out.push(x[{k % 3}..]);")
    out.append("}")
    out.append("pub fn main() {")
    out.append("    var a = Acc{ n = 0 };")
    out.append('    run(mut a, "ab");')
    out.append("    let bytes = [_]u8{ 1, 2, 3, 4 };")
    out.append("    var parts = List[[]u8].new();")
    out.append("    collect(bytes[..], mut parts);")
    out.append('    io.print("{} {}\\n", a.n, parts.len());')
    out.append("}")
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
