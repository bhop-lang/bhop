"""Fixed-array Decode does not unroll the length (spec 8.8; C5).

Like structural equality on an array, its generated decoder should be one loop
and constant-size element work. The element is a nonzero refined type, so a decoder cannot initialize the
array with a zero literal. The source has constant size as n grows; the
program need not run, since the contract being measured is compilation cost.
"""

SIZES = (4000, 64000)
BUILD = True


def generate(n):
    return "\n".join([
        'import "pkg/json";',
        'type Port = distinct u64 where self > 0;',
        'pub fn main() void ! Error {',
        f'    _ = try json.decode[[{n}]Port]("[]".as_bytes(), .{{}});',
        '}', '',
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))