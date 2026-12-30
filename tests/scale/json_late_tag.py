"""Nested late-tag JSON decoding is linear in input (std.md 9.3).

n counts Node objects in one recursive tagged value. Each discriminator is
last, so a decoder which probes each nested subtree afresh does quadratic
work. Input construction and checking the decoded chain are iterative and
linear; no private token/index details are asserted. The cap admits the
4,000-node case (4,001 objects including Leaf).
"""

SIZES = (1000, 1000)
RUN = True


def generate(n):
    if n > 4095:
        raise ValueError("late-tag chain exceeds pkg/json's 4096 object depth cap")
    return "\n".join([
        'import "pkg/json";',
        '@tag("t")',
        'enum E: Decode { Node { child: E; } Leaf; }',
        'pub fn main() void ! Error {',
        f'    let n: usize = {n};',
        '    var text = StringBuilder.new();',
        '    for (i in 0..n) { _ = i; text.push_str(r#"{"child":"#); }',
        '    text.push_str(r#"{"t":"Leaf"}"#);',
        '    for (i in 0..n) { _ = i; text.push_str(r#","t":"Node"}"#); }',
        '    let source = text.to_str();',
        '    var cursor = try json.decode[E](source.as_bytes(), .{ max_depth = 4096 });',
        '    var count: usize = 0;',
        '    while (true) {',
        '        match (cursor) {',
        '            Node(p) => { count += 1; cursor = p.child; },',
        '            Leaf => break,',
        '        }',
        '    }',
        '    assert(count == n);',
        '}', '',
    ])


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1]) if len(sys.argv) > 1 else SIZES[0]))
