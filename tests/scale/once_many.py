"""`once let` chains read by pure code (spec 4.6, 14.1): n `once let`s, each computed from the previous one.

Study section 2, row "`pure` checking". Pure code may read a `once let`
only when its initializer is pure (4.6), and each initializer here reads
the `once let` before it, so whether the last one is pure depends on the
whole chain. Each declaration's purity must be decided once and
remembered, not recomputed through the chain at every read. n is the
number of `once let`s.
"""

SIZES = (1000, 16000)
BUILD = True


def generate(n):
    out = ["once let O0: i64 = 1;"]
    for i in range(1, n):
        out.append(f"once let O{i}: i64 = O{i-1} +% 1;")
    out += [
        "",
        f"pure fn last() i64 {{ return O{n-1}; }}",
        "",
        "pub fn main() { kprint(\"{}\\n\", last()); }",
        "",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
