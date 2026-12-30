"""Derived record Encode/Decode grows linearly with fields (spec 8.8; C5).

Every defaulted field is both encoded and decoded through the public JSON API.
The source and static type description have n entries; repeatedly rescanning
all fields while building/checking each entry violates the compile-cost rule.
"""

SIZES = (1000, 4000)
# This reproduces checker/derivation cost, not downstream C compilation.
# Fixed-array codec_fixed_array retains build/code-size coverage.
BUILD = False


def generate(n):
    out = ['import "pkg/json";', 'struct Record: Encode, Decode {']
    out += [f'    f{i}: i64 = {i};' for i in range(n)]
    out += ['}', 'pub fn main() void ! Error {',
            '    let value = try json.decode[Record]("{}".as_bytes(), .{});',
            '    _ = try json.encode(value, .{});', '}', '']
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
