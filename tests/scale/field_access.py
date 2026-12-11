"""Field access in wide structs (spec 5.6, 7.3, 7.5): n fields of each kind.

Study section 2, rows "Name resolution" and "Borrow checking". A plain
struct of n `u64` fields is updated field by field, once in one method and
once more by n methods of one statement each; a view struct of n `W`
fields, each a view struct held by value, advances each one's slice, and a
view struct of n `[]u8` fields advances each slice. Looking a field up by a
scan of the struct's fields, or tracking a borrow per field by scanning
the others, is O(n) per access and O(n^2) in all; an index per struct
keeps each access O(1) amortized. n counts the fields of each struct.
"""

SIZES = (4000, 16000)


def generate(n):
    out = ['import "std/io";', "struct P {"]
    for k in range(n):
        out.append(f"    a{k}: u64;")
    out.append("}")
    out.append("fn P.all(mut self) {")
    for k in range(n):
        out.append(f"    self.a{k} += 1;")
    out.append("}")
    for k in range(n):
        out.append(f"fn P.m{k}(mut self) {{ self.a{k} += {k % 5}; }}")
    out.append("view struct W { s: []u8; }")
    out.append("view struct H {")
    for k in range(n):
        out.append(f"    h{k}: W;")
    out.append("}")
    for k in range(n):
        out.append(f"fn H.adv{k}(mut self) {{ self.h{k}.s = self.h{k}.s[1..]; }}")
    out.append("view struct R {")
    for k in range(n):
        out.append(f"    r{k}: []u8;")
    out.append("}")
    for k in range(n):
        out.append(f"fn R.adv{k}(mut self) {{ self.r{k} = self.r{k}[1..]; }}")
    out.append('pub fn main() { io.print("ok\\n"); }')
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
