"""Explicit error-boundary construction (spec 9.2/9.3): n wrappers and calls.

Each source error type has an ordinary named variant in Big. Every boundary
uses an explicit catch/fail constructor; no implicit conversion search is
performed. Measures name lookup and construction/report handling as n grows.
"""
SIZES = (1000, 16000)


def generate(n):
    out = []
    for i in range(n):
        out.append(f"enum E{i} {{ X; }}")
        out.append(f"fn g{i}(x: i64) i64 ! E{i} {{ if (x < 0) {{ fail .X; }} return x; }}")
    out += ["", "enum Big {"]
    for i in range(n):
        out.append(f"    V{i} {{ cause: E{i}; }}")
    out += ["}", "", "fn run(x: i64) i64 ! Big {", "    var t: i64 = 0;"]
    for i in range(n):
        out.append(f"    t +%= g{i}(x) catch (e) fail Big.V{i}{{ cause = e }};")
    out += ["    return t;", "}", "", "pub fn main() {", "    _ = run(1);", "}", ""]
    return "\n".join(out)


if __name__ == "__main__":
    import sys
    sys.stdout.write(generate(int(sys.argv[1])))
