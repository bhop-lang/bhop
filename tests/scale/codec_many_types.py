"""Independent structural codecs scale with distinct types (spec 8.8; C5).

n unrelated record types each occur in a List and a tuple. An implementation
must cache/resolve each structural codec without scanning all earlier types.
The source, number of instances and generated type descriptions are linear.
"""

SIZES = (1000, 2000)
# This reproduces checker/derivation cost, not downstream C compilation.
# Fixed-array codec_fixed_array retains build/code-size coverage.
BUILD = False


def generate(n):
    out = ['import "pkg/json";']
    out += [f'struct R{i}: Encode, Decode {{ value: i64; }}' for i in range(n)]
    out.append('pub fn main() void ! Error {')
    for i in range(n):
        out += [f'    let list{i} = try json.decode[List[R{i}]](r#"[{{"value":1}}]"#.as_bytes(), .{{}});',
                f'    _ = try json.encode(list{i}, .{{}});',
                f'    let tuple{i} = try json.decode[(R{i}, bool)](r#"[{{"value":2}},true]"#.as_bytes(), .{{}});',
                f'    _ = try json.encode(tuple{i}, .{{}});']
    out += ['}', '']
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))