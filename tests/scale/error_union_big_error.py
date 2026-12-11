"""Success through an error union with a large error, run time (spec 9.1):
returning and unwrapping a success value costs no more when the error type
is large.

Spec 9.1 fixes this cost: the success path of `T ! E` costs no more than
an ordinary return, and the size of the error type must not make it
dearer, so an implementation may store an error that is not plain out of
line. n counts the successful calls of a function returning
`u32 ! BigError`, each unwrapped by `try` in a caller that also returns
`! BigError`. BigError is not plain and holds 24 `str` fields, an optional
string, a `List` and an enum with payloads. RUN: the program is built and
run, and its time stays within the runner's BASELINE_RATIO of
baseline(n), the same loop over a function returning `u32 ! SmallError`,
whose error is one `str`. An implementation whose success path builds,
clears or copies the whole error inline does work proportional to the
error's size on every call, several times what the loop itself costs.
The error is raised only when the program gets arguments, which the runner
never passes, so no compiler can drop the error path.
"""

import sys

SIZES = (16000000, 128000000)
RUN = True
STR_FIELDS = 24


def _program(n, decls, make):
    return "\n".join([
        'import "std/fmt";',
        'import "std/io";',
        'import "std/os";',
        "",
    ] + decls + [
        "",
        f"fn step(i: u64, stop: u64) u32 ! {make[0]} {{",
        f"    if (i == stop) {{ fail {make[1]}; }}",
        "    return (i & 7) as u32;",
        "}",
        "",
        f"fn total(n: u64, stop: u64) u64 ! {make[0]} {{",
        "    var t: u64 = 0;",
        "    for (i in 0..n) {",
        "        t += try step(i, stop) as u64;",
        "    }",
        "    return t;",
        "}",
        "",
        "pub fn main() {",
        "    let args = os.args() catch List[str].new();",
        "    let stop: u64 = if (args.len() > 1) 0 else u64.MAX;",
        f"    let t = total({n}, stop) catch (e) {{",
        '        io.print("failed: {}\\n", e);',
        "        return;",
        "    };",
        '    io.print("{}\\n", t);',
        "}",
        "",
    ])


def generate(n):
    fields = [f"    s{k}: str;" for k in range(STR_FIELDS)]
    inits = ", ".join(f's{k} = fmt.str("s{k} {{}}", i)' for k in range(STR_FIELDS))
    decls = [
        "enum Cause: Format {",
        "    Io { path: str; code: i32; }",
        "    Parse { line: u32; text: str; }",
        "    Unknown;",
        "}",
        "",
        "struct BigError: Format {",
    ] + fields + [
        "    hint: ?str;",
        "    notes: List[str];",
        "    cause: Cause;",
        "}",
        "",
        "fn big(i: u64) BigError {",
        "    var notes = List[str].new();",
        '    notes.push(fmt.str("note {}", i));',
        f"    return BigError{{ {inits}, hint = null, notes = notes,",
        '                      cause = .Parse{ line = 1, text = fmt.str("{}", i) } };',
        "}",
    ]
    return _program(n, decls, ("BigError", "big(i)"))


def baseline(n):
    decls = [
        "struct SmallError: Format { msg: str; }",
        "",
        "fn small(i: u64) SmallError {",
        '    return SmallError{ msg = fmt.str("failed at {}", i) };',
        "}",
    ]
    return _program(n, decls, ("SmallError", "small(i)"))


if __name__ == "__main__":
    if len(sys.argv) > 2 and sys.argv[2] == "baseline":
        sys.stdout.write(baseline(int(sys.argv[1])))
    else:
        sys.stdout.write(generate(int(sys.argv[1])))
