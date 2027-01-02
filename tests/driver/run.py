#!/usr/bin/env python3
"""Tests what the compiler driver promises beyond what a conformance test
can say (docs/test-contract.md section 1). "Diagnostics": the source range
of a diagnostic, its survival through the build cache, and tool failures
reported as JSON. "Debugging and profiling": the lines, symbols, frame
pointers, columns and --opt=debug variables of a built program, examined
with gdb, nm, objdump, llvm-dwarfdump and llvm-symbolizer (the newest
installed, versioned or not); a case skips when a tool it needs is not
installed. "--opt=<level>": builds at levels 2 and 3 behave as the default
build, checks included, keep their BunnyHopper symbols, are keyed apart in the
cache, and an unknown level is a usage error. "Reachable code": a build
generates the functions the program reaches and not those it does not,
and a cached build follows edits that change what is reached.

    python3 tests/driver/run.py [--compiler PATH] [--verbose]

Each case runs the compiler on a source of this directory, copied into a
temporary directory that is the compiler's working directory, so `file` is
the relative path given on the command line. In every run, each line of
standard error must be a JSON object, and any range must be well formed
(the conformance runner's own check). Messages are never tested.

The debugging cases find the lines they use by `// @<marker>` comments in
their sources. gdb may print a `char` as its code point or as a character
literal; either is accepted. A name cut for length is its first 240 bytes,
`#` and a hash.

A range expectation names the text the diagnostic covers; it must occur
exactly once on its line, and the expected `col` and `end_col` are its
1-based byte offsets there, so a line with non-ASCII text before it tests
that columns count bytes.
"""

import argparse
import ast
import importlib.util
import json
import os
import platform
import re
import shutil
import sys
import tempfile

sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))


def _load_conformance_runner():
    spec = importlib.util.spec_from_file_location(
        "bhop_conformance_run", os.path.join(ROOT, "tests", "run.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


conf = _load_conformance_runner()
TIMEOUT = conf.COMPILE_TIMEOUT

# (severity, slug, line, covered text) of every diagnostic of ranges.bhop.
RANGES = [
    ("error", "undefined-name", 5, "frobnicate"),
    ("error", "type-mismatch", 6, "true && false"),
    # After "äö € ok" on the same line: bytes and characters differ by 4.
    ("error", "undefined-name", 7, "undeclared_thing"),
]


class Failure(Exception):
    pass


def run_bhopc(compiler, args, cwd):
    """Runs bhopc; returns (status, stderr text, JSON records). Fails unless
    every line of standard error is a JSON object with a valid range."""
    status, _, err, timed_out = conf.run_process(compiler + args, TIMEOUT,
                                                 cwd=cwd)
    if timed_out:
        raise Failure("bhopc %s did not finish in %d seconds"
                      % (" ".join(args), TIMEOUT))
    text = err.decode("utf-8", errors="replace")
    records, lines = [], {}
    for raw in text.splitlines():
        try:
            d = json.loads(raw)
        except ValueError:
            d = None
        if not isinstance(d, dict):
            raise Failure("bhopc %s (%s) wrote a line of standard error that "
                          "is not a JSON object: %r"
                          % (" ".join(args), conf.describe_status(status),
                             raw[:160]))
        problem = conf.range_problem(d, cwd, lines)
        if problem:
            raise Failure("bhopc reported %s" % problem)
        records.append(d)
    return status, err, records


def copy_source(name, tmp):
    shutil.copy(os.path.join(HERE, name), os.path.join(tmp, name))
    return name


def expected_range(path, line, covered):
    with open(path, "rb") as f:
        text = f.read().split(b"\n")[line - 1]
    needle = covered.encode()
    at = text.find(needle)
    if at < 0 or text.find(needle, at + 1) >= 0:
        raise Failure("test error: %r does not occur exactly once on line %d "
                      "of %s" % (covered, line, path))
    return at + 1, at + 1 + len(needle)


def check_ranges(records, name, tmp):
    """The diagnostics are exactly RANGES, each with its exact range."""
    problems = []
    seen = {}
    for d in records:
        key = (d.get("severity"), d.get("slug"), d.get("line"))
        seen.setdefault(key, []).append(d)
    for sev, slug, line, covered in RANGES:
        found = seen.pop((sev, slug, line), [])
        if len(found) != 1:
            problems.append("%s %s[%s] on line %d, expected once"
                            % ("missing" if not found else "repeated",
                               sev, slug, line))
            continue
        d = found[0]
        col, end_col = expected_range(os.path.join(tmp, name), line, covered)
        want = (name, line, col, line, end_col)
        got = (d.get("file"), d.get("line"), d.get("col"), d.get("end_line"),
               d.get("end_col"))
        if got != want:
            problems.append(
                "%s[%s] on line %d should cover %r as file, line, col, "
                "end_line, end_col = %r, got %r"
                % (sev, slug, line, covered, want, got))
    for (sev, slug, line) in sorted(seen, key=str):
        problems.append("unexpected %s[%s] on line %s" % (sev, slug, line))
    if problems:
        raise Failure("; ".join(problems))


def case_ranges(compiler, tmp):
    name = copy_source("ranges.bhop", tmp)
    status, _, records = run_bhopc(
        compiler, ["check", name, "--diagnostics=json"], tmp)
    check_ranges(records, name, tmp)
    if status != 1:
        raise Failure("expected exit status 1, got %s"
                      % conf.describe_status(status))


def case_ranges_cached(compiler, tmp):
    """A run whose results come from the cache reports the same bytes."""
    name = copy_source("ranges.bhop", tmp)
    args = ["check", name, "--diagnostics=json", "--cache=cache"]
    first = run_bhopc(compiler, args + ["--build-log=first.log"], tmp)
    check_ranges(first[2], name, tmp)
    second = run_bhopc(compiler, args + ["--build-log=second.log"], tmp)
    with open(os.path.join(tmp, "second.log"), encoding="utf-8") as f:
        for raw in f:
            event = json.loads(raw) if raw.strip() else {}
            if event.get("event") == "check" and event.get("module") == ".":
                raise Failure("the second run checked %s again, so the cache "
                              "was not used (test-contract 7.3 rule 3)"
                              % event.get("decl"))
    if second[0] != first[0]:
        raise Failure("exit status %d, then %d from the cache"
                      % (first[0], second[0]))
    if second[1] != first[1]:
        raise Failure("standard error differs from the cache: first %r, "
                      "then %r" % (first[1].decode(errors="replace"),
                                   second[1].decode(errors="replace")))


def one_fatal(records, status, slug):
    if status != 2:
        raise Failure("expected exit status 2, got %s"
                      % conf.describe_status(status))
    shown = ["%s[%s]" % (d.get("severity"), d.get("slug")) for d in records]
    if len(records) != 1 or records[0].get("severity") != "fatal" \
            or records[0].get("slug") != slug:
        raise Failure("expected exactly one fatal[%s] record, got %s"
                      % (slug, ", ".join(shown) or "none"))
    if not isinstance(records[0].get("message"), str):
        raise Failure("fatal[%s] has no message string" % slug)
    return records[0]


def case_missing_input(compiler, tmp):
    path = os.path.join("no-such-dir", "missing.bhop")
    status, _, records = run_bhopc(
        compiler, ["check", path, "--diagnostics=json"], tmp)
    d = one_fatal(records, status, "cannot-read")
    if d.get("file") != path:
        raise Failure("fatal[cannot-read] should have file %r (its path), "
                      "got %r" % (path, d.get("file")))


def case_missing_cc(compiler, tmp):
    source = copy_source("lexical-forward.bhop", tmp)
    with environ_set(CC="bhop-test-missing-cc"):
        status, _, records = run_bhopc(
            compiler, ["build", source, "-o", "prog", "--diagnostics=json"], tmp)
    msg = one_fatal(records, status, "c-compiler-failed")["message"]
    if "bhop-test-missing-cc" not in msg or "PATH" not in msg:
        raise Failure("missing tool diagnostic: %r" % msg)


def case_unknown_option(compiler, tmp):
    name = copy_source("ranges.bhop", tmp)
    status, _, records = run_bhopc(
        compiler, ["check", name, "--diagnostics=json", "--no-such-option"],
        tmp)
    one_fatal(records, status, "usage")


def case_runtime_notices(compiler, tmp):
    standalone = os.path.join(tmp, os.path.basename(compiler[-1]))
    shutil.copy2(compiler[-1], standalone)
    command = compiler[:-1] + [standalone]
    status, out, err, timed_out = conf.run_process(
        command + ["runtime-notices"], TIMEOUT, cwd=tmp)
    if timed_out or status != 0 or err:
        raise Failure("standalone runtime-notices failed: %s %r" % (status, err))
    for name in ("COPYRIGHT", "LICENSE", "CONTRIBUTORS", "LICENSE-MIT", "LICENSE-APACHE",
                 "runtime/LICENSE-EXCEPTION", "runtime/LICENSE-UNICODE",
                 "pkg/quant/LICENSE-GGML"):
        with open(os.path.join(ROOT, name), "rb") as f:
            if f.read() not in out:
                raise Failure("runtime-notices omitted the full contents of " + name)
    status, _, records = run_bhopc(
        command, ["runtime-notices", "unexpected", "--diagnostics=json"], tmp)
    one_fatal(records, status, "usage")


def case_version(compiler, tmp):
    status, out, err, timed_out = conf.run_process(
        compiler + ["--version"], TIMEOUT, cwd=tmp)
    if timed_out or status != 0 or err:
        raise Failure("bhopc --version failed: %s %r" % (status, err))
    text = out.decode("utf-8", errors="replace")
    # One line: the program name and the version, which is the commit
    # the compiler was built from (`git describe`), or `unknown`.
    if not re.fullmatch(r"bhopc [0-9A-Za-z][0-9A-Za-z._+/-]*\n", text):
        raise Failure("bhopc --version should print one line, "
                      "'bhopc <version>', got %r" % text)
    status, _, records = run_bhopc(
        compiler, ["--version", "unexpected", "--diagnostics=json"], tmp)
    one_fatal(records, status, "usage")


def case_not_implemented(compiler, tmp):
    name = copy_source("not-implemented.bhop", tmp)
    status, _, records = run_bhopc(
        compiler, ["check", name, "--diagnostics=json"], tmp)
    d = one_fatal(records, status, "not-implemented")
    # The construct: exporting a generic function.
    got = (d.get("file"), d.get("line"))
    if got != (name, 5) or type(d.get("col")) is not int:
        raise Failure("fatal[not-implemented] should be located at %s line 5 "
                      "with a col, got file, line, col = %r"
                      % (name, got + (d.get("col"),)))


# --------------------------------------------------------------------------
# Debugging and profiling (test-contract 1): built programs are examined with
# gdb, nm and objdump. A case skips when a tool it needs is not installed.

class Skip(Exception):
    pass


def need(*tools):
    for tool in tools:
        if shutil.which(tool) is None:
            raise Skip("%s is not installed" % tool)


# Stage 0 owns C emission and separate compilation. Without --c-compiler,
# run every case against the selected binary, as for single-driver testing.
C_COMPILER = None


def build(compiler, tmp, target, out, extra=()):
    """Builds `target` (relative to tmp) to tmp/out; fails unless it builds."""
    if C_COMPILER and ("--backend=c" in extra or "--emit-c" in extra):
        compiler = C_COMPILER
    args = ["build", target, "-o", out] + list(extra)
    status, _, err, timed_out = conf.run_process(compiler + args, TIMEOUT,
                                                 cwd=tmp)
    if timed_out:
        raise Failure("bhopc %s did not finish in %d seconds"
                      % (" ".join(args), TIMEOUT))
    if status != 0:
        raise Failure("bhopc %s: %s: %s"
                      % (" ".join(args), conf.describe_status(status),
                         err.decode(errors="replace").strip()[:400]))
    return os.path.join(tmp, out)


def tool_output(cmd, cwd):
    status, out, err, timed_out = conf.run_process(cmd, TIMEOUT, cwd=cwd)
    if timed_out:
        raise Failure("%s did not finish in %d seconds" % (cmd[0], TIMEOUT))
    return status, out.decode(errors="replace"), err.decode(errors="replace")


def gdb(exe, commands, cwd):
    """Runs gdb in batch mode on exe with commands; returns its output,
    standard output and error together."""
    cmd = ["gdb", "-q", "-batch", "-nx", "-iex", "set debuginfod enabled off",
           "-iex", "set pagination off", "-iex", "set width 0"]
    for c in commands:
        cmd += ["-ex", c]
    _, out, err = tool_output(cmd + [exe], cwd)
    return out + err


def marker_line(path, tag):
    """The line of `path` holding the comment `// @<tag>`."""
    found = []
    with open(path, encoding="utf-8") as f:
        for n, text in enumerate(f, 1):
            if re.search(r"//\s*@%s\s*$" % re.escape(tag), text):
                found.append(n)
    if len(found) != 1:
        raise Failure("test error: marker @%s occurs %d times in %s"
                      % (tag, len(found), path))
    return found[0]


FRAME = re.compile(r"^#(\d+)\s+(?:0x[0-9a-fA-F]+ in )?(\S+) \(.*\) at (\S+):(\d+)\s*$")


def frames(text):
    """(name, file basename, line) of each backtrace frame that has a file."""
    out = []
    for raw in text.splitlines():
        m = FRAME.match(raw.strip())
        if m:
            out.append((m.group(2), os.path.basename(m.group(3)),
                        int(m.group(4))))
    return out


def section(text, start, end):
    """The text between the echoed markers `start` and `end`."""
    a = text.find(start)
    b = text.find(end, a + 1) if a >= 0 else -1
    if a < 0 or b < 0:
        raise Failure("gdb output is missing a section (%s); gdb said: %s"
                      % (start, text.strip()[-600:]))
    return text[a + len(start):b]


def case_debug_lines(compiler, tmp):
    """A default build stops at a .bhop line; the backtrace names each program
    frame's file, line and BunnyHopper function; the code the compiler generates
    to destroy a value of an owned struct is attributed to the line of the
    struct's declaration."""
    need("gdb")
    name = copy_source("lines.bhop", tmp)
    exe = build(compiler, tmp, name, "lines")
    src = os.path.join(tmp, name)
    stop = marker_line(src, "inner-stop")
    decl = marker_line(src, "point-decl")
    out = gdb(exe, ["break %s:%d" % (name, stop), "run",
                    "echo @@bt1\\n", "bt", "echo @@end1\\n",
                    "delete", "break %s:%d" % (name, decl), "continue",
                    "echo @@bt2\\n", "bt", "echo @@end2\\n", "kill"], tmp)
    problems = []
    got = [f for f in frames(section(out, "@@bt1", "@@end1")) if f[1] == name]
    want = [("inner", stop), ("outer", marker_line(src, "outer-call")),
            ("main", marker_line(src, "main-call"))]
    shown = ", ".join("%s at %s:%d" % f for f in got) or "none"
    if [line for _, _, line in got] != [line for _, line in want]:
        problems.append("stopped at %s:%d, the program frames of the "
                        "backtrace should be at lines %s, got: %s"
                        % (name, stop, [l for _, l in want], shown))
    else:
        for (fname, _, _), (kee, _) in zip(got, want):
            if kee not in fname:
                problems.append("backtrace frame %r should contain the "
                                "BunnyHopper name %r" % (fname, kee))
    got = [f for f in frames(section(out, "@@bt2", "@@end2")) if f[1] == name]
    if not got or got[0][2] != decl:
        problems.append("break at %s:%d (the declaration of an owned struct, "
                        "a value of which main destroys) should stop in the "
                        "generated code that destroys it, on that line, "
                        "program frames: %s"
                        % (name, decl, ", ".join("%s at %s:%d" % f for f in got)
                           or "none"))
    if problems:
        raise Failure("; ".join(problems))


def defined_symbols(exe, tmp):
    status, out, err = tool_output(["nm", "--defined-only", exe], tmp)
    if status != 0:
        raise Failure("nm failed: %s" % err.strip())
    names = set()
    for raw in out.splitlines():
        parts = raw.split(None, 2)
        if len(parts) == 3:
            name = parts[2]
            if sys.platform == "darwin" and name.startswith("_"):
                name = name[1:]
            names.add(name)
    return names


LONG_TYPE = ("ThisTypeNameIsLongOnPurposeSoThatTheSymbolOfAGenericInstanceOver"
             "ItExceedsTwoHundredFiftySixBytes" + "AndThenSomeMoreWordsToBeSure" * 6)

SYMBOLS_FILE = [
    "symbols.main",
    "symbols.work",
    "symbols.Point.dist",
    "symbols.largest[f64]",
    "symbols.wrap[symbols.Point]",
    "std/prelude.List[i32].push",
    "symbols.closures.fn#1",
    "symbols.closures.fn#2",
    # type arguments are separated by a comma without a space
    "symbols.pair[i64,str]",
    "symbols.wrap[?(i64,str)]",
    "std/prelude.Map[str,i64].insert",
]

# Prefixes of the BunnyHopper modules of symbols.bhop and symapp, and of std.
BHOP_PREFIXES = ("symbols.", "symapp.", "shapes/", "std/")

SYMBOLS_DIR = [
    "symapp.main",
    "symapp.run",
    "shapes/geo.area",
]


def case_debug_symbols(compiler, tmp):
    """Symbols spelled as in BunnyHopper, for a single-file and a directory
    target, with no space in any of them, and the cut of a long name."""
    need("nm")
    name = copy_source("symbols.bhop", tmp)
    if LONG_TYPE not in open(os.path.join(tmp, name), encoding="utf-8").read():
        raise Failure("test error: symbols.bhop does not declare LONG_TYPE")
    names = defined_symbols(build(compiler, tmp, name, "symbols"), tmp)
    shutil.copytree(os.path.join(HERE, "symapp"), os.path.join(tmp, "symapp"))
    dir_names = defined_symbols(build(compiler, tmp, "symapp", "app"), tmp)
    problems = ["no symbol %r in %s" % (s, name)
                for s in SYMBOLS_FILE if s not in names]
    problems += ["no symbol %r in symapp" % s
                 for s in SYMBOLS_DIR if s not in dir_names]
    for where, syms in ((name, names), ("symapp", dir_names)):
        spaced = sorted(s for s in syms
                        if s.startswith(BHOP_PREFIXES) and " " in s)
        if spaced:
            problems.append("%d BunnyHopper symbols in %s hold a space, such as %s"
                            % (len(spaced), where,
                               ", ".join(repr(s) for s in spaced[:3])))
    full = "symbols.wrap[symbols.%s]" % LONG_TYPE
    if full in names:
        problems.append("the %d-byte name %s... is not cut"
                        % (len(full), full[:40]))
    else:
        cut = [s for s in names if s.startswith("symbols.wrap[symbols.This")]
        good = []
        for s in cut:
            head, sep, digest = s.rpartition("#")
            if len(head.encode()) == 240 and sep and digest \
                    and full.encode().startswith(head.encode()):
                good.append(s)
        if not good:
            problems.append("the %d-byte name %s... should appear as its "
                            "first 240 bytes, `#` and a hash; "
                            "candidates: %r"
                            % (len(full), full[:40],
                               ["%s (%d bytes)" % (s, len(s)) for s in cut]))
    if problems:
        raise Failure("; ".join(problems))


def case_frame_pointers(compiler, tmp):
    """A program function of a default build sets up a frame pointer: it
    saves the old one, then sets it from the stack pointer. The C compiler
    may schedule instructions that use neither in between. The function,
    `work`, calls io.print, so it is not a leaf."""
    need("nm", "objdump")
    machine = platform.machine().lower()
    if machine in ("x86_64", "amd64"):
        # save, set, and what touches either register in between
        pattern = (r"push\s+%rbp$", r"mov\s+%rsp,\s*%rbp$",
                   r"(push|pop|call|ret|leave)\b|%[re]?(sp|bp)\b")
    elif machine in ("aarch64", "arm64"):
        pattern = (r"stp\s+x29,\s*x30,", r"(?:mov\s+x29,\s*sp|add\s+x29,\s*sp,\s*#(?:0x[0-9a-f]+|[0-9]+))$",
                   r"(bl|blr|ret)\b|\b(x29|w29|sp|wsp)\b")
    else:
        raise Skip("no frame pointer pattern for %s" % machine)
    name = copy_source("symbols.bhop", tmp)
    exe = build(compiler, tmp, name, "symbols")
    sym = "symbols.work"
    if sym not in defined_symbols(exe, tmp):
        raise Failure("no symbol %r to disassemble" % sym)
    if sys.platform == "darwin":
        cmd = [llvm_tool("llvm-objdump"), "-d", "--no-show-raw-insn",
               "--disassemble-symbols=_" + sym, exe]
    else:
        cmd = ["objdump", "-d", "--no-show-raw-insn", "--disassemble=" + sym, exe]
    status, out, err = tool_output(cmd, tmp)
    if status != 0:
        raise Failure("objdump failed: %s" % err.strip())
    insns = []
    for raw in out.splitlines():
        m = re.match(r"^\s*[0-9a-f]+:\s+(.*)$", raw)
        if m:
            insns.append(m.group(1).strip())
    if not insns:
        raise Failure("objdump shows no instructions for %s" % sym)
    def sets_up(at):
        for insn in insns[at + 1:]:
            if re.match(pattern[1], insn):
                return True
            if re.search(pattern[2], insn):
                return False
        return False

    if not any(re.match(pattern[0], insn) and sets_up(i)
               for i, insn in enumerate(insns)):
        raise Failure("%s does not set up a frame pointer (%s, then %s); "
                      "its first instructions: %s"
                      % (sym, pattern[0], pattern[1], "; ".join(insns[:8])))


def llvm_tool(base):
    """The newest installed llvm tool `base`, as `base-<version>` or `base`."""
    best = None
    for d in os.environ.get("PATH", "").split(os.pathsep):
        try:
            names = os.listdir(d or ".")
        except OSError:
            continue
        for n in names:
            m = re.match(r"^%s(?:-(\d+))?$" % re.escape(base), n)
            if m and os.access(os.path.join(d, n), os.X_OK):
                key = int(m.group(1)) if m.group(1) else -1
                if best is None or key > best[0]:
                    best = (key, os.path.join(d, n))
    if best is None and sys.platform == "darwin":
        status, out, _ = tool_output(["xcrun", "--find", base], ROOT)
        if status == 0 and os.path.isfile(out.strip()):
            return out.strip()
    if best is None:
        raise Skip("%s is not installed" % base)
    return best[1]


def bhop_rows(dwarfdump, exe, name, tmp):
    """(line, column) of each line-table row attributed to the file `name`."""
    debug_file = exe + ".dSYM" if sys.platform == "darwin" else exe
    status, out, err = tool_output([dwarfdump, "--debug-line", debug_file], tmp)
    if status != 0:
        raise Failure("%s failed: %s" % (dwarfdump, err.strip()[:400]))
    rows, files, index = [], {}, None
    for raw in out.splitlines():
        if raw.startswith("debug_line["):
            files = {}
            continue
        m = re.match(r"^file_names\[\s*(\d+)\]:", raw)
        if m:
            index = int(m.group(1))
            continue
        m = re.match(r'^\s+name:\s+"(.*)"$', raw)
        if m and index is not None:
            files[index] = os.path.basename(m.group(1))
            index = None
            continue
        m = re.match(r"^0x[0-9a-fA-F]+\s+(\d+)\s+(\d+)\s+(\d+)\s", raw)
        if m and files.get(int(m.group(3))) == name:
            rows.append((int(m.group(1)), int(m.group(2))))
    return rows


def call_sites(symbolizer, exe, tmp, caller, callees):
    """{callee: [(file, line, column)]}: where `caller` (a symbol prefix, so
    its split-out parts count) calls each callee. A call instruction is
    attributed to its own location; an inlined callee to its frame's call
    site."""
    objdump = llvm_tool("llvm-objdump") if sys.platform == "darwin" else "objdump"
    status, out, err = tool_output([objdump, "-d", "--no-show-raw-insn", exe], tmp)
    if status != 0:
        raise Failure("objdump failed: %s" % err.strip()[:400])
    addrs, calls, inside = [], {}, False
    for raw in out.splitlines():
        m = re.match(r"^[0-9a-f]+ <(.*)>:$", raw)
        if m:
            symbol = m.group(1)
            if sys.platform == "darwin" and symbol.startswith("_"):
                symbol = symbol[1:]
            inside = symbol.startswith(caller)
            continue
        m = re.match(r"^\s*([0-9a-f]+):\s+(.*)$", raw)
        if inside and m:
            addr = "0x" + m.group(1)
            addrs.append(addr)
            t = re.search(r"\b(call|bl)\w*\s+(?:0x)?[0-9a-f]+ <([^>+]+)>", m.group(2))
            if t:
                callee = t.group(2)
                if sys.platform == "darwin" and callee.startswith("_"):
                    callee = callee[1:]
                if callee in callees:
                    calls[addr] = callee
    if not addrs:
        raise Failure("objdump shows no instructions for %s" % caller)
    status, out, err = tool_output([symbolizer, "--inlining", "--functions",
                                    "--no-demangle", "-e", exe] + addrs, tmp)
    if status != 0:
        raise Failure("%s failed: %s" % (symbolizer, err.strip()[:400]))
    # One block per address, frames innermost first, each a function name
    # line and a file:line:column line.
    sites = {c: [] for c in callees}
    blocks = out.strip().split("\n\n")
    if len(blocks) != len(addrs):
        raise Failure("%s gave %d answers for %d addresses"
                      % (symbolizer, len(blocks), len(addrs)))
    for addr, block in zip(addrs, blocks):
        lines = block.strip().splitlines()
        chain = []
        for fn, loc in zip(lines[0::2], lines[1::2]):
            m = re.match(r"^(.*):(\d+):(\d+)", loc)
            if m:
                chain.append((fn.strip(), (os.path.basename(m.group(1)),
                                           int(m.group(2)), int(m.group(3)))))
            else:
                chain.append((fn.strip(), None))
        if addr in calls and chain and chain[0][0].startswith(caller):
            sites[calls[addr]].append(chain[0][1])
        for (inner, _), (outer, loc) in zip(chain, chain[1:]):
            if inner in callees and outer.startswith(caller):
                sites[inner].append(loc)
    return sites


def case_debug_columns(compiler, tmp):
    """The line table gives .bhop columns: every row of the program's file has
    column 0 or a column on its line, and each call of `first`, `second` and
    the method `Acc.take`, called or inlined, is attributed to the byte
    column where its call expression starts. Both a default and an
    --opt=debug build."""
    need("objdump")
    symbolizer = llvm_tool("llvm-symbolizer")
    dwarfdump = llvm_tool("llvm-dwarfdump")
    name = copy_source("debug-columns.bhop", tmp)
    src = os.path.join(tmp, name)
    with open(src, "rb") as f:
        lengths = [len(t) for t in f.read().split(b"\n")]
    two, method = marker_line(src, "two-calls"), marker_line(src, "method-call")
    # callee symbol -> the (line, start of the call expression) of each call
    want = {}
    for sym, line, text in [("first", two, "first("), ("second", two, "second("),
                            ("first", method, "first("),
                            ("Acc.take", method, "acc.take(")]:
        col = expected_range(src, line, text)[0]
        want.setdefault("debug-columns." + sym, set()).add((name, line, col))
    problems = []
    for out, extra in (("columns", []), ("columns-debug", ["--opt=debug"])):
        exe = build(compiler, tmp, name, out, extra)
        what = "--opt=debug build" if extra else "default build"
        bad = sorted(set((line, col)
                         for line, col in bhop_rows(dwarfdump, exe, name, tmp)
                         if line != 0 and col != 0
                         and (line > len(lengths) or col > lengths[line - 1] + 1)))
        if bad:
            problems.append("%s: line-table rows of %s with a column off their "
                            "line (line:column): %s"
                            % (what, name, ", ".join("%d:%d" % r for r in bad[:8])))
        sites = call_sites(symbolizer, exe, tmp, "debug-columns.main", want)
        for sym in sorted(want):
            got = set(sites[sym])
            if got != want[sym]:
                problems.append(
                    "%s: the calls of %s should be attributed to %s, got %s"
                    % (what, sym, " and ".join("%s:%d:%d" % w
                                               for w in sorted(want[sym])),
                       ", ".join("%s:%d:%d" % g if g else "no location"
                                 for g in sorted(got, key=str)) or "none"))
    if problems:
        raise Failure("; ".join(problems))


# (name, check) of each binding printed at the line marked @inner of
# locals.bhop, the first time it is reached, then at @after-late.
CHAR_K = lambda v: v.split()[0] == "107" or "'k'" in v
AT_INNER = [
    ("count", "-7"), ("flag", "true"), ("letter", CHAR_K), ("ratio", 2.5),
    ("small", "200"), ("total", "-42"), ("off", "false"),
    ("shadow", "77"), ("k", "0"), ("val", "5"),
]
AT_AFTER_LATE = [("late", "414"), ("shadow", "1"), ("total", "207")]


def value_problem(var, shown, want):
    if callable(want):
        ok = bool(shown) and want(shown)
        what = getattr(want, "what", "the char 'k' (code point 107)")
    elif isinstance(want, float):
        try:
            ok = float(shown.split()[0]) == want
        except (ValueError, IndexError):
            ok = False
        what = repr(want)
    else:
        ok = shown.split()[:1] == [want]
        what = want
    if ok:
        return None
    return "%s should print %s, gdb said %r" % (var, what, shown)


def debug_values(exe, src, name, tmp, stops):
    """Problems of the values gdb prints at each (marker, bindings) stop, in
    order; each marker is reached in that order, the first one first."""
    commands = []
    for marker, _ in stops:
        commands.append("tbreak %s:%d" % (name, marker_line(src, marker)))
    commands.append("run")
    for i, (marker, bindings) in enumerate(stops):
        if i:
            commands.append("continue")
        for var, _ in bindings:
            commands += ["echo @@%s.%s\\n" % (marker, var), "print " + var]
        commands.append("echo @@%s.end\\n" % marker)
    commands.append("kill")
    out = gdb(exe, commands, tmp)
    problems = []
    for marker, bindings in stops:
        names = [v for v, _ in bindings] + ["end"]
        for (var, want), nxt in zip(bindings, names[1:]):
            text = section(out, "@@%s.%s\n" % (marker, var),
                           "@@%s.%s\n" % (marker, nxt))
            m = re.search(r"^\$\d+ = (.*)$", text, re.M)
            if not m:
                problems.append("at @%s, gdb has no variable %s: %r"
                                % (marker, var, text.strip()[:200]))
                continue
            p = value_problem("at @%s, %s" % (marker, var),
                              m.group(1).strip(), want)
            if p:
                problems.append(p)
    return problems


def run_exe(exe, tmp):
    status, out, err, timed_out = conf.run_process([exe], conf.RUN_TIMEOUT,
                                                   cwd=tmp)
    if timed_out:
        raise Failure("%s did not finish" % exe)
    return status, out, err


def case_opt_debug(compiler, tmp):
    """--opt=debug shows each binding under its BunnyHopper name with its value,
    and the program does what the default build does."""
    need("gdb")
    name = copy_source("locals.bhop", tmp)
    opt = build(compiler, tmp, name, "locals-opt")
    dbg = build(compiler, tmp, name, "locals-debug", ["--opt=debug"])
    a, b = run_exe(opt, tmp), run_exe(dbg, tmp)
    if a != b:
        raise Failure("--opt=debug changed what the program does: status, "
                      "stdout, stderr %r, then %r" % (a, b))
    problems = debug_values(dbg, os.path.join(tmp, name), name, tmp,
                            [("inner", AT_INNER),
                             ("after-late", AT_AFTER_LATE)])
    if problems:
        raise Failure("; ".join(problems))


def any_value(shown):
    """Accepts whatever gdb prints: the binding only has to exist, as one of
    a type whose printing the contract leaves open (a List, str or
    shared handle)."""
    return True


any_value.what = "some value"

# The stops of locals-names.bhop, run with no arguments.
AT_MEMBERS = [
    ("count", "6"), ("v", "7"), ("u", "14"), ("tag", "3"), ("err", "7"),
    ("value", "3"), ("error", "9"), ("has", "-1"), ("len", "2"),
    ("ptr", "114"), ("next", "11"), ("p", "11"), ("s", "12"), ("e", "13"),
    ("data", any_value),
]
AT_COUNTS = [("i", "0"), ("len", "3"), ("cap", "5"), ("total", "0"),
             ("hits", any_value), ("next", any_value), ("c", any_value)]
AT_LINKED = [("i", "1"), ("hits", "9"), ("cap", "50"), ("total", "30"),
             ("next", any_value), ("seen", any_value), ("node", any_value)]
AT_LABEL = [("i", "2"), ("len", "7"), ("total", "39"), ("label", any_value),
            ("text", any_value)]


def same_type_problem(exe, src, name, tmp, marker, var, like):
    """At the marker, the debugger variable `var` should be the binding of
    that name in scope there, which has the BunnyHopper type of the binding
    `like`: two variables of one BunnyHopper type have one debugger type, so
    gdb's `whatis` of the two should agree. A binding of the same name in
    a sibling arm, of another type, does not."""
    out = gdb(exe, ["tbreak %s:%d" % (name, marker_line(src, marker)), "run",
                    "echo @@a\\n", "whatis " + var,
                    "echo @@b\\n", "whatis " + like,
                    "echo @@end\\n", "kill"], tmp)
    shown = []
    for start, end in (("@@a\n", "@@b\n"), ("@@b\n", "@@end\n")):
        m = re.search(r"^type = (.*)$", section(out, start, end), re.M)
        shown.append(m.group(1).strip() if m else None)
    if shown[0] is None or shown[1] is None or shown[0] != shown[1]:
        return ("at @%s, %s should be a variable of the type of %s, gdb's "
                "whatis said %r and %r" % (marker, var, like, shown[0],
                                           shown[1]))
    return None


def case_opt_debug_names(compiler, tmp):
    """--opt=debug shows bindings under their BunnyHopper names when the names
    are ones generated code uses too (`v`, `tag`, `err`, `len`, ...), and
    when one name is bound in several arms of a match, to an owned and a
    counted value of two types, to an owned value in one arm and an integer in another,
    or to integers of two types, with each arm able to leave early."""
    need("gdb")
    name = copy_source("locals-names.bhop", tmp)
    opt = build(compiler, tmp, name, "names-opt")
    dbg = build(compiler, tmp, name, "names-debug", ["--opt=debug"])
    a, b = run_exe(opt, tmp), run_exe(dbg, tmp)
    if a != b:
        raise Failure("--opt=debug changed what the program does: status, "
                      "stdout, stderr %r, then %r" % (a, b))
    if a[1] != b"205 46\n":
        raise Failure("test error: locals-names.bhop printed %r, not the "
                      "values the stops expect" % a[1])
    problems = debug_values(dbg, os.path.join(tmp, name), name, tmp,
                            [("members", AT_MEMBERS),
                             ("counts", AT_COUNTS),
                             ("linked", AT_LINKED),
                             ("label", AT_LABEL)])
    p = same_type_problem(dbg, os.path.join(tmp, name), name, tmp,
                          "linked", "next", "node")
    if p:
        problems.append(p)
    if problems:
        raise Failure("; ".join(problems))


def case_opt_debug_cached(compiler, tmp):
    """--opt=debug is part of a cached build's key, in either order: a cached
    build is byte for byte the build with an empty cache (7.4)."""
    need("gdb")
    name = copy_source("locals.bhop", tmp)

    def built(*extra):
        with open(build(compiler, tmp, name, "locals", extra), "rb") as f:
            return f.read()

    plain = built("--cache=cache-plain")
    debug = built("--opt=debug", "--cache=cache-debug")
    if plain == debug:
        raise Failure("--opt=debug builds the same executable as a default "
                      "build")
    problems = []
    for cache, order in (("cache-a", ([], ["--opt=debug"])),
                         ("cache-b", (["--opt=debug"], []))):
        for extra in order:
            got = built(*(extra + ["--cache=" + cache]))
            want = debug if extra else plain
            if got != want:
                problems.append(
                    "the %s build with %s, after %s build, is not the build "
                    "with an empty cache (%s)"
                    % ("--opt=debug" if extra else "default", cache,
                       "a default" if extra else "an --opt=debug",
                       "it is the default build" if got == plain else
                       "it is the --opt=debug build" if got == debug else
                       "it differs from both"))
            if extra and cache == "cache-a":
                # Built after a default build: unoptimized, variables there.
                problems += debug_values(os.path.join(tmp, "locals"),
                                         os.path.join(tmp, name), name, tmp,
                                         [("after-late", AT_AFTER_LATE)])
    if problems:
        raise Failure("; ".join(problems))


# --------------------------------------------------------------------------
# Optimization levels (test-contract 1, --opt=<level>): a level changes how
# fast the program runs, never what it does, removes no check (spec 14),
# and is part of what a cached build is keyed by.

LEVELS = "levels.bhop"
CHECK_DECL = "const CHECK: i64 = 0;"

# What levels.bhop does for each value of its CHECK: (status, stdout, None)
# for a normal exit, or (101, b"", (kind, marker)) for a panic at the line
# of `// @<marker>`.
LEVEL_RUNS = {
    0: (17, b"6171 261\nPoint{ x = 0, y = 10 } true\n3.0 21 9 true\n",
        None),
    1: (101, b"", ("assert-failed", "assert")),
    2: (101, b"", ("assert-failed", "entry")),
    3: (101, b"", ("assert-failed", "result")),
    4: (101, b"", ("integer-overflow", "overflow")),
}

# The functions of levels.bhop, by the symbols the Symbols bullet gives them.
LEVEL_SYMBOLS = ["levels.main", "levels.work", "levels.collatz",
                 "levels.mean", "levels.halve", "levels.nth", "levels.grows",
                 "levels.Point.dist2"]


def write_levels(tmp, check):
    """Writes levels.bhop to tmp with CHECK set to `check`; returns its name."""
    with open(os.path.join(HERE, LEVELS), encoding="utf-8") as f:
        text = f.read()
    if text.count(CHECK_DECL) != 1:
        raise Failure("test error: %s does not declare %r once"
                      % (LEVELS, CHECK_DECL))
    text = text.replace(CHECK_DECL, CHECK_DECL.replace("0", str(check)))
    with open(os.path.join(tmp, LEVELS), "w", encoding="utf-8") as f:
        f.write(text)
    return LEVELS


def level_problems(exe, tmp, what, check):
    """How levels.bhop, built with CHECK = `check` as `what`, does other than
    LEVEL_RUNS says."""
    status, stdout, panic = LEVEL_RUNS[check]
    got, out, err, timed_out = conf.run_process([exe], conf.RUN_TIMEOUT,
                                                cwd=tmp)
    run = "%s with CHECK = %d" % (what, check)
    if timed_out:
        return ["%s did not finish" % run]
    problems = []
    if got != status:
        problems.append("%s: expected exit status %d, got %s"
                        % (run, status, conf.describe_status(got)))
    if out != stdout:
        problems.append(conf.first_difference("%s: stdout" % run,
                                              stdout, out))
    if panic is None:
        if err:
            problems.append("%s: expected nothing on stderr, got %r"
                            % (run, err.decode(errors="replace")[:300]))
        return problems
    kind, marker = panic
    line = marker_line(os.path.join(tmp, LEVELS), marker)
    found = conf.panic_lines(err)
    if found is None:
        problems.append("%s: expected panic[%s] at %s:%d, but there is no "
                        "panic report; stderr: %r"
                        % (run, kind, LEVELS, line,
                           err.decode(errors="replace")[:300]))
        return problems
    got_kind, got_file, got_line = found
    if (got_kind, got_file and os.path.basename(got_file), got_line) \
            != (kind, LEVELS, line):
        problems.append("%s: expected panic[%s] at %s:%d, got panic[%s] at "
                        "%s:%s" % (run, kind, LEVELS, line, got_kind,
                                   got_file, got_line))
    before = conf.stderr_before_panic(err)
    if before:
        problems.append("%s: unexpected stderr before the panic: %r"
                        % (run, before.decode(errors="replace")[:300]))
    return problems


def case_opt_levels_behave(compiler, tmp):
    """--opt=2 and --opt=3 builds do what the default build does: the same
    output and exit status, and each failing assert and the overflow
    check still panic, with their kind, at their line, though the
    optimizer can see that they fail."""
    problems = []
    for check in sorted(LEVEL_RUNS):
        name = write_levels(tmp, check)
        for what, extra in (("the default build", []),
                            ("the --opt=2 build", ["--opt=2"]),
                            ("the --opt=3 build", ["--opt=3"])):
            try:
                exe = build(compiler, tmp, name, "levels", extra)
            except Failure as e:
                problems.append(str(e).split("\n")[0])
                continue
            problems += level_problems(exe, tmp, what, check)
    if problems:
        raise Failure("; ".join(problems))


def embedded_ptx_module(image, name):
    marker = f".entry bhop_{name}(".encode()
    entry = image.find(marker)
    if entry < 0:
        raise Failure(f"missing PTX entry {name}")
    start = image.rfind(b".version ", 0, entry)
    end = image.find(b"\0", entry)
    if start < 0 or end < 0:
        raise Failure(f"incomplete PTX module for {name}")
    return image[start:end]


def case_extern_packed(compiler, tmp):
    src = os.path.join(tmp, "packed")
    shutil.copytree(os.path.join(ROOT, "tests", "driver", "extern-packed"), src)
    manifest = os.path.join(src, "bhop.manifest")
    os.rename(os.path.join(src, "unpack_q4.ptx"), os.path.join(src, "quant.ptx"))
    targets = ["cpu", "ptx", "metal"]
    if all(shutil.which(t) for t in ("spirv-as", "spirv-link", "spirv-opt", "spirv-val")):
        targets.append("vulkan")
    for target in targets:
        with open(manifest, "w", encoding="utf-8") as f:
            f.write("package packed 0.1.0\nsrc host.c\n")
            if target != "cpu":
                f.write(f"kernel {target} expand\n")
            if target == "ptx":
                f.write("kernel-lib ptx fallback.ptx unpack_q4\n"
                        "kernel-lib ptx:sm_80 quant.ptx unpack_q4\n"
                        "kernel-lib ptx:sm_90 future.ptx unpack_q4\n")
        exe = build(compiler, tmp, src, "packed-" + target, ["--opt=3"])
        if tool_output([exe], tmp) != (0, "", ""):
            raise Failure("Q4 unpack disagrees with signed nibble reference")
        with open(exe, "rb") as f:
            image = f.read()
        if target == "ptx" and b"call unpack_q4," not in embedded_ptx_module(image, "expand"):
            raise Failure("missing external void call")
        if target == "metal" and b"unpack_q4(_1, _len_1, _2, _len_2," not in image:
            raise Failure("missing Metal element counts")


def case_extern_guard(compiler, tmp):
    src = os.path.join(tmp, "guard")
    shutil.copytree(os.path.join(ROOT, "tests", "driver", "extern-guard"), src)
    exe = build(compiler, tmp, src, "staging", ["--opt=3"])
    with open(exe, "rb") as f:
        image = f.read()
    ptx = embedded_ptx_module(image, "stage_kv")
    if b"cp.async.cg.shared.global" not in ptx or b"metal_only" in ptx:
        raise Failure("wrong SM80 staging path")
    if b"= metal_only(" not in image or b"stage16(" in image or b"unavailable(" in image:
        raise Failure("wrong Metal 3.1 staging path")
    if shutil.which("ptxas"):
        with open(os.path.join(tmp, "kv.ptx"), "wb") as f:
            f.write(ptx)
        status, _, err = tool_output(["ptxas", "-arch=sm_80", "kv.ptx", "-o", "kv.cubin"], tmp)
        if status:
            raise Failure(err)
    # The same missing provider must be diagnosed when the guard becomes live.
    with open(os.path.join(src, "bhop.manifest"), "w", encoding="utf-8") as f:
        f.write("package guard 0.1.0\nkernel ptx:sm_90 stage_kv\n")
    status, _, err = tool_output(compiler + ["build", src, "-o", "sm90"], tmp)
    if not status or "unavailable.ptx" not in err:
        raise Failure(f"expected missing live SM90 provider: {err}")


def case_extern_mma_vulkan(compiler, tmp):
    if not all(shutil.which(t) for t in ("spirv-as", "spirv-link", "spirv-opt", "spirv-val")):
        raise Skip("SPIRV-Tools not installed")
    src = os.path.join(tmp, "inference")
    shutil.copytree(os.path.join(ROOT, "tests", "driver", "extern-mma"), src)
    manifest = os.path.join(src, "bhop.manifest")
    with open(manifest, encoding="utf-8") as f:
        text = f.read().replace("kernel ptx", "kernel vulkan")
    with open(manifest, "w", encoding="utf-8") as f:
        f.write(text)
    # Exercise binary and text libraries together in the projection kernel.
    asm = os.path.join(src, "dequant.spvasm")
    status, _, err = tool_output(["spirv-as", "--target-env", "spv1.3", asm, "-o", os.path.join(src, "dequant.spv")], tmp)
    if status:
        raise Failure(err)
    os.remove(asm)
    exe = build(compiler, tmp, src, "vk-mma", ["--opt=3"])
    status, _, err = tool_output([exe], tmp)
    if status:
        raise Failure(f"Vulkan inference fragment check failed: {err}")
    # A and B have identical element type and dimensions but distinct Use.
    asm = os.path.join(src, "qk.spvasm")
    with open(asm, encoding="utf-8") as f:
        text = f.read().replace("%n %n %b", "%n %n %a")
    with open(asm, "w", encoding="utf-8") as f:
        f.write(text)
    status, _, err = tool_output(compiler + ["build", src, "-o", "wrong-role"], tmp)
    if not status or "spirv-link" not in err or "qk" not in err:
        raise Failure(f"expected qk matrix role mismatch at link: {err}")


def case_extern_mma(compiler, tmp):
    src = os.path.join(ROOT, "tests", "driver", "extern-mma")
    exe = build(compiler, tmp, src, "mma", ["--opt=3"])
    with open(exe, "rb") as f:
        image = f.read()
    for name in ("attention", "native_attention", "packed_attention", "native_packed", "projection", "native_projection", "split_projection", "decode"):
        module = embedded_ptx_module(image, name)
        if b".shared" in module or b".local" in module:
            raise Failure(f"{name} staged register fragments in memory")
        if name == "split_projection":
            if module.count(b"call (ext_ret), imma16,") != 2 or b"ext_ret[32]" not in module:
                raise Failure("expected two K16 calls returning eight words")
        elif b"call " in module:
            raise Failure(f"unexpected out-of-line call in {name}")
        elif name == "decode":
            if module.count(b"dp4a.s32.s32") != 2:
                raise Failure("expected two signed Q4/Q8 dot products")
        elif module.count(b"mma.sync.aligned.") != 2:
            raise Failure(f"expected two MMA panels in {name}")
        if shutil.which("ptxas"):
            with open(os.path.join(tmp, name + ".ptx"), "wb") as f:
                f.write(module)
            status, _, err = tool_output(["ptxas", "-arch=sm_80", name + ".ptx", "-o", name + ".cubin"], tmp)
            if status:
                raise Failure(f"{name}: {err}")
    status, _, err = tool_output([exe], tmp)
    if status:
        raise Failure(f"CUDA inference fragment check failed: {err}")


def case_extern_fragment(compiler, tmp):
    src = os.path.join(ROOT, "tests", "driver", "extern-fragment")
    exe = build(compiler, tmp, src, "fragment")
    with open(exe, "rb") as f:
        ptx = embedded_ptx_module(f.read(), "apply")
    if b"max.f32 ext_r3, ext_v3" not in ptx or b"call " in ptx:
        raise Failure("expected inlined four-register tile ReLU")
    if tool_output([exe], tmp) != (0, "", ""):
        raise Failure("CUDA tile ReLU disagrees with scalar reference")


def case_extern_kernel_cpu(compiler, tmp):
    # The seed has no device backend. A host call only needs the C ABI symbol.
    src = os.path.join(tmp, "routines")
    os.mkdir(src)
    for name in ("main.bhop", "host.c"):
        shutil.copy(os.path.join(ROOT, "tests", "driver", "extern-kernel", name), src)
    with open(os.path.join(src, "bhop.manifest"), "w", encoding="utf-8") as f:
        f.write("package extern-kernel 0.1.0\nsrc host.c\n")
    exe = build(compiler, tmp, src, "extern-host")
    if tool_output([exe], tmp) != (0, "", ""):
        raise Failure("CPU-only kernel failed to call the host symbol")


def case_extern_kernel_vulkan(compiler, tmp):
    if not all(shutil.which(tool) for tool in ("spirv-as", "spirv-link", "spirv-val")):
        raise Skip("SPIRV-Tools not installed")
    src = os.path.join(tmp, "routines")
    shutil.copytree(os.path.join(ROOT, "tests", "driver", "extern-kernel"), src)
    manifest = os.path.join(src, "bhop.manifest")
    with open(manifest, encoding="utf-8") as f:
        text = f.read().replace("kernel ptx", "kernel vulkan")
    with open(manifest, "w", encoding="utf-8") as f:
        f.write(text)
    asm = os.path.join(src, "mix32.spvasm")
    binary = os.path.join(src, "mix32.spv")
    for suffix in ("spvasm", "spv"):
        exe = build(compiler, tmp, src, "extern-" + suffix, ["--opt=3"])
        with open(exe, "rb") as f:
            image = f.read()
        # OpFunctionCall (two arguments) and the linked OpBitwiseXor.
        if image.count(bytes.fromhex("39000600")) < 2 or bytes.fromhex("c6000500") not in image:
            raise Failure("missing external SPIR-V calls or function body")
        if suffix == "spvasm":
            if tool_output(["spirv-as", "--target-env", "spv1.3", asm, "-o", binary], tmp)[0]:
                raise Failure("cannot assemble test library")
            status, _, err = tool_output(compiler + ["build", src, "-o", "ambiguous"], tmp)
            if status == 0 or "ambiguous external kernel" not in err:
                raise Failure("ambiguous SPIR-V implementation not diagnosed")
            os.remove(asm)
    os.remove(binary)
    status, _, err = tool_output(compiler + ["build", src, "-o", "missing"], tmp)
    if status == 0 or "mix32" not in err:
        raise Failure("missing SPIR-V implementation not diagnosed")
    with open(os.path.join(ROOT, "tests", "driver", "extern-kernel", "mix32.spvasm"), encoding="utf-8") as f:
        wrong = f.read().replace('"mix32"', '"other"')
    with open(asm, "w", encoding="utf-8") as f:
        f.write(wrong)
    status, _, err = tool_output(compiler + ["build", src, "-o", "unresolved"], tmp)
    if status == 0 or "spirv-link" not in err:
        raise Failure("unresolved SPIR-V import not diagnosed")


def case_extern_kernel(compiler, tmp):
    src = os.path.join(tmp, "routines")
    shutil.copytree(os.path.join(ROOT, "tests", "driver", "extern-kernel"), src)
    manifest = os.path.join(src, "bhop.manifest")
    for target, ext in (("ptx", "ptx"), ("metal", "metal")):
        if target == "metal":
            with open(manifest, encoding="utf-8") as f:
                text = f.read().replace("kernel ptx", "kernel metal")
            with open(manifest, "w", encoding="utf-8") as f:
                f.write(text)
        exe = build(compiler, tmp, src, "extern-" + target, ["--opt=3"])
        if tool_output([exe], tmp) != (0, "", ""):
            raise Failure("CPU call did not use the C implementation")
        with open(exe, "rb") as f:
            image = f.read()
        if target == "ptx":
            image = embedded_ptx_module(image, "transform")
        routine = os.path.join(src, "mix32." + ext)
        with open(routine, "rb") as f:
            body = f.read()
        call = b"call (ext_ret), mix32," if target == "ptx" else b"= mix32("
        if image.count(body) != 1 or image.count(call) != 2:
            raise Failure(f"expected one standalone {target} routine and two calls")
        os.remove(routine)
        status, _, err = tool_output(compiler + ["build", src, "-o", "missing"], tmp)
        if status == 0 or "mix32." + ext not in err:
            raise Failure(f"missing {target} implementation not diagnosed")


def case_ptx_kernels(compiler, tmp):
    fixture = os.path.join(ROOT, "tests", "packages", "ptx", "dispatch")
    source = os.path.join(tmp, "kernels")
    shutil.copytree(fixture, source)
    exe = build(compiler, tmp, source, "ptx-manifest")
    if tool_output([exe], tmp) != (0, "ok\n", ""):
        raise Failure("manifest-selected PTX kernels failed")

    # Inspect the module embedded for this entry, including nested inline calls.
    with open(exe, "rb") as f:
        image = f.read()
    module = embedded_ptx_module(image, "fill_grid")
    if b"call (" in module or b".func " in module or b"add.rn.f32" not in module:
        raise Failure("annotated PTX helpers should be expanded into fill_grid")

    # Global selection embeds eligible kernels without a manifest. This check
    # exercises table lookup even when the runner has no NVIDIA device.
    os.remove(os.path.join(source, "bhop.manifest"))
    with open(os.path.join(source, "main.bhop"), "w", encoding="utf-8") as f:
        f.write('import "pkg/ptx";\n'
                'kernel fn fill(dst: []mut u32, i: i64) { dst[i] = 1; }\n'
                'pub fn main() { let found = ptx.has_kernel("fill"); assert(found); }\n')
    exe = build(compiler, tmp, source, "ptx-cli", ["--kernel-target=ptx"])
    if tool_output([exe], tmp) != (0, "", ""):
        raise Failure("CLI-selected PTX kernel missing")
    with open(os.path.join(source, "bhop.manifest"), "w", encoding="utf-8") as f:
        f.write("kernel ptx main\n")
    status, _, err = tool_output(compiler + ["build", source, "-o", "invalid"], tmp)
    if status == 0 or "manifest-kernel" not in err:
        raise Failure("explicitly selecting a non-kernel should fail")
    with open(os.path.join(source, "main.bhop"), "a", encoding="utf-8") as f:
        f.write("kernel fn divide(dst: []mut u32, i: i64) { dst[i] = 4 / dst[i]; }\n")
    with open(os.path.join(source, "bhop.manifest"), "w", encoding="utf-8") as f:
        f.write("kernel ptx divide\n")
    exe = build(compiler, tmp, source, "ptx-divide")
    with open(exe, "rb") as f:
        module = embedded_ptx_module(f.read(), "divide")
    guarded_div = (rb"setp\.eq\.u32 (\w+), (\w+), 0;\s+"
                   rb"@\1 bra bounds_error;\s+div\.u32 \w+, \w+, \2;")
    if not re.search(guarded_div, module):
        raise Failure("divide should check its u32 divisor for zero before division")

    # Narrow integer arithmetic is valid BunnyHopper, but currently unsupported by PTX.
    with open(os.path.join(source, "main.bhop"), "a", encoding="utf-8") as f:
        f.write("kernel fn narrow_add(dst: []mut u16, i: i64) { dst[i] += 1; }\n")
    with open(os.path.join(source, "bhop.manifest"), "w", encoding="utf-8") as f:
        f.write("kernel ptx narrow_add\n")
    status, _, err = tool_output(compiler + ["build", source, "-o", "invalid"], tmp)
    if status == 0 or "kernel-target-unsupported" not in err or "narrow_add" not in err:
        raise Failure(f"expected an unsupported PTX diagnostic naming narrow_add: status={status}, {err!r}")


def case_ptx_target_versions(compiler, tmp):
    source = os.path.join(tmp, "ptx_vers")
    os.makedirs(source)
    with open(os.path.join(source, "main.bhop"), "w", encoding="utf-8") as f:
        f.write(
            'import "std/math";\n'
            'import "pkg/ptx";\n'
            'kernel fn base_fill(dst: []mut f32, i: i64) { dst[i] = 1.0; }\n'
            'kernel fn fp8_decode(inp: []u32, dst: []mut f16x2, i: i64) {\n'
            '    dst[i] = math.decode_e4m3x2(inp[i] & 0xffff);\n'
            '}\n'
            'pub fn main() {\n'
            '    let found = ptx.has_kernel("base_fill");\n'
            '    assert(found);\n'
            '}\n'
        )

    # 1. Mixing different backends in a single --kernel-target flag must be rejected.
    status, _, err = tool_output(
        compiler + ["build", source, "--kernel-target=ptx:sm_80,metal:3.1", "-o", "mix1"], tmp
    )
    if status == 0 or "cannot mix kernel backends" not in err:
        raise Failure(f"mixing versioned backends should fail, got status={status} err={err!r}")

    status, _, err = tool_output(
        compiler + ["build", source, "--kernel-target=cpu,ptx", "-o", "mix2"], tmp
    )
    if status == 0 or "cannot mix kernel backends" not in err:
        raise Failure(f"mixing bare backends should fail, got status={status} err={err!r}")

    # 2. Bare --kernel-target=ptx defaults to sm_80 (RTX 3090 Ampere floor) and must
    #    reject fp8 decode_e4m3x2 (which requires sm_89) with error[kernel-target-version].
    status, _, err = tool_output(
        compiler + ["build", source, "--kernel-target=ptx", "-o", "fail_sm80"], tmp
    )
    if status == 0 or "kernel-target-version" not in err or "fp8_decode" not in err:
        raise Failure(f"sm_89 kernel on default sm_80 target should fail: status={status} err={err!r}")

    # 3. Targeting ptx:sm_89 succeeds and embeds .target sm_89.
    exe89 = build(compiler, tmp, source, "ok_sm89", ["--kernel-target=ptx:sm_89"])
    raw89 = open(exe89, "rb").read()
    if b".target sm_89\n" not in raw89:
        raise Failure("expected .target sm_89 in compiled binary")
    if tool_output([exe89], tmp) != (0, "", ""):
        raise Failure("ok_sm89 binary failed")

    # 4. Per-kernel manifest floor `kernel ptx:sm_89 fp8_decode` allows building fat
    #    ptx:sm_80,sm_89 (base_fill for both sm_80 & sm_89, fp8_decode for sm_89 only)
    #    and allows repeatable --kernel-target flags.
    with open(os.path.join(source, "bhop.manifest"), "w", encoding="utf-8") as f:
        f.write("kernel ptx base_fill\nkernel ptx:sm_89 fp8_decode\n")
    exe_fat = build(
        compiler, tmp, source, "ok_fat",
        ["--kernel-target=cpu", "--kernel-target=ptx:sm_80,sm_89"],
    )
    raw_fat = open(exe_fat, "rb").read()
    if b".target sm_80\n" not in raw_fat or b".target sm_89\n" not in raw_fat:
        raise Failure("expected both .target sm_80 and .target sm_89 in fat binary")
    if tool_output([exe_fat], tmp) != (0, "", ""):
        raise Failure("ok_fat binary failed")

    # 5. Building only for ptx:sm_80 skips the sm_89-gated manifest kernel cleanly.
    exe_only80 = build(compiler, tmp, source, "ok_only80", ["--kernel-target=ptx:sm_80"])
    raw80 = open(exe_only80, "rb").read()
    if b".target sm_80\n" not in raw80 or b".target sm_89\n" in raw80:
        raise Failure("expected only .target sm_80 when targeting ptx:sm_80 with gated sm_89 kernel")

    # 6. In-kernel specialization via `target.ptx_sm()`: dead branch is folded out
    #    before the sm requirement check, so one kernel compiles cleanly for both sm_80 and sm_89.
    spec_dir = os.path.join(tmp, "ptx_spec")
    os.makedirs(spec_dir)
    with open(os.path.join(spec_dir, "main.bhop"), "w", encoding="utf-8") as f:
        f.write(
            'import "std/math";\n'
            'import "std/target";\n'
            'import "pkg/ptx";\n'
            'kernel fn flex_e4m3(inp: []u32, dst: []mut f16x2, i: i64) {\n'
            '    if (target.ptx_sm() >= 89) {\n'
            '        dst[i] = math.decode_e4m3x2(inp[i] & 0xffff);\n'
            '    } else {\n'
            '        let z = 0.0 as f16;\n'
            '        dst[i] = f16x2{ z, z };\n'
            '    }\n'
            '}\n'
            'pub fn main() {\n'
            '    let found = ptx.has_kernel("flex_e4m3");\n'
            '    assert(found);\n'
            '}\n'
        )
    with open(os.path.join(spec_dir, "bhop.manifest"), "w", encoding="utf-8") as f:
        f.write("kernel ptx flex_e4m3\n")
    exe_s80 = build(compiler, tmp, spec_dir, "flex_sm80", ["--kernel-target=ptx:sm_80"])
    raw_s80 = open(exe_s80, "rb").read()
    if b".target sm_80\n" not in raw_s80 or b"cvt.rn.f16x2.e4m3x2" in raw_s80:
        raise Failure("sm_80 specialized build should fold out cvt.rn.f16x2.e4m3x2")
    if tool_output([exe_s80], tmp) != (0, "", ""):
        raise Failure("flex_sm80 binary failed")
    exe_s89 = build(compiler, tmp, spec_dir, "flex_sm89", ["--kernel-target=ptx:sm_89"])
    raw_s89 = open(exe_s89, "rb").read()
    if b".target sm_89\n" not in raw_s89 or b"cvt.rn.f16x2.e4m3x2" not in raw_s89:
        raise Failure("sm_89 specialized build should emit cvt.rn.f16x2.e4m3x2")
    if tool_output([exe_s89], tmp) != (0, "", ""):
        raise Failure("flex_sm89 binary failed")


def case_target_cpu(compiler, tmp):
    source = os.path.join(tmp, "target_cpu")
    os.makedirs(source)
    with open(os.path.join(source, "main.bhop"), "w", encoding="utf-8") as f:
        f.write('pub fn main() { assert(1 + 1 == 2); }\n')

    # 1. Valid host --target-cpu values build and run cleanly (both native & C backends).
    host_cpu = "x86-64-v3" if platform.machine().lower() in ("x86_64", "amd64") else "armv8.2"
    exe_v = build(compiler, tmp, source, "cpu_level", [f"--target-cpu={host_cpu}"])
    if tool_output([exe_v], tmp) != (0, "", ""):
        raise Failure(f"--target-cpu={host_cpu} binary failed")
    exe_c = build(compiler, tmp, source, "cpu_level_c", ["--backend=c", f"--target-cpu={host_cpu}"])
    if tool_output([exe_c], tmp) != (0, "", ""):
        raise Failure(f"--backend=c --target-cpu={host_cpu} binary failed")

    # 2. Mismatched CPU/target architecture must fail with a clear error.
    status, _, err = tool_output(
        compiler + ["build", source, "--target=x86_64-linux", "--target-cpu=armv8.6", "-o", "bad1"], tmp
    )
    if status == 0 or "invalid --target-cpu" not in err:
        raise Failure(f"mismatched --target-cpu should fail: status={status} err={err!r}")

    status, _, err = tool_output(
        compiler + ["build", source, "--target-cpu=not-a-cpu", "-o", "bad2"], tmp
    )
    if status == 0 or "invalid --target-cpu" not in err:
        raise Failure(f"unknown --target-cpu should fail: status={status} err={err!r}")

    # 3. Manifest `target-cpu` and `target bin ... target-cpu=...` work cleanly.
    proj = os.path.join(tmp, "target_cpu_proj")
    os.makedirs(os.path.join(proj, "cmd"))
    with open(os.path.join(proj, "cmd", "main.bhop"), "w", encoding="utf-8") as f:
        f.write('pub fn main() { assert(2 + 2 == 4); }\n')
    with open(os.path.join(proj, "bhop.manifest"), "w", encoding="utf-8") as f:
        f.write(
            "package cpudemo 0.1.0\n"
            f"target-cpu {host_cpu}\n"
            f"target bin app cmd/main.bhop opt=2 target-cpu={host_cpu}\n"
        )
    status, _, err = tool_output(compiler + ["build", "--manifest", os.path.join(proj, "bhop.manifest")], tmp)
    if status != 0:
        raise Failure(f"manifest target-cpu build failed: {err}")
    if tool_output([os.path.join(proj, "build", "app")], tmp) != (0, "", ""):
        raise Failure("manifest target-cpu binary failed")


def kernel_oracle(target, program="kernel"):
    """Run the same kernel body on each target, checking every lane in Python."""
    def run(compiler, tmp):
        if target == "native":
            need_native_host()
        fixtures = os.path.join(ROOT, "tests", "driver", "kernel_oracle")

        def fixture(name):
            with open(os.path.join(fixtures, name + ".bhop"), encoding="utf-8") as f:
                return f.read()

        device = target in ("metal", "ptx")
        imports = 'import "std/io";\n'
        if device:
            imports += f'import "pkg/{target}";\n'
            with open(os.path.join(tmp, "bhop.manifest"), "w") as f:
                f.write(f"kernel {target} probe\n")
            launch = fixture(target)
        else:
            launch = "for (i in 0..dst.len()) { probe(src[..], mut dst[..], i); }"

        # Include both parities, underflow, multiply overflow and non-repeating
        # coordinates. The grid crosses both 32- and 128-lane boundaries.
        mask = (1 << 32) - 1
        values = [0, 1, mask, mask - 1] + [(i * 2654435761) & mask for i in range(123)]
        literals = ", ".join(map(str, values))
        with open(os.path.join(tmp, "main.bhop"), "w") as f:
            f.write(imports + fixture(program) + "\npub fn main() {\n")
            f.write(f"let src = [127]u32{{{literals}}}; var dst = [129]u32{{}};\n")
            f.write(launch + '\nfor (v in dst) { io.print("{}\\n", v); }\n}\n')
        flags = [] if device else ["--backend=" + target]
        exe = build(compiler, tmp, ".", "probe-" + target, flags)
        status, out, err = tool_output([exe], tmp)
        if device and status == 0 and out == "unavailable\n":
            if os.environ.get("BHOP_REQUIRE_KERNEL_DEVICE") == target:
                raise Failure(f"required {target} device unavailable")
            raise Skip(f"{target} compiled, device unavailable")
        expected = [(x - 5 if x & 1 else 3 * x + 7) & mask for x in reversed(values)]
        expected.extend([1234567, 1234567])
        if program == "broadcast":
            expected = [0] * 129
            for i in (1, 3, 5, 7):
                first = values[1 if device else i]
                selected = values[7 if device else i]
                expected[i] = (2 * first + 3 + selected) & mask
        if status or out.splitlines() != list(map(str, expected)):
            raise Failure(f"{target} kernel oracle mismatch: status={status}, stdout={out!r}, stderr={err!r}")
    return run


def case_gpu_portable_kernels(compiler, tmp):
    fixture = os.path.join(ROOT, "tests", "packages", "gpu", "portable_dispatch")
    source = os.path.join(tmp, "gpu_portable")
    shutil.copytree(fixture, source)

    ptx_exe = build(compiler, tmp, source, "gpu-ptx", ["--kernel-target=ptx"])
    with open(ptx_exe, "rb") as f:
        ptx_image = f.read()
    for needle in (
        b".entry bhop_test_warp_reduce(",
        b".entry bhop_test_block_sum_and_smem(",
        b".entry bhop_test_scalar_handoff(",
        b".entry bhop_test_short_reduce(",
        b".entry bhop_test_subgroup_ballot(",
        b".entry bhop_test_divergent_even_subgroup(",
        b".entry bhop_test_shared_struct_field(",
        b".entry bhop_test_consecutive_wg_reduce(",
        b".entry bhop_test_helper_wg_var(",
        b".entry bhop_test_deep_wg_chain(",
        b".entry bhop_test_rmsnorm_odd(",
        b"%ctaid.x",
        b"%ntid.x",
        b".shared .align 16 .b8 wg",
        b"st.shared.b32 [wg",
        b"ld.shared.b32 r",
        b"shfl.sync.bfly.b32",
        b"shfl.sync.idx.b32",
        b"bfind.u32",
        b"live_n",
        b".param .b32 _live_n",
        b"ld.param.b32 live_n, [_live_n];",
        b"vote.sync.ballot.b32 mask, sel, amask;",
        b"shfl.sync.idx.b32",
        b"bar.sync 0;",
    ):
        if needle not in ptx_image:
            raise Failure(f"portable kernel PTX missing {needle!r}")

    # SharedPair.b is four bytes into the same shared object on store and load.
    module = embedded_ptx_module(ptx_image, "test_shared_struct_field")
    field_addr = (rb"mov\.u(32|64) (\w+), (wg\w+);\s+"
                  rb"add\.u\1 \2, \2, 4;\s+")
    store = re.search(field_addr + rb"st\.shared\.b32 \[\2\],", module)
    load = re.search(field_addr + rb"ld\.shared\.b32 \w+, \[\2\];", module)
    if not store or not load or store[3] != load[3]:
        raise Failure("test_shared_struct_field should store and load SharedPair.b at shared offset 4")

    msl_exe = build(compiler, tmp, source, "gpu-metal", ["--kernel-target=metal"])
    with open(msl_exe, "rb") as f:
        msl_image = f.read()
    for needle in (
        b"kernel void test_warp_reduce(",
        b"kernel void test_block_sum_and_smem(",
        b"kernel void test_scalar_handoff(",
        b"kernel void test_short_reduce(",
        b"kernel void test_2d_wg_reduce(",
        b"kernel void test_subgroup_ballot(",
        b"kernel void test_divergent_even_subgroup(",
        b"kernel void test_rmsnorm_odd(",
        b"thread_index_in_threadgroup",
        b"threadgroup ",
        b"simdgroups_per_threadgroup",
        b"simd_sum(",
        b"simd_max(",
        b"simd_shuffle(value, ushort(lane))",
        b"threadgroup_barrier(",
        b"_bhop_wg_sum(",
    ):
        if needle not in msl_image:
            raise Failure(f"portable kernel MSL missing {needle!r}")

    if sys.platform == "darwin":
        status, out, err = tool_output([msl_exe], tmp)
        if status != 0 or (out != "ok\n" and not out.startswith("skip:")):
            raise Failure(f"portable kernel Metal execution failed: {(status, out, err)!r}")

    # Verify kernel-only diagnostics outside `kernel fn`.
    bad_path = os.path.join(tmp, "bad_gpu_op.bhop")
    with open(bad_path, "w", encoding="utf-8") as f:
        f.write(
            "pub fn main() {\n"
            "    @workgroup var tile: [16]f32;\n"
            "    let x = subgroup.sum(1.0 as f32);\n"
            "    workgroup.barrier();\n"
            "    tile[0] = x;\n"
            "}\n"
        )
    status, _, records = run_bhopc(compiler, ["check", "--diagnostics=json", "bad_gpu_op.bhop"], tmp)
    slugs = [r.get("slug") for r in records]
    if status == 0 or slugs.count("kernel-only-operation") < 3:
        raise Failure(f"expected kernel-only-operation diagnostics, got {status} {slugs!r}")

    # Verify all 5 divergent workgroup collective cases:
    #   1. direct barrier in divergent if
    #   2. helper containing workgroup.sum called in divergent if
    #   3. uniform call to helper gated(grid == 0) branching on varying parameter
    #   4. divergent early return followed by barrier
    #   5. RHS of binary expression with varying LHS inside divergent if
    div_cases = [
        ("div_distinct_barrier_sites.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    if (grid == 0) { workgroup.barrier(); } else { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n}\npub fn main() {}\n"),
        ("div_direct.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    if (grid < 16) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_helper_call.bhop",
         "kernel fn wg_helper(x: f32) f32 { return workgroup.sum(x); }\n"
         "kernel fn k(src: []f32, dst: []mut f32, grid: i64) {\n"
         "    if (grid < 16) { dst[grid] = wg_helper(src[grid]); }\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_helper_param.bhop",
         "kernel fn gated(flag: bool) { if (flag) { workgroup.barrier(); } }\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    gated(grid == 0);\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_early_return.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    if (grid == 0) { return; }\n"
         "    workgroup.barrier();\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_binary_rhs.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    if (grid == 0) { dst[grid] = (grid as u32) + workgroup.sum(1 as u32); }\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_short_circuit_and.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    if (grid == 0 && workgroup.sum(1 as u32) > 0) { dst[grid] = 1; }\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_while_backedge.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    var go = true;\n"
         "    while (go) {\n"
         "        workgroup.barrier();\n"
         "        go = (grid == 0);\n"
         "    }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_zero_arg_helper_ret.bhop",
         "kernel fn my_lane() u32 { return subgroup.prefix_count(true); }\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    if (my_lane() == 0) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_struct_field.bhop",
         "struct Flag { yes: bool; }\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    let flag = Flag{ yes = grid == 0 };\n"
         "    if (flag.yes) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_private_array_index.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    var flags = [2]u32{};\n"
         "    flags[grid & 1] = 1;\n"
         "    if (flags[0] == 1) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_mut_param_out.bhop",
         "kernel fn set_flag(yes: mut bool, g: i64) { yes = g == 0; }\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    var yes = false;\n"
         "    set_flag(mut yes, grid);\n"
         "    if (yes) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_mut_self_method.bhop",
         "struct Flag { yes: bool; }\n"
         "kernel fn Flag.set(mut self, v: bool) { self.yes = v; }\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    var flag = Flag{ yes = false };\n"
         "    flag.set(grid == 0);\n"
         "    if (flag.yes) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_match_guard.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    match (0 as u32) {\n"
         "        _ if (grid == 0) => {},\n"
         "        _ => { workgroup.barrier(); },\n"
         "    }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_many_params_66.bhop",
         "kernel fn gated66(" + ", ".join(f"p{i}: u32" for i in range(64)) + ", dst: mut bool, flag: bool) {\n"
         "    dst = flag;\n"
         "    if (flag) { workgroup.barrier(); }\n"
         "}\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    var yes = false;\n"
         "    gated66(" + ", ".join("0" for _ in range(64)) + ", mut yes, grid == 0);\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_many_params_mut65.bhop",
         "kernel fn write65(" + ", ".join(f"p{i}: u32" for i in range(64)) + ", dst: mut bool, flag: bool) {\n"
         "    dst = flag;\n"
         "}\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    var yes = false;\n"
         "    write65(" + ", ".join("0" for _ in range(64)) + ", mut yes, grid == 0);\n"
         "    if (yes) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_callback_wg.bhop",
         "kernel fn apply(f: fn(u32) u32, x: u32, cond: bool) u32 {\n"
         "    if (cond) { return f(x); }\n"
         "    return 0;\n"
         "}\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    dst[grid] = apply(fn(x) => workgroup.sum(x), 1, grid == 0);\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_callback_ret_subgroup.bhop",
         "kernel fn invoke(f: fn() u32) u32 { return f(); }\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    let r = invoke(fn() => subgroup.prefix_count(true));\n"
         "    if (r == 0) { workgroup.barrier(); }\n"
         "    dst[grid] = r;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_mut_slice_out.bhop",
         "kernel fn write_slice(dst: []mut u32, g: i64) { dst[0] = g as u32; }\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    write_slice(mut dst, grid);\n"
         "    if (dst[0] == 0) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_mut_param_cond_keep.bhop",
         "kernel fn maybe_set(v: mut bool, x: bool, c: bool) { if (c) { v = x; } }\n"
         "kernel fn k(dst: []mut u32, n: i64, grid: i64) {\n"
         "    var flag = grid == 0;\n"
         "    maybe_set(mut flag, true, n == 0);\n"
         "    if (flag) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_subgroup_lane.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    if (subgroup.lane() == 0) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_local_index.bhop",
         "kernel fn k(dst: []mut u32, cols: i64) {\n"
         "    if (workgroup.local_index() == 0) { workgroup.barrier(); }\n"
         "    if (workgroup.local_index() < cols) { dst[workgroup.local_index()] = 1; }\n"
         "}\n"
         "pub fn main() {}\n"),
        ("div_scalar_void_helper.bhop",
         "kernel fn h(n: u32, flag: i64) { if (flag == 0) { workgroup.barrier(); } }\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    h(7, grid);\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
    ]
    for fname, body in div_cases:
        p = os.path.join(tmp, fname)
        with open(p, "w", encoding="utf-8") as f:
            f.write(body)
        status, _, records = run_bhopc(compiler, ["check", "--diagnostics=json", fname], tmp)
        slugs = [r.get("slug") for r in records]
        if status == 0 or "non-uniform-workgroup-op" not in slugs:
            raise Failure(f"{fname}: expected non-uniform-workgroup-op, got {status} {slugs!r}")

    # Valid uniform cases paired with the divergent cases above:
    #   1. barrier after a bounded loop with lane-dependent break
    #   2. uniform struct field condition
    #   3. uniform private array indexed write
    #   4. uniform helper mut output
    ok_cases = [
        ("ok_post_loop_barrier.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    for (i in 0..8) {\n"
         "        if ((i as i64) == grid) { break; }\n"
         "    }\n"
         "    workgroup.barrier();\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_struct_field.bhop",
         "struct Flag { yes: bool; }\n"
         "kernel fn k(dst: []mut u32, n: i64, grid: i64) {\n"
         "    let flag = Flag{ yes = n == 0 };\n"
         "    if (flag.yes) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_private_array_index.bhop",
         "kernel fn k(dst: []mut u32, n: i64, grid: i64) {\n"
         "    var flags = [2]u32{};\n"
         "    flags[n & 1] = 1;\n"
         "    if (flags[0] == 1) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_mut_param_out.bhop",
         "kernel fn set_flag(yes: mut bool, n: i64) { yes = n == 0; }\n"
         "kernel fn k(dst: []mut u32, n: i64, grid: i64) {\n"
         "    var yes = false;\n"
         "    set_flag(mut yes, n);\n"
         "    if (yes) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_mut_self_method.bhop",
         "struct Flag { yes: bool; }\n"
         "kernel fn Flag.set(mut self, v: bool) { self.yes = v; }\n"
         "kernel fn k(dst: []mut u32, n: i64, grid: i64) {\n"
         "    var flag = Flag{ yes = false };\n"
         "    flag.set(n == 0);\n"
         "    if (flag.yes) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_match_guard.bhop",
         "kernel fn k(dst: []mut u32, n: i64, grid: i64) {\n"
         "    match (0 as u32) {\n"
         "        _ if (n == 0) => {},\n"
         "        _ => { workgroup.barrier(); },\n"
         "    }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_many_params_66.bhop",
         "kernel fn gated66(" + ", ".join(f"p{i}: u32" for i in range(64)) + ", dst: mut bool, flag: bool) {\n"
         "    dst = flag;\n"
         "    if (flag) { workgroup.barrier(); }\n"
         "}\n"
         "kernel fn k(dst: []mut u32, n: i64, grid: i64) {\n"
         "    var yes = false;\n"
         "    gated66(" + ", ".join("0" for _ in range(64)) + ", mut yes, n == 0);\n"
         "    if (yes) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_reassign_kill.bhop",
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    var flag = grid == 0;\n"
         "    flag = true;\n"
         "    if (flag) { workgroup.barrier(); }\n"
         "    flag = grid == 1;\n"
         "    dst[grid] = if (flag) 1 else 0;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_callback_wg.bhop",
         "kernel fn apply(f: fn(u32) u32, x: u32, cond: bool) u32 {\n"
         "    if (cond) { return f(x); }\n"
         "    return 0;\n"
         "}\n"
         "kernel fn k(dst: []mut u32, n: i64, grid: i64) {\n"
         "    dst[grid] = apply(fn(x) => workgroup.sum(x), 1, n == 0);\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_callback_ret_uniform.bhop",
         "kernel fn invoke(f: fn() u32) u32 { return f(); }\n"
         "kernel fn k(dst: []mut u32, n: i64, grid: i64) {\n"
         "    let r = invoke(fn() => (n as u32));\n"
         "    if (r == 0) { workgroup.barrier(); }\n"
         "    dst[grid] = r;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_mut_slice_out.bhop",
         "kernel fn write_slice(dst: []mut u32, n: i64) { dst[0] = n as u32; }\n"
         "kernel fn k(dst: []mut u32, n: i64, grid: i64) {\n"
         "    write_slice(mut dst, n);\n"
         "    if (dst[0] == 0) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_mut_param_kill.bhop",
         "kernel fn set_val(v: mut bool, x: bool) { v = x; }\n"
         "kernel fn outer_set(v: mut bool, x: bool) { set_val(mut v, x); }\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    var flag = grid == 0;\n"
         "    set_val(mut flag, true);\n"
         "    if (flag) { workgroup.barrier(); }\n"
         "    flag = grid == 1;\n"
         "    outer_set(mut flag, true);\n"
         "    if (flag) { workgroup.barrier(); }\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_scalar_void_helper.bhop",
         "kernel fn h(n: u32, flag: i64) { if (flag == 0) { workgroup.barrier(); } }\n"
         "kernel fn k(dst: []mut u32, grid: i64) {\n"
         "    h(7, 0);\n"
         "    dst[grid] = 1;\n"
         "}\n"
         "pub fn main() {}\n"),
        ("ok_workgroup_id.bhop",
         "kernel fn k(dst: []mut u32, cols: i64) {\n"
         "    if (workgroup.id_x() == 0 && workgroup.size_x() > 0 && subgroup.size() > 0 && cols > 0) {\n"
         "        workgroup.barrier();\n"
         "    }\n"
         "    let idx = workgroup.local_index();\n"
         "    if (idx < cols) { dst[idx] = 1; }\n"
         "}\n"
         "pub fn main() {}\n"),
    ]
    for fname, body in ok_cases:
        p = os.path.join(tmp, fname)
        with open(p, "w", encoding="utf-8") as f:
            f.write(body)
        status, _, records = run_bhopc(compiler, ["check", "--diagnostics=json", fname], tmp)
        if status != 0 or records:
            raise Failure(f"{fname}: expected accept, got {status} {records!r}")


def case_d3d12_kernel_emission(compiler, tmp):
    # Device compilation depends on kernel IR and the requested target alone.
    source = os.path.join(tmp, "numeric.bhop")
    with open(source, "w", encoding="utf-8") as f:
        f.write("extern fn bhop_kernel_table(n: *usize) ?*c_void;\n"
                "kernel fn numeric(x: u32) u32 { return x + subgroup.size(); }\n"
                "pub fn main() i32 { var n: usize = 0;\n"
                "    if (unsafe { bhop_kernel_table(ptr_of(mut n)) } == null) { return 1; }\n"
                "    return if (n == 1 && numeric(0) == 1) 0 else 2; }\n")
    exe = build(compiler, tmp, source, "numeric", ["--kernel-target=d3d12"])
    with open(exe, "rb") as f:
        if b"WaveGetLaneCount()" not in f.read():
            raise Failure("numeric kernel missing from D3D12 table")
    status, _, _ = run_exe(exe, tmp)
    if status:
        raise Failure("host-independent D3D12 kernel table lookup failed")


def case_d3d12_device(compiler, tmp):
    if sys.platform != "win32" or not os.environ.get("BHOP_DXCOMPILER"):
        raise Skip("requires a Windows GPU and BHOP_DXCOMPILER")
    fixture = os.path.join(ROOT, "tests", "packages", "gpu", "d3d12-map")
    exe = build(compiler, tmp, fixture, "d3d12-map")
    status, _, err = tool_output([exe], tmp)
    if status:
        raise Failure("hardware D3D12 dispatch failed: %s" % err)


def case_d3d12_fft(compiler, tmp):
    if sys.platform != "win32" or not os.environ.get("BHOP_DXCOMPILER"):
        raise Skip("requires a Windows GPU and BHOP_DXCOMPILER")
    fixture = os.path.join(ROOT, "tests", "packages", "fft", "d3d12_transform.bhop")
    exe = build(compiler, tmp, fixture, "d3d12-fft")
    status, out, err = tool_output([exe], tmp)
    if status or out.strip() != "FFT verified":
        raise Failure("hardware D3D12 FFT failed: %s %s" % (out, err))


def check_d3d12_sample(compiler, tmp, directory, test_name):
    if sys.platform != "win32" or not os.environ.get("BHOP_DXCOMPILER"):
        raise Skip("requires a Windows GPU and BHOP_DXCOMPILER")
    fixture = os.path.join(ROOT, "samples", directory)
    status, out, err = tool_output(compiler + ["test", fixture], tmp)
    if status or test_name not in out + err:
        raise Failure("hardware D3D12 %s failed: %s %s" % (directory, out, err))


def case_d3d12_particles(compiler, tmp):
    check_d3d12_sample(compiler, tmp, "gfx3d/particles", "test_gpu_particles_match_host")


def case_d3d12_horde(compiler, tmp):
    check_d3d12_sample(compiler, tmp, "zombie_horde", "test_horde_dispatch")


def case_gpu_tile_kernels(compiler, tmp):
    fixture = os.path.join(ROOT, "tests", "packages", "gpu", "tile_kernels")
    source = os.path.join(tmp, "gpu_tiles")
    shutil.copytree(fixture, source)

    ptx_exe = build(compiler, tmp, source, "tiles-ptx", ["--kernel-target=ptx"])
    with open(ptx_exe, "rb") as f:
        ptx_image = f.read()
    for needle in (
        b".entry bhop_tile_gemm_f16(",
        b".entry bhop_tile_flash_attn_causal(",
        b".entry bhop_tile_helper_wide_tg(",
        b".entry bhop_refactor_direct(",
        b".entry bhop_refactor_helper(",
        b".entry bhop_refactor_nested(",
        b"mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32",
        b"shr.u32 wid, linear_tid, 5;",
        b".func (.param .align 8 .b8 retval[16]) helper",
        b"call (retval), helper",
        b"st.param.b32 [retval+8], 1;",
        b"mul.hi.u64 rhi, rlast, vstr;",
    ):
        if needle not in ptx_image:
            raise Failure(f"tile kernel PTX missing {needle!r}")
    if b"shr.u32 wid, tid, 5;" in ptx_image:
        raise Failure("tile kernel PTX must not reference undeclared `tid` register in tile helpers")

    # Verify every emitted PTX module: static register/scope hygiene, unified
    # bounds_error status protocol (no `@pred trap;`), <= 48 KiB static smem,
    # and real `ptxas` assembly whenever `ptxas` is installed.
    import re
    ptx_text = ptx_image.decode("latin1")
    ptx_modules = []
    pos = 0
    while True:
        idx = ptx_text.find(".version ", pos)
        if idx < 0:
            break
        end = ptx_text.find("\x00", idx)
        mod = ptx_text[idx:end] if end > idx else ptx_text[idx:]
        if ".visible .entry bhop_" in mod:
            ptx_modules.append(mod)
        pos = (end + 1) if end > idx else len(ptx_text)
    if not ptx_modules:
        raise Failure("no PTX modules found in executable")

    ptxas = shutil.which("ptxas")
    decl_re = re.compile(r"^\s*\.(?:reg|param|shared|local)\b")
    ident_re = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)(?:<(\d+)>)?\b")
    for mi, mod in enumerate(ptx_modules):
        if "@pred trap;" in mod:
            raise Failure(f"PTX module {mi} uses `@pred trap;` instead of `bounds_error` status protocol")
        if ptxas:
            tm = re.search(r"\.target\s+(sm_\d+)", mod)
            arch = tm.group(1) if tm else "sm_75"
            ptx_file = os.path.join(tmp, f"mod_{mi}.ptx")
            cubin_file = os.path.join(tmp, f"mod_{mi}.cubin")
            with open(ptx_file, "w", encoding="utf-8") as pf:
                pf.write(mod)
            st_a, out_a, err_a = tool_output([ptxas, f"--gpu-name={arch}", ptx_file, "-o", cubin_file], tmp)
            if st_a != 0:
                raise Failure(f"ptxas failed on module {mi}: {err_a or out_a}")
        # Scope-aware register/symbol declaration check + PTX sm_20+ call ABI check
        # for every .func and .entry:
        #   - at most ONE return parameter in `.func (...)` and `call (...), ...`
        #   - all `st.param` argument stores for a call must immediately precede `call`
        #   - all `ld.param` loads of a call's return parameter must appear before
        #     any intervening branch, label, or subsequent call.
        scopes = []
        in_fn = False
        active_ret_param = None
        saw_cf_since_call = False
        in_call_arg_stores = False
        for raw_line in mod.splitlines():
            line = raw_line.strip()
            if not line or line.startswith("//") or line.startswith(".version") or line.startswith(".target") or line.startswith(".address_size"):
                continue
            if line.startswith(".func ") or line.startswith(".visible .entry "):
                if line.startswith(".func "):
                    m_fr = re.match(r"^\.func\s*\(([^)]*)\)", line)
                    if m_fr and "," in m_fr.group(1):
                        raise Failure(f"PTX module {mi}: `.func` has multiple return parameters (violates sm_20+ ABI): {line}")
                in_fn = True
                active_ret_param = None
                saw_cf_since_call = False
                in_call_arg_stores = False
                scopes = [set()]
                for m_p in re.finditer(r"\.param\s+(?:\.align\s+\d+\s+)?\.[a-z0-9]+\s+([A-Za-z_][A-Za-z0-9_]*)", line):
                    scopes[-1].add(m_p.group(1))
                continue
            if not in_fn:
                continue
            # Process statements within braces on this line.
            for tok in re.split(r"([{}])", line):
                tok = tok.strip()
                if not tok:
                    continue
                if tok == "{":
                    scopes.append(set())
                    continue
                if tok == "}":
                    if scopes:
                        scopes.pop()
                    if not scopes:
                        in_fn = False
                        active_ret_param = None
                        saw_cf_since_call = False
                        in_call_arg_stores = False
                    continue
                for stmt in tok.split(";"):
                    stmt = stmt.strip()
                    if not stmt:
                        continue
                    if stmt.endswith(":"):
                        if active_ret_param is not None:
                            saw_cf_since_call = True
                        if in_call_arg_stores:
                            raise Failure(f"PTX module {mi}: label `{stmt}` between argument `st.param` and `call`")
                        continue
                    # Strip leading label (`$lbl:` or `B0_1:`)
                    if re.match(r"^[A-Za-z0-9_$]+:\s*", stmt):
                        if active_ret_param is not None:
                            saw_cf_since_call = True
                        if in_call_arg_stores:
                            raise Failure(f"PTX module {mi}: label in `{stmt}` between argument `st.param` and `call`")
                        stmt = re.sub(r"^[A-Za-z0-9_$]+:\s*", "", stmt).strip()
                        if not stmt:
                            continue
                    if decl_re.match(stmt):
                        if in_call_arg_stores:
                            raise Failure(f"PTX module {mi}: declaration `{stmt}` between argument `st.param` and `call`")
                        # Strip directive & type/align qualifiers, collect declared names.
                        rest = re.sub(r"^\.(?:reg|param|shared|local)(?:\s+\.(?:align\s+\d+|pred|[a-z]\d+))+", "", stmt)
                        for m_d in re.finditer(r"([A-Za-z_][A-Za-z0-9_]*)(?:<(\d+)>)?(?:\[\d+\])?", rest):
                            base_n, cnt_s = m_d.group(1), m_d.group(2)
                            if cnt_s:
                                for k in range(int(cnt_s)):
                                    scopes[-1].add(f"{base_n}{k}")
                            else:
                                scopes[-1].add(base_n)
                        continue
                    # Strip leading `@pred` / `@!pred` guard and check guard register.
                    m_g = re.match(r"^@!?([A-Za-z_][A-Za-z0-9_]*)\s+(.*)", stmt)
                    if m_g:
                        g_reg = m_g.group(1)
                        if not any(g_reg in sc for sc in scopes):
                            raise Failure(f"PTX module {mi}: undeclared predicate `{g_reg}` in `{stmt}`")
                        if active_ret_param is not None:
                            saw_cf_since_call = True
                        if in_call_arg_stores:
                            raise Failure(f"PTX module {mi}: predicated instruction `{stmt}` between argument `st.param` and `call`")
                        stmt = m_g.group(2).strip()
                    # Skip opcode (first whitespace-delimited token) and check all operand registers.
                    parts = stmt.split(None, 1)
                    if len(parts) < 2:
                        continue
                    op_name, operands = parts[0], parts[1]
                    if op_name == "call":
                        in_call_arg_stores = False
                        m_cr = re.match(r"^\(([^)]*)\)", operands)
                        if m_cr:
                            if "," in m_cr.group(1):
                                raise Failure(f"PTX module {mi}: `call` has multiple return parameters (violates sm_20+ ABI): {stmt}")
                            active_ret_param = m_cr.group(1).strip()
                            saw_cf_since_call = False
                    elif op_name.startswith("st.param"):
                        if not re.search(r"\[retval(?:\+\d+)?\]", operands):
                            in_call_arg_stores = True
                    else:
                        if in_call_arg_stores:
                            raise Failure(f"PTX module {mi}: non-`st.param` instruction `{stmt}` between argument stores and `call`")
                        if op_name.startswith("bra"):
                            if active_ret_param is not None:
                                saw_cf_since_call = True
                            continue
                        if op_name.startswith("ld.param") and active_ret_param is not None:
                            if re.search(rf"\[{re.escape(active_ret_param)}(?:\+\d+)?\]", operands) and saw_cf_since_call:
                                raise Failure(f"PTX module {mi}: `ld.param` of `{active_ret_param}` after intervening control flow: {stmt}")
                    # Remove special registers (%tid.x etc.), hex/float literals, call targets.
                    cleaned = re.sub(r"%[A-Za-z0-9_.]+", " ", operands)
                    cleaned = re.sub(r"\b0[xXfFdD][0-9a-fA-F]+\b", " ", cleaned)
                    cleaned = re.sub(r"\bhelper\d+\b", " ", cleaned)
                    for m_id in ident_re.finditer(cleaned):
                        sym_n = m_id.group(1)
                        if not any(sym_n in sc for sc in scopes):
                            raise Failure(f"PTX module {mi}: undeclared symbol `{sym_n}` in `{stmt}`")

    for entry_name in ("bhop_tile_gemm_f16", "bhop_tile_flash_attn_causal"):
        start = ptx_text.find(f".visible .entry {entry_name}(")
        if start < 0:
            raise Failure(f"PTX entry {entry_name} not found")
        end = ptx_text.find("\n.visible .entry ", start + 1)
        if end < 0:
            end = ptx_text.find("\x00", start)
        body = ptx_text[start:end] if end > start else ptx_text[start:]
        total_smem = 0
        for m in re.finditer(r"\.shared\s+\.align\s+\d+\s+\.b(\d+)\s+\w+\[(\d+)\];", body):
            total_smem += (int(m.group(1)) // 8) * int(m.group(2))
        if total_smem > 49152:
            raise Failure(f"{entry_name}: static shared memory {total_smem} B exceeds 48 KiB budget")

    msl_exe = build(compiler, tmp, source, "tiles-metal", ["--kernel-target=metal"])
    with open(msl_exe, "rb") as f:
        msl_image = f.read()
    for needle in (
        b"kernel void tile_gemm_f16(",
        b"kernel void tile_flash_attn_causal(",
        b"kernel void tile_helper_wide_tg(",
        b"kernel void tile_bounds_probe(",
        b"kernel void tile_view_probe(",
        b"kernel void refactor_direct(",
        b"kernel void refactor_helper(",
        b"kernel void refactor_nested(",
        b"simdgroup_matrix<",
        b"simdgroup_multiply_accumulate(",
    ):
        if needle not in msl_image:
            raise Failure(f"tile kernel MSL missing {needle!r}")

    if sys.platform == "darwin":
        status, out, err = tool_output([msl_exe], tmp)
        if status != 0 or (out != "ok\n" and not out.startswith("no metal")):
            raise Failure(f"tile kernel Metal execution failed: {(status, out, err)!r}")
        # Verify incremental build cache round-trip preserves `explicit_geometry` & `TY_TILE`.
        cache_dir = os.path.join(tmp, "tile_cache")
        build(compiler, tmp, source, "tiles-metal-c1", ["--kernel-target=metal", f"--cache={cache_dir}"])
        msl_c2 = build(compiler, tmp, source, "tiles-metal-c2", ["--kernel-target=metal", f"--cache={cache_dir}"])
        status, out, err = tool_output([msl_c2], tmp)
        if status != 0 or (out != "ok\n" and not out.startswith("no metal")):
            raise Failure(f"cached tile kernel Metal execution failed: {(status, out, err)!r}")

    # Static diagnostics for tile[T, M, N], subgroup.mma, and subgroup-uniformity.
    bad_cases = [
        ("tile_host.bhop", "kernel-only-operation",
         "pub fn main() { let _ = tile[f32, 16, 16].zero(); }\n"),
        ("tile_bad_elem.bhop", "invalid-builtin-type-argument",
         "kernel fn k() { let _ = tile[f64, 16, 16].zero(); }\npub fn main() {}\n"),
        ("tile_bad_dim.bhop", "invalid-builtin-type-argument",
         "kernel fn k() { let _ = tile[f16, 12, 16].zero(); }\npub fn main() {}\n"),
        ("tile_bad_mma.bhop", "type-mismatch",
         "kernel fn k() {\n"
         "    let a = tile[f16, 16, 8].zero();\n"
         "    let b = tile[f16, 16, 8].zero();\n"
         "    let c = tile[f32, 16, 8].zero();\n"
         "    let _ = subgroup.mma(a, b, c);\n"
         "}\npub fn main() {}\n"),
        ("tile_wg_var.bhop", "non-kernel-type",
         "kernel fn k() {\n"
         "    @workgroup var t: tile[f32, 8, 8];\n"
         "    let _ = t;\n"
         "}\npub fn main() {}\n"),
        ("tile_wg_var_enum.bhop", "non-kernel-type",
         "enum Wrapper { Value(tile[f32, 8, 8]); Empty; }\n"
         "kernel fn k() {\n"
         "    @workgroup var t: Wrapper;\n"
         "    let _ = t;\n"
         "}\npub fn main() {}\n"),
        ("tile_div_lane.bhop", "non-uniform-workgroup-op",
         "kernel fn k(dst: []mut f32) {\n"
         "    if (subgroup.lane() == 0) {\n"
         "        let t = tile[f32, 8, 8].fill(1.0);\n"
         "        t.store(dst, 0, 8);\n"
         "    }\n"
         "}\npub fn main() {}\n"),
        ("tile_div_helper.bhop", "non-uniform-workgroup-op",
         "kernel fn h() f32 { return tile[f32, 8, 8].fill(2.0).row_sum()[0]; }\n"
         "kernel fn k(dst: []mut f32) {\n"
         "    if (subgroup.lane() == 0) { dst[0] = h(); }\n"
         "}\npub fn main() {}\n"),
        ("tile_div_bcast_lane.bhop", "non-uniform-workgroup-op",
         "kernel fn k(dst: []mut f32) {\n"
         "    let lane = subgroup.lane();\n"
         "    if (subgroup.broadcast(lane, lane) == 0) {\n"
         "        let t = tile[f32, 8, 8].fill(1.0);\n"
         "        t.store(dst, 0, 8);\n"
         "    }\n"
         "}\npub fn main() {}\n"),
        ("tile_div_fill_operand.bhop", "non-uniform-workgroup-op",
         "kernel fn k(dst: []mut f32) {\n"
         "    tile[f32, 8, 8].fill(subgroup.lane() as f32).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_load_offset.bhop", "non-uniform-workgroup-op",
         "kernel fn k(src: []f32, dst: []mut f32) {\n"
         "    tile[f32, 8, 8].load(src, subgroup.lane() as i64, 8).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_helper_operand.bhop", "non-uniform-workgroup-op",
         "kernel fn h(x: f32) f32 { return tile[f32, 8, 8].fill(x).row_sum()[0]; }\n"
         "kernel fn k(dst: []mut f32) {\n"
         "    dst[0] = h(subgroup.lane() as f32);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_closure_operand.bhop", "non-uniform-workgroup-op",
         "kernel fn apply(f: fn(f32) f32, x: f32) f32 { return f(x); }\n"
         "kernel fn k(dst: []mut f32) {\n"
         "    dst[0] = apply(fn(x) => tile[f32, 8, 8].fill(x).row_sum()[0], subgroup.lane() as f32);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_mut_param.bhop", "non-uniform-workgroup-op",
         "kernel fn set_lane(v: mut f32) { v = subgroup.lane() as f32; }\n"
         "kernel fn k(dst: []mut f32) {\n"
         "    var v: f32 = 1.0;\n"
         "    set_lane(mut v);\n"
         "    tile[f32, 8, 8].fill(v).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_early_ret.bhop", "non-uniform-workgroup-op",
         "kernel fn k(dst: []mut f32) {\n"
         "    if (subgroup.lane() == 0) { return; }\n"
         "    tile[f32, 8, 8].fill(1.0).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_row_vec.bhop", "non-uniform-workgroup-op",
         "kernel fn k(dst: []mut f32) {\n"
         "    var v = [8]f32{};\n"
         "    if (subgroup.lane() == 0) { v[0] = 1.0; }\n"
         "    tile[f32, 8, 8].fill(1.0).sub_rows(v).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_slice_desc.bhop", "non-uniform-workgroup-op",
         "kernel fn k(src: []f32, dst: []mut f32) {\n"
         "    tile[f32, 8, 8].load(src[(subgroup.lane() as i64)..], 0, 8).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_mutated_slice_read.bhop", "non-uniform-workgroup-op",
         "kernel fn k(dst: []mut f32) {\n"
         "    let i = workgroup.local_index();\n"
         "    dst[64 + i] = i as f32;\n"
         "    let v = dst[0];\n"
         "    tile[f32, 8, 8].fill(v).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_direct_array_read.bhop", "non-uniform-workgroup-op",
         "kernel fn k(dst: []mut f32) {\n"
         "    var v = [1]f32{};\n"
         "    v[0] = subgroup.lane() as f32;\n"
         "    tile[f32, 8, 8].fill(v[0]).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_helper_slice_read.bhop", "non-uniform-workgroup-op",
         "kernel fn first(v: []f32) f32 { return v[0]; }\n"
         "kernel fn k(dst: []mut f32) {\n"
         "    var v = [1]f32{};\n"
         "    v[0] = subgroup.lane() as f32;\n"
         "    tile[f32, 8, 8].fill(first(v[..])).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_closure_array_read.bhop", "non-uniform-workgroup-op",
         "kernel fn read(f: fn() f32) f32 { return f(); }\n"
         "kernel fn k(dst: []mut f32) {\n"
         "    var v = [1]f32{};\n"
         "    v[0] = subgroup.lane() as f32;\n"
         "    tile[f32, 8, 8].fill(read(fn() => v[0])).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_closure_slice_read.bhop", "non-uniform-workgroup-op",
         "kernel fn read(f: fn() f32) f32 { return f(); }\n"
         "kernel fn k(dst: []mut f32) {\n"
         "    let i = workgroup.local_index();\n"
         "    dst[64 + i] = i as f32;\n"
         "    tile[f32, 8, 8].fill(read(fn() => dst[0])).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_nested_closure_slice_read.bhop", "non-uniform-workgroup-op",
         "kernel fn read2(f: fn() f32) f32 { return f(); }\n"
         "kernel fn read1(f: fn() f32) f32 { return read2(f); }\n"
         "kernel fn k(dst: []mut f32) {\n"
         "    let i = workgroup.local_index();\n"
         "    dst[64 + i] = i as f32;\n"
         "    tile[f32, 8, 8].fill(read1(fn() => dst[0])).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_div_callback_tile_op.bhop", "non-uniform-workgroup-op",
         "kernel fn run_lane0(f: fn()) {\n"
         "    if (subgroup.lane() == 0) { f(); }\n"
         "}\n"
         "kernel fn k(dst: []mut f32) {\n"
         "    run_lane0(fn() {\n"
         "        tile[f32, 8, 8].zero().store(dst, 0, 8);\n"
         "    });\n"
         "}\npub fn main() {}\n"),
    ]
    for fname, want_slug, body in bad_cases:
        p = os.path.join(tmp, fname)
        with open(p, "w", encoding="utf-8") as f:
            f.write(body)
        status, _, records = run_bhopc(compiler, ["check", "--diagnostics=json", fname], tmp)
        slugs = [r.get("slug") for r in records]
        if status == 0 or want_slug not in slugs:
            raise Failure(f"{fname}: expected {want_slug}, got {status} {slugs!r}")

    # Branching on subgroup.index() or a trailing host scalar (explicit-geometry
    # tile kernel) is subgroup-uniform and must be accepted.
    for fname, body in (
        ("tile_ok_sg_idx.bhop",
         "kernel fn k(dst: []mut f32) {\n"
         "    if (subgroup.index() == 0) {\n"
         "        let t = tile[f32, 8, 8].fill(1.0);\n"
         "        t.store(dst, 0, 8);\n"
         "    }\n"
         "}\npub fn main() {}\n"),
        ("tile_ok_trailing_scalar.bhop",
         "kernel fn k(dst: []mut f32, enabled: i64) {\n"
         "    if (enabled == 1) {\n"
         "        let t = tile[f32, 8, 8].fill(1.0);\n"
         "        t.store(dst, 0, 8);\n"
         "    }\n"
         "}\npub fn main() {}\n"),
        ("tile_ok_fill_sg_idx.bhop",
         "kernel fn k(dst: []mut f32) {\n"
         "    tile[f32, 8, 8].fill(subgroup.index() as f32).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_ok_bcast_const.bhop",
         "kernel fn k(dst: []mut f32) {\n"
         "    let v = subgroup.broadcast(subgroup.lane() as f32, 0 as u32);\n"
         "    tile[f32, 8, 8].fill(v).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
        ("tile_ok_disjoint_slice_write.bhop",
         "kernel fn k(dst: []mut f32) {\n"
         "    let i = workgroup.local_index();\n"
         "    dst[64 + i] = i as f32;\n"
         "    tile[f32, 8, 8].fill(1.0).store(dst, 0, 8);\n"
         "}\npub fn main() {}\n"),
    ):
        p = os.path.join(tmp, fname)
        with open(p, "w", encoding="utf-8") as f:
            f.write(body)
        status, _, records = run_bhopc(compiler, ["check", "--diagnostics=json", fname], tmp)
        if status != 0 or records:
            raise Failure(f"{fname}: expected accept, got {status} {records!r}")

    # Direct CPU tile execution on both C and native backends + slice bounds check trap.
    cpu_src = os.path.join(tmp, "tile_cpu.bhop")
    with open(cpu_src, "w", encoding="utf-8") as f:
        f.write(
            "import \"std/io\";\n"
            "kernel fn scale_h(t: tile[f32, 8, 16], s: f32) tile[f32, 8, 16] { return t.scale(s); }\n"
            "kernel fn run_tile(dst: []mut f32) f32 {\n"
            "    let a = scale_h(tile[f32, 8, 16].fill(1.0), 0.5);\n"
            "    let b = tile[f32, 16, 8].fill(2.0);\n"
            "    let c = subgroup.mma(a, b, tile[f32, 8, 8].zero());\n"
            "    c.store(dst, 0, 8);\n"
            "    return c.row_sum()[0];\n"
            "}\n"
            "kernel fn alias_mma(a_in: []f32, b_in: []f32, out_a: []mut f32, out_b: []mut f32) {\n"
            "    var ta = tile[f32, 8, 8].load(a_in, 0, 8);\n"
            "    let tb = tile[f32, 8, 8].load(b_in, 0, 8);\n"
            "    ta = subgroup.mma(ta, tb, tile[f32, 8, 8].zero());\n"
            "    ta.store(out_a, 0, 8);\n"
            "    let ta2 = tile[f32, 8, 8].load(a_in, 0, 8);\n"
            "    var tb2 = tile[f32, 8, 8].load(b_in, 0, 8);\n"
            "    tb2 = subgroup.mma(ta2, tb2, tile[f32, 8, 8].zero());\n"
            "    tb2.store(out_b, 0, 8);\n"
            "}\n"
            "kernel fn empty_tile(src: []f32, dst: []mut f32) f32 {\n"
            "    let t = tile[f32, 8, 8].load_or(src, 0, 8, 0, 0, 5.0);\n"
            "    t.store_bounds(dst, 0, 8, 0, 0);\n"
            "    return t.row_sum()[0];\n"
            "}\n"
            "pub fn main() {\n"
            "    var dst = [64]f32{};\n"
            "    let rs = run_tile(mut dst[..]);\n"
            "    if (dst[0] != 16.0 || dst[1] != 16.0 || dst[63] != 16.0 || rs != 128.0) { panic(\"bad cpu tile\"); }\n"
            "    var ma = [64]f32{};\n"
            "    var mb = [64]f32{};\n"
            "    for (i in 0..64 as i64) {\n"
            "        ma[i] = ((i * 7 + 3) % 13) as f32 - 5.0;\n"
            "        mb[i] = ((i * 5 + 1) % 11) as f32 - 4.0;\n"
            "    }\n"
            "    var oa = [64]f32{};\n"
            "    var ob = [64]f32{};\n"
            "    alias_mma(ma[..], mb[..], mut oa[..], mut ob[..]);\n"
            "    for (r in 0..8 as i64) {\n"
            "        for (c in 0..8 as i64) {\n"
            "            var ref_v: f32 = 0.0;\n"
            "            for (k in 0..8 as i64) { ref_v += ma[r * 8 + k] * mb[k * 8 + c]; }\n"
            "            if (oa[r * 8 + c] != ref_v || ob[r * 8 + c] != ref_v) { panic(\"bad aliased mma\"); }\n"
            "        }\n"
            "    }\n"
            "    var emp_in = [0]f32{};\n"
            "    var emp_out = [0]f32{};\n"
            "    if (empty_tile(emp_in[..], mut emp_out[..]) != 40.0) { panic(\"bad empty tile\"); }\n"
            "    io.print(\"ok\\n\");\n"
            "}\n"
        )
    oob_src = os.path.join(tmp, "tile_oob.bhop")
    with open(oob_src, "w", encoding="utf-8") as f:
        f.write(
            "kernel fn oob_store(dst: []mut f32) {\n"
            "    let t = tile[f32, 8, 8].fill(1.0);\n"
            "    let huge_str: i64 = 0x4000000000000000;\n"
            "    t.store_bounds(dst, 0, huge_str, 3, 1);\n"
            "}\n"
            "pub fn main() {\n"
            "    var small = [16]f32{};\n"
            "    oob_store(mut small[..]);\n"
            "}\n"
        )
    for backend in ("c", "native"):
        exe = build(compiler, tmp, cpu_src, f"tile-cpu-{backend}", [f"--backend={backend}"])
        status, out, err = tool_output([exe], tmp)
        if status != 0 or out != "ok\n":
            raise Failure(f"CPU tile execution ({backend}) failed: {(status, out, err)!r}")
        oob_exe = build(compiler, tmp, oob_src, f"tile-oob-{backend}", [f"--backend={backend}"])
        status, out, err = tool_output([oob_exe], tmp)
        if status == 0 or "index-out-of-bounds" not in err:
            raise Failure(f"CPU tile OOB ({backend}) should trap index-out-of-bounds, got {(status, out, err)!r}")


def case_check_kernel_maybe(compiler, tmp):
    path = os.path.join(tmp, "kernel_maybe.bhop")
    with open(path, "w", encoding="utf-8") as f:
        f.write(
            "kernel? fn add_one(x: u32) u32 { return x + 1; }\n"
            "kernel fn bump(dst: []mut u32, i: i64) { dst[i] = add_one(dst[i]); }\n"
            "pub fn main() {}\n"
        )
    status, _, records = run_bhopc(
        compiler, ["check", "--diagnostics=json", "kernel_maybe.bhop"], tmp)
    if status != 0 or records:
        raise Failure(f"bhopc check failed on kernel? fn called from kernel: {status} {records!r}")


def case_relocated_debug_build(compiler, tmp):
    import subprocess
    from pathlib import Path

    reference = {}
    for location in ("first build", "a longer directory name"):
        root = Path(tmp) / location
        scratch = root / "temporary files"
        scratch.mkdir(parents=True)
        name = copy_source("native-x86-entry.bhop", root)
        env = dict(os.environ, TMP=str(scratch), TEMP=str(scratch), TMPDIR=str(scratch))
        result = subprocess.run(compiler + ["build", name, "--cache=cache", "-L.", "-o", "program.exe"],
                                cwd=root, env=env, capture_output=True, timeout=TIMEOUT)
        if result.returncode:
            raise Failure(result.stderr.decode(errors="replace"))
        outputs = ["program.exe"]
        if os.name == "nt":
            outputs.append("program.pdb")
        elif sys.platform == "darwin":
            outputs.append("program.exe.dSYM/Contents/Resources/DWARF/program.exe")
        artifacts = {path: (root / path).read_bytes() for path in outputs}
        for path in reference:
            if reference[path] != artifacts[path]:
                raise Failure(f"{path} differs after relocating the project and temporary directory")
        reference = artifacts


def case_native_target_objects(compiler, tmp):
    from pathlib import Path
    import struct

    name = copy_source("native-x86-entry.bhop", tmp)
    relocated = Path(tmp) / "another build directory"
    relocated.mkdir()
    copy_source("native-x86-entry.bhop", str(relocated))
    for target, fmt, machine in (("aarch64-linux", "elf", 183),
                                 ("x86_64-linux", "elf", 62),
                                 ("aarch64-macos", "macho", 0x0100000c)):
        output = Path(tmp) / (target + " \u03bb.o")
        args = ["build", name, "--backend=native", "--target=" + target,
                "--emit-obj", str(output)]
        status, _, err = tool_output(compiler + args, tmp)
        if status:
            raise Failure(f"{target} emission failed: {err}")
        data = output.read_bytes()
        other = relocated / output.name
        status, _, err = tool_output(compiler + args[:-1] + [str(other)], str(relocated))
        if status or other.read_bytes() != data:
            raise Failure(f"{target} object differs after relocating the build: {err}")
        if fmt == "elf":
            valid = (data[:6] == b"\x7fELF\x02\x01" and
                     struct.unpack_from("<HH", data, 16) == (1, machine))
        else:
            magic, cpu, _, kind = struct.unpack_from("<IIII", data)
            valid = (magic, cpu, kind) == (0xfeedfacf, machine, 1)
        if not valid:
            raise Failure(f"incorrect object header for {target}")


def case_native_windows_arm64_object(compiler, tmp):
    from pathlib import Path
    if sys.platform != "win32" or platform.machine().lower() not in ("arm64", "aarch64"):
        raise Skip("requires Windows ARM64 to execute the linked program")
    need("clang")
    root = Path(tmp)
    (root / "entry.bhop").write_text(
        'extern fn verify_arguments(a: i32, b: i32, c: i32, d: i32, e: i32, '
        'f: i32, g: i32, h: i32, i: i32) i32;\n'
        'extern fn fill_frame(p: *u8);\n'
        'let FIRST: str = "A";\nlet SECOND: str = "bc";\n'
        'pub fn main() i32 {\n'
        '    var frame = [65536]u8{};\n'
        '    unsafe { fill_frame(ptr_of(mut frame[0])); }\n'
        '    var total = frame[65535] as i32;\n'
        '    for (b in FIRST.as_bytes()) { total = total +% (b as i32); }\n'
        '    for (b in SECOND.as_bytes()) { total = total +% (b as i32); }\n'
        '    return unsafe { verify_arguments(1, 2, 3, 4, 5, 6, 7, 8, 9) } +% total;\n'
        '}\n', encoding="utf-8")
    obj = root / "entry \u03bb.obj"
    args = ["build", "entry.bhop", "--backend=native", "--opt=3", "--emit-obj", str(obj)]
    status, _, err = tool_output(compiler + args, tmp)
    if status:
        raise Failure(f"Windows ARM64 COFF emission failed: {err}")
    (root / "caller.c").write_text(
        "extern int bhop_main(void);\n"
        "extern int verify_unwind(void *);\n"
        "void fill_frame(unsigned char *p) { p[65535] = verify_unwind(__builtin_return_address(0)) ? 7 : 0; }\n"
        "int verify_arguments(int a,int b,int c,int d,int e,int f,int g,int h,int i) {\n"
        "    return a==1 && b==2 && c==3 && d==4 && e==5 && f==6 && g==7 && h==8 && i==9;\n}\n"
        "int main(void) { return bhop_main() == 7 + 'A' + 'b' + 'c' + 1 ? 0 : 1; }\n")
    status, _, err = tool_output(["clang", "-std=c11", "-fuse-ld=lld", "-Wl,/debug", "caller.c", str(obj),
                                  str(Path(__file__).with_name("windows-unwind.c").resolve()), "-o", "caller.exe"], tmp)
    if status:
        raise Failure(f"Windows ARM64 link failed: {err}")
    status, _, err = tool_output([str(root / "caller.exe")], tmp)
    if status:
        raise Failure(f"C to BunnyHopper to C call failed: {status} {err}")
    need("llvm-pdbutil")
    status, lines, err = tool_output(["llvm-pdbutil", "dump", "-l", "caller.pdb"], tmp)
    if status or "entry.bhop" not in lines:
        raise Failure(f"linked PDB lacks BunnyHopper source lines: {err}")



def case_native_windows_arm64_executable(compiler, tmp):
    from pathlib import Path
    if sys.platform != "win32" or platform.machine().lower() not in ("arm64", "aarch64"):
        raise Skip("requires Windows ARM64")
    need("clang")
    root = Path(tmp)
    (root / "main.bhop").write_text(
        'import "std/os";\nimport "std/io";\n'
        'pub fn main() i32 {\n'
        '    let args = os.args() catch panic("invalid argument");\n'
        '    if (args.len() < 2) { panic("argument required"); }\n'
        '    io.print("{}\\n", args[1]);\n'
        '    return 17;\n}\n', encoding="utf-8")
    exe = str(root / "native program.exe")
    status, _, err = tool_output(compiler + ["build", "main.bhop", "--backend=native",
                                             "--opt=3", "-o", exe], tmp)
    if status:
        raise Failure(f"Windows executable build failed: {err}")
    need("llvm-pdbutil")
    status, lines, err = tool_output(["llvm-pdbutil", "dump", "-l", str(Path(exe).with_suffix(".pdb"))], tmp)
    if status or "main.bhop" not in lines:
        raise Failure(f"native executable PDB lacks source lines: {err}")
    arg = "space and \u03bb"
    if tool_output([exe, arg], tmp) != (17, arg + "\n", ""):
        raise Failure("Windows executable did not round-trip its UTF-8 argument and exit status")
    status, out, err = tool_output([exe], tmp)
    if status != 101 or out or "argument required" not in err:
        raise Failure(f"unexpected Windows panic: {status} {out} {err}")


def windows_arm64_thread_program(compiler, tmp, basename):
    if sys.platform != "win32" or platform.machine().lower() not in ("arm64", "aarch64"):
        raise Skip("requires Windows ARM64")
    need("clang")
    source = copy_source(basename + ".bhop", tmp)
    shim = copy_source(basename + ".c", tmp)
    exe = os.path.join(tmp, basename + ".exe")
    status, _, err = tool_output(compiler + ["build", source, shim, "--backend=native", "--opt=3", "-o", exe], tmp)
    if status:
        raise Failure(f"{basename} build failed: {err}")
    status, _, err = tool_output([exe], tmp)
    if status:
        raise Failure(f"{basename} failed: {status} {err}")


def case_native_windows_arm64_thread_callback(compiler, tmp):
    windows_arm64_thread_program(compiler, tmp, "windows-thread-callback")


def case_c_windows_scoped_tasks(compiler, tmp):
    if sys.platform != "win32":
        raise Skip("requires Windows")
    need("clang")
    source = os.path.join(ROOT, "tests", "conformance", "11-concurrency", "fail-fast-worker-panic.bhop")
    exe = os.path.join(tmp, "worker.exe")
    cache = ["--cache=" + os.path.join(tmp, "cache")]
    for cache_args in ([], cache, cache):
        status, _, err = tool_output(compiler + ["build", source, "--backend=c", "-o", exe] + cache_args, tmp)
        if status:
            raise Failure(f"Windows C build failed: {err}")
        status, out, err = tool_output([exe], tmp)
        if status != 101 or out or "panic[explicit]: worker failed" not in err:
            raise Failure(f"worker panic: exit {status}, stdout {out!r}, stderr {err!r}")


def case_windows_child_process(compiler, tmp):
    if sys.platform != "win32":
        raise Skip("requires Windows")
    need("clang")
    helper = os.path.join(tmp, "child helper.exe")
    status, _, err = tool_output(["clang", "-std=c11", copy_source("windows-child-helper.c", tmp), "-o", helper], tmp)
    if status:
        raise Failure(err)
    source = copy_source("windows-child-process.bhop", tmp)
    with open(os.path.join(tmp, "input.txt"), "wb") as stream:
        stream.write(b"K")
    cwd = os.path.join(tmp, "working directory")
    os.mkdir(cwd)
    backends = ("c", "native") if platform.machine().lower() in ("arm64", "aarch64") else ("c",)
    for backend in backends:
        exe = os.path.join(tmp, "parent.exe")
        status, _, err = tool_output(compiler + ["build", source, "--backend=" + backend, "-o", exe], tmp)
        if status:
            raise Failure(f"{backend} child process build: {err}")
        status, out, err = tool_output([exe, helper, cwd], tmp)
        if status or out or err:
            raise Failure(f"{backend} child process test: {status} {out} {err}")


def case_windows_pipe_read(compiler, tmp):
    if sys.platform != "win32":
        raise Skip("requires Windows pipes")
    need("clang")
    source = copy_source("windows-pipe-read.bhop", tmp)
    shim = copy_source("windows-pipe-read.c", tmp)
    backends = ("c", "native") if platform.machine().lower() in ("arm64", "aarch64") else ("c",)
    for backend in backends:
        exe = os.path.join(tmp, "pipe-" + backend + ".exe")
        status, _, err = tool_output(compiler + ["build", source, shim, "--backend=" + backend, "-o", exe], tmp)
        if status:
            raise Failure(f"{backend} pipe build: {err}")
        status, _, err = tool_output([exe], tmp)
        if status:
            raise Failure(f"{backend} pipe test: {status} {err}")


def case_windows_readiness(compiler, tmp):
    if sys.platform != "win32":
        raise Skip("requires a Windows console and Winsock")
    import subprocess
    need("clang")
    source = copy_source("windows-readiness.bhop", tmp)
    shim = copy_source("windows-readiness.c", tmp)
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = subprocess.SW_HIDE
    backends = ("c", "native") if platform.machine().lower() in ("arm64", "aarch64") else ("c",)
    for backend in backends:
        exe = os.path.join(tmp, "readiness-" + backend + ".exe")
        status, _, err = tool_output(compiler + ["build", source, shim, "--backend=" + backend, "-o", exe], tmp)
        if status:
            raise Failure(f"{backend} readiness build: {err}")
        try:
            run = subprocess.run([exe], cwd=tmp, capture_output=True, timeout=TIMEOUT, startupinfo=startup,
                                 creationflags=subprocess.CREATE_NEW_CONSOLE)
        except subprocess.TimeoutExpired:
            raise Failure(f"{backend} readiness test timed out")
        if run.returncode:
            raise Failure(f"{backend} readiness test: {run.returncode} {run.stderr!r}")


def case_native_windows_arm64_scoped_tasks(compiler, tmp):
    windows_arm64_thread_program(compiler, tmp, "windows-scoped-tasks")


def case_native_windows_arm64_regex(compiler, tmp):
    from pathlib import Path
    if sys.platform != "win32" or platform.machine().lower() not in ("arm64", "aarch64"):
        raise Skip("requires Windows ARM64")
    need("clang")
    runner = str(Path(ROOT) / "tools/bench/re_bench")
    exe = str(Path(tmp) / "regex.exe")
    status, _, err = tool_output(compiler + ["build", runner, "--backend=native", "--opt=3", "-o", exe], tmp)
    if status:
        raise Failure(f"Windows regex build failed: {err}")

    fixture = Path(tmp) / "text \u03bb.txt"
    fixture.write_bytes(b"a\r\nb\x1aa\r\nb")
    args = [exe, "captures_all", "(a\r\nb)", str(fixture), "2"]
    status, out, err = tool_output(args, tmp)
    if status or json.loads(out)["checksum"] != 16:
        raise Failure(f"Windows binary read or regex capture failed: {out} {err}")
    for contents in (None, b"\xff"):
        if contents is None:
            fixture.unlink()
        else:
            fixture.write_bytes(contents)
        status, _, err = tool_output(args, tmp)
        if status != 101 or "read failed" not in err:
            raise Failure(f"unexpected Windows file error: {status} {err}")


def case_native_x86_object(compiler, tmp):
    need("readelf")
    name = copy_source("native-x86-entry.bhop", tmp)
    args = ["build", name, "--backend=native", "--target=x86_64-linux", "--emit-obj", "entry.o"]
    status, _, err = tool_output(compiler + args, tmp)
    if status:
        raise Failure(f"x86-64 object emission failed: {err}")
    status, out, err = tool_output(["readelf", "-rW", "entry.o"], tmp)
    if status or not all(kind in out for kind in ("R_X86_64_PLT32", "R_X86_64_PC32", "R_X86_64_64")):
        raise Failure(f"unexpected ELF relocations: {out} {err}")


def case_native_x86_rotate_and_spills(compiler, tmp):
    import re
    import shutil
    from pathlib import Path

    src = Path(tmp) / "rotmix.bhop"
    src.write_text(
        'import "std/io";\n'
        'fn mix32(x: u32, s: u32) u32 {\n'
        '    var a: u32 = 0x67452301;\n'
        '    var b: u32 = 0xefcdab89;\n'
        '    a = a +% (x ^ b).rotate_left(7);\n'
        '    b = b +% a.rotate_right(s);\n'
        '    return a ^ b.rotate_left(s);\n'
        '}\n'
        'fn mix64(x: u64, s: u32) u64 {\n'
        '    return x.rotate_left(13) ^ x.rotate_right(s);\n'
        '}\n'
        'pub fn main() {\n'
        '    io.print("{:x} {:x} {:x} {:x}\\n",\n'
        '        mix32(0x12345678, 0), mix32(0x12345678, 11),\n'
        '        mix64(0x0123456789abcdef, 0), mix64(0x0123456789abcdef, 19));\n'
        '}\n',
        encoding="utf-8",
    )
    status, _, err = tool_output(
        compiler + ["build", str(src), "--backend=native", "--target=x86_64-linux", "--opt=3", "--emit-obj", "rotmix.o"],
        tmp,
    )
    if status:
        raise Failure(f"x86-64 emit-obj failed: {err}")

    objdump = (
        shutil.which("llvm-objdump")
        or shutil.which("x86_64-linux-gnu-objdump")
        or (
            shutil.which("objdump")
            if (sys.platform == "darwin" or platform.machine().lower() in ("x86_64", "amd64"))
            else None
        )
    )
    if objdump:
        status, out, err = tool_output([objdump, "-d", "rotmix.o"], tmp)
        if status:
            raise Failure(f"objdump failed: {err}")
        if "\trol" not in out or "\tror" not in out:
            raise Failure(f"expected rol/ror instructions in x86-64 disassembly:\n{out[:1200]}")
        lines = out.splitlines()
        for prev, cur in zip(lines, lines[1:]):
            m = re.search(r"\tmovl\s+(%\w+),\s+\1$", cur)
            if m and re.search(r"\tmovl\s+\$[^,]+,\s+" + re.escape(m.group(1)) + r"$", prev):
                raise Failure(f"unexpected no-op movl after 32-bit constant:\n{prev}\n{cur}")

    need_native_host()
    c_exe = build(compiler, tmp, str(src), "rotmix-c", ["--backend=c", "--opt=3"])
    c_res = tool_output([c_exe], tmp)
    if c_res[0] != 0:
        raise Failure(f"c backend failed: {c_res!r}")
    for opt in (1, 3):
        n_exe = build(compiler, tmp, str(src), f"rotmix-n{opt}", ["--backend=native", f"--opt={opt}"])
        n_res = tool_output([n_exe], tmp)
        if n_res != c_res:
            raise Failure(f"native --opt={opt} mismatch: got {n_res!r}, want {c_res!r}")


def case_native_x86_entry(compiler, tmp):
    if sys.platform != "linux" or platform.machine().lower() not in ("x86_64", "amd64"):
        raise Skip("requires a Linux x86-64 host")
    name = copy_source("native-x86-entry.bhop", tmp)
    exe = build(compiler, tmp, name, "entry", ["--backend=native"])
    result = tool_output([exe], tmp)
    if result != (42, "hello from x86\n", ""):
        raise Failure(f"unexpected native entry result {result!r}")


def need_native_host():
    if (sys.platform, platform.machine().lower()) == ("linux", "x86_64"):
        return
    if platform.machine().lower() not in ("arm64", "aarch64") or sys.platform not in ("darwin", "linux"):
        raise Skip("requires a supported native host")


def case_native_range_values(compiler, tmp):
    need_native_host()
    name = copy_source("native-range-values.bhop", tmp)
    expected = (
        "2 0\n"
        "-5 5 true 4\ntrue false\n5 2 -1 -4 \n5\n"
        "5 -5 true 0\nfalse false\n\n99\n"
        "9223372036854775807\n"
        "-7 65\n"
        "-42 123 -42 123\n"
    )
    panics = {
        "length-overflow": "conversion-out-of-range",
        "divide-zero": "division-by-zero",
        "divide-overflow": "integer-overflow",
        "float-nan": "conversion-out-of-range",
        "float-neg-unsigned": "conversion-out-of-range",
    }
    for backend, opt in (("c", 1), ("native", 1), ("native", 3)):
        mode = f"{backend} --opt={opt}"
        exe = build(compiler, tmp, name, "range-values", [f"--backend={backend}", f"--opt={opt}"])
        status, out, err = tool_output([exe], tmp)
        if (status, out, err) != (0, expected, ""):
            raise Failure(f"{mode}: unexpected range results: {status}, {out!r}, {err!r}")
        for argument, kind in panics.items():
            status, out, err, timed_out = conf.run_process([exe, argument], TIMEOUT, cwd=tmp)
            panic = conf.panic_lines(err)
            if timed_out or status != 101 or out or not panic or panic[0] != kind:
                raise Failure(f"{mode} {argument}: expected panic[{kind}], got {status}, {out!r}, {err!r}")


def case_native_logscan(compiler, tmp):
    """Exercise ranges, stable sorting, and copied error payloads together."""
    need_native_host()
    sample = os.path.join(ROOT, "samples", "logscan")
    with open(os.path.join(sample, "expected.txt"), "rb") as expected_file:
        expected = expected_file.read()
    for variant in ("a", "b"):
        exe = build(compiler, tmp, os.path.join(sample, variant), "logscan",
                    ["--backend=native", "--opt=3"])
        status, out, err, timed_out = conf.run_process(
            [exe, os.path.join(sample, "sample.log")], TIMEOUT, cwd=tmp)
        if timed_out or status != 0 or err:
            raise Failure(f"logscan/{variant} failed with status {status}: {err!r}")
        if out != expected:
            raise Failure(conf.first_difference(f"logscan/{variant} stdout", expected, out))


def case_opt3_symbols(compiler, tmp):
    """An --opt=3 build keeps the debug information contract: each function
    of the program has its BunnyHopper symbol, and none holds a space."""
    need("nm")
    name = write_levels(tmp, 0)
    names = defined_symbols(build(compiler, tmp, name, "levels", ["--opt=3"]),
                            tmp)
    problems = ["no symbol %r in the --opt=3 build" % s
                for s in LEVEL_SYMBOLS if s not in names]
    spaced = sorted(s for s in names
                    if s.startswith(("levels.", "std/")) and " " in s)
    if spaced:
        problems.append("%d BunnyHopper symbols of the --opt=3 build hold a "
                        "space, such as %s"
                        % (len(spaced), ", ".join(repr(s) for s in spaced[:3])))
    if problems:
        raise Failure("; ".join(problems))


def case_opt_levels_cached(compiler, tmp):
    """The level is part of a cached build's key: with one cache, builds at
    --opt=1, --opt=3 and --opt=1 again are each byte for byte the build of
    that level with an empty cache (7.1, 7.4), and each runs correctly.
    --opt=1 is the default, so it builds what no option builds. Changing
    only the level checks nothing again (7.3 rule 3)."""
    name = write_levels(tmp, 0)

    def built(*extra):
        with open(build(compiler, tmp, name, "levels", extra), "rb") as f:
            return f.read()

    # The references, each built with an empty cache of its own.
    plain = built("--cache=empty-default")
    one = built("--opt=1", "--cache=empty-1")
    three = built("--opt=3", "--cache=empty-3")
    problems = []
    if one != plain:
        problems.append("--opt=1, the default, builds another executable "
                        "than a build without --opt")
    after = ["an empty cache", "an --opt=1 build",
             "--opt=1 and --opt=3 builds"]
    for n, level in enumerate(("1", "3", "1")):
        log = "build%d.log" % n
        got = built("--opt=" + level, "--cache=cache", "--build-log=" + log)
        want = one if level == "1" else three
        if got != want:
            problems.append(
                "build %d, --opt=%s with the cache after %s, is not the "
                "--opt=%s build with an empty cache (%s)"
                % (n + 1, level, after[n], level,
                   "it is the --opt=1 build" if got == one else
                   "it is the --opt=3 build" if got == three else
                   "it differs from both"))
        problems += level_problems(os.path.join(tmp, "levels"), tmp,
                                   "build %d (--opt=%s, cached)"
                                   % (n + 1, level), 0)
        if n == 0:
            continue
        with open(os.path.join(tmp, log), encoding="utf-8") as f:
            checked = sorted(
                e.get("decl") for e in (json.loads(raw) for raw in f
                                        if raw.strip())
                if e.get("event") == "check" and e.get("module") == ".")
        if checked:
            problems.append("build %d, --opt=%s on files an earlier run "
                            "checked, checked %s again (7.3 rule 3)"
                            % (n + 1, level, ", ".join(checked)))
    if problems:
        raise Failure("; ".join(problems))


def case_inherited_streams(compiler, tmp):
    """A platform regression, not an independently authored conformance case."""
    name = copy_source("streams.bhop", tmp)
    exe = build(compiler, tmp, name, "streams")
    status, out, err, timed_out, _ = conf.run_program([exe], conf.RUN_TIMEOUT, cwd=tmp)
    if timed_out or status != 0 or out != b"default inherited\nexplicit inherited\n" \
            or err != b"inherited stderr\n":
        raise Failure("inherited streams: status=%s timeout=%s stdout=%r stderr=%r"
                      % (status, timed_out, out, err))


def case_symbol_macros(compiler, tmp):
    """The fallback C emits quoted GCC asm names on both ELF and Mach-O.
    Exercise each preprocessor branch even when only Clang is installed;
    this checks labels, not execution of another compiler's backend."""
    need("cc")
    name = copy_source("levels.bhop", tmp)
    build(compiler, tmp, name, "macro-probe", ["--emit-c", "generated.c"])
    with open(os.path.join(tmp, "generated.c"), encoding="utf-8") as f:
        preamble = f.read().split('#include "bhop_rt.h"', 1)[0]
    probe = os.path.join(tmp, "symbol-macros.c")
    with open(probe, "w", encoding="utf-8") as f:
        f.write(preamble + '\nvoid quoted(void) BHOP_SYMQ("module.fn#1[i64]");\n'
                'void plain(void) BHOP_SYM("module.work");\n')
    for macho in (False, True):
        for clang in (False, True):
            command = ["cc", "-E", "-P", "-x", "c", "-U__APPLE__", "-U__clang__"]
            if macho:
                command.append("-D__APPLE__=1")
            if clang:
                command.append("-D__clang__=1")
            status, out, err = tool_output(command + [probe], tmp)
            if status != 0:
                raise Failure("symbol macro preprocessing failed: " + err)
            labels = re.findall(r'__asm__\(([^;]+?)\)(?=\s*(?:__attribute__|;))', out)
            labels = ["".join(ast.literal_eval(token) for token in
                             re.findall(r'"(?:\\.|[^"\\])*"', label))
                      for label in labels]
            prefix = "_" if macho else ""
            quoted = prefix + "module.fn#1[i64]"
            if not clang:
                quoted = '"' + quoted + '"'
            expected = [quoted, prefix + "module.work"]
            if labels != expected:
                raise Failure("Mach-O=%s Clang=%s: labels %r, expected %r"
                              % (macho, clang, labels, expected))


def case_dsym_cached(compiler, tmp):
    """Mach-O debug bundles survive deleted outputs and cache replay, with
    valid rewritten DWARF names/lines and an executable-matching UUID."""
    if sys.platform != "darwin":
        raise Skip("dSYM bundles are a Mach-O artifact")
    dwarfdump = llvm_tool("llvm-dwarfdump")
    name = copy_source("levels.bhop", tmp)
    extra = ["--opt=debug", "--cache=cache"]
    for round in range(3):
        # The second output has another basename: the DWARF member must
        # be restored under that basename, not the cached original one.
        output = "debug-a" if round == 0 else "debug-b"
        exe = os.path.join(tmp, output)
        if os.path.exists(exe):
            os.unlink(exe)
        shutil.rmtree(exe + ".dSYM", ignore_errors=True)
        build(compiler, tmp, name, output, extra)
        member = os.path.join(exe + ".dSYM", "Contents", "Resources", "DWARF", output)
        if not os.path.isfile(member) or not os.path.getsize(member):
            raise Failure("build %d did not create %s" % (round, member))
        status, out, err = tool_output([dwarfdump, "--verify", member], tmp)
        if status != 0:
            raise Failure("build %d has invalid DWARF: %s %s" % (round, out[-800:], err[-800:]))
        status, info, err = tool_output([dwarfdump, "--debug-info", member], tmp)
        if status != 0 or not re.search(r'DW_AT_name\s+\("levels\.collatz"\)', info) \
                or not re.search(r'DW_AT_name\s+\("start"\)', info):
            raise Failure("build %d lost function/parameter debug names: %s" % (round, err))
        uuids = []
        for path in (exe, member):
            status, out, err = tool_output([dwarfdump, "--uuid", path], tmp)
            match = re.search(r"UUID: ([0-9A-F-]+)", out)
            if status != 0 or not match:
                raise Failure("cannot read UUID of %s: %s" % (path, err))
            uuids.append(match.group(1))
        if uuids[0] != uuids[1]:
            raise Failure("build %d restored a dSYM for another executable" % round)


# --------------------------------------------------------------------------
# Cross-module inlining (DESIGN.md 9.9): with the cache, each module is a C
# file of its own, and the file of a module that calls an `@inline`
# function of another holds a copy of it, at every level but debug. So the
# call can be inlined, and editing the function's body compiles the
# callers' files again, while editing another body does not. The build
# log's `x-compile` events name the modules whose C files were compiled.

def calls_in(exe, tmp, caller):
    """The symbols that the code of function `caller` calls."""
    objdump = llvm_tool("llvm-objdump") if sys.platform == "darwin" else "objdump"
    status, out, err = tool_output([objdump, "-d", "--no-show-raw-insn", exe], tmp)
    if status != 0:
        raise Failure("objdump failed: %s" % err.strip()[:400])
    callees, inside, seen = set(), False, False
    for raw in out.splitlines():
        m = re.match(r"^[0-9a-f]+ <(.*)>:$", raw)
        if m:
            symbol = m.group(1)
            if sys.platform == "darwin" and symbol.startswith("_"):
                symbol = symbol[1:]
            inside = symbol == caller
            seen |= inside
            continue
        t = re.search(r"\b(call|bl)\w*\s+(?:0x)?[0-9a-f]+ <([^>+]+)>", raw)
        if inside and t:
            callee = t.group(2)
            if sys.platform == "darwin" and callee.startswith("_"):
                callee = callee[1:]
            callees.add(callee)
    if not seen:
        raise Failure("objdump shows no function %s" % caller)
    return callees


def compiled_modules(log):
    with open(log, encoding="utf-8") as f:
        return sorted(e.get("module") for e in (json.loads(raw) for raw in f
                                                if raw.strip())
                      if e.get("event") == "x-compile"
                      and not str(e.get("module")).startswith("std"))


def case_inline_across_modules(compiler, tmp, name="inlining"):
    """At the default level, main's code has no call of the `@inline`
    util.scale, and an edit of its body compiles main's module again, an
    edit of util.plain's only util; with --opt=debug the call stays, and
    an edit of util.scale compiles util only. The output follows every
    edit."""
    need("objdump")
    src = os.path.join(tmp, name)
    shutil.copytree(os.path.join(HERE, name), src)
    util = os.path.join(src, "util", "util.bhop")

    def edit(old, new):
        with open(util, encoding="utf-8") as f:
            text = f.read()
        if text.count(old) != 1:
            raise Failure("test error: %r is not once in util.bhop" % old)
        with open(util, "w", encoding="utf-8") as f:
            f.write(text.replace(old, new))

    problems = []
    for level in ("default", "debug"):
        extra = [] if level == "default" else ["--opt=debug"]
        what = "the %s build" % ("default" if level == "default"
                                 else "--opt=debug")
        steps = [(None, b"14950 14949\n", None),
                 (("x * 3 + 1", "x * 3 + 2"), b"15050 15049\n",
                  [".", "util"] if level == "default" else ["util"]),
                 (("x - 1", "x - 2"), b"15050 15048\n", ["util"])]
        for n, (change, want, compiled) in enumerate(steps):
            if change:
                edit(*change)
            log = os.path.join(tmp, "%s%d.log" % (level, n))
            exe = build(compiler, tmp, name, "prog",
                        extra + ["--cache=cache-" + level,
                                 "--build-log=" + log])
            status, out, err = run_exe(exe, tmp)
            if (status, err) != (0, want):
                problems.append("%s, step %d: expected stderr %r, got "
                                "status %s, stderr %r"
                                % (what, n, want, status, err))
            if compiled is not None and compiled_modules(log) != compiled:
                problems.append("%s, step %d (%s): expected the C files of "
                                "%s compiled, got %s"
                                % (what, n, " to ".join(change),
                                   ", ".join(compiled),
                                   ", ".join(compiled_modules(log)) or "none"))
            if n == 0:
                calls = "util.scale" in calls_in(exe, tmp, name + ".main")
                if calls != (level == "debug"):
                    problems.append("%s: main %s util.scale" % (
                        what, "calls" if calls else "does not call"))
        edit("x * 3 + 2", "x * 3 + 1")
        edit("x - 2", "x - 1")
    if problems:
        raise Failure("; ".join(problems))


def case_inline_across_modules_extern(compiler, tmp):
    """The same as inline-across-modules for a program that calls C: main
    imports std/os, and util.scale calls a C function util declares with
    `extern fn` (spec 13.4, DESIGN.md 9.9)."""
    case_inline_across_modules(compiler, tmp, "inlining-extern")


def events(log, kinds):
    with open(log, encoding="utf-8") as f:
        return [e for e in (json.loads(raw) for raw in f if raw.strip())
                if e.get("event") in kinds]


def case_extern_noop_rebuild(compiler, tmp):
    """The same build again of a program that calls C functions, its own
    `extern fn` and those of std/os, generates and links nothing, in no
    module, the standard library's included, and checks nothing and
    computes no interface in its own modules (test-contract 7.3). As in
    the build scenarios (test-contract 7.5), the checks and interfaces of
    the standard library's modules are not examined."""
    shutil.copytree(os.path.join(HERE, "inlining-extern"),
                    os.path.join(tmp, "inlining-extern"))
    want = b"14950 14949\n"
    for n in range(3):
        log = os.path.join(tmp, "noop%d.log" % n)
        exe = build(compiler, tmp, "inlining-extern", "prog",
                    ["--cache=cache", "--build-log=" + log])
        status, out, err = run_exe(exe, tmp)
        if (status, err) != (0, want):
            raise Failure("build %d: expected stderr %r, got status %s, "
                          "stderr %r" % (n, want, status, err))
        work = [e for e in events(log, ("check", "codegen", "link", "interface"))
                if e["event"] in ("codegen", "link")
                or not e.get("module", "").startswith("std/")]
        if n > 0 and work:
            raise Failure("build %d of the same files: %s" % (
                n, ", ".join(sorted(set("%s %s:%s" % (
                    e["event"], e.get("module"), e.get("decl", ""))
                    for e in work)))[:600]))


# --------------------------------------------------------------------------
# Reachable code (test-contract 7.3, rule 4): a build need not generate a
# function nothing the program runs reaches. bhopc generates only what
# `main` and the `@export` functions reach (DESIGN.md 6.2, 9.14). The
# functions of reach/ marked `root:` are reached in one way each, those
# marked `unreached:` in none. The generated C names each function it
# defines in a string: its symbol.

REACHED = [
    "reach.main", "reach.Square.area", "reach.Temp.format",
    "reach.Guard.drop", "reach.make_limit", "reach.exported",
    "reach.tripled", "reach.in_task", "reach.halve", "util.show",
    "util.pick[i32]",
]
UNREACHED = [
    "reach.unreached", "reach.Square.perimeter", "util.unused",
    "util.pick[u16]", "util.later", "util.deeper",
]
REACH_OUT = (b"area 9\n21C 7\n15\n105\n[0.5, 1.5]\nextra %s 4\n"
             b"guard 1\ndrop 1\n")


def case_reachable_code(compiler, tmp):
    """The generated C defines each function of reach/ marked `root:` and
    none marked `unreached:`, and the executable has the symbol of the
    `@export` function. With the cache, an edit of main that calls a
    function of util, which is not edited, generates it and the function
    it calls, and compiles the C files of both modules; reverting the
    edit compiles nothing and links the executable of the first build."""
    need("nm")
    src = os.path.join(tmp, "reach")
    shutil.copytree(os.path.join(HERE, "reach"), src)
    main = os.path.join(src, "main.bhop")
    problems = []
    exe = build(compiler, tmp, "reach", "plain", ["--emit-c", "reach.c"])
    with open(os.path.join(tmp, "reach.c"), encoding="utf-8") as f:
        text = f.read()
    problems += ["the generated C does not define %s" % s
                 for s in REACHED if '"%s"' % s not in text]
    problems += ["the generated C defines %s, which nothing reaches" % s
                 for s in UNREACHED if '"%s"' % s in text]
    status, out, err = run_exe(exe, tmp)
    if (status, out) != (0, REACH_OUT % b"0"):
        problems.append("expected output %r, got status %s, output %r"
                        % (REACH_OUT % b"0", status, out))

    def edit(old, new):
        with open(main, encoding="utf-8") as f:
            text = f.read()
        if text.count(old) != 1:
            raise Failure("test error: %r is not once in main.bhop" % old)
        with open(main, "w", encoding="utf-8") as f:
            f.write(text.replace(old, new))

    plain, later = "let extra: i64 = 0;", "let extra = util.later();"
    steps = [(None, b"0", None, []),
             ((plain, later), b"42", [".", "util"], ["util.later", "util.deeper"]),
             ((later, plain), b"0", [], [])]
    exes = []
    for n, (change, extra, compiled, now) in enumerate(steps):
        if change:
            edit(*change)
        log = os.path.join(tmp, "reach%d.log" % n)
        exe = build(compiler, tmp, "reach", "cached%d" % n,
                    ["--cache=cache", "--build-log=" + log, "--opt=debug"])
        with open(exe, "rb") as f:
            exes.append(f.read())
        status, out, err = run_exe(exe, tmp)
        if (status, out) != (0, REACH_OUT % extra):
            problems.append("cached step %d: expected output %r, got "
                            "status %s, output %r"
                            % (n, REACH_OUT % extra, status, out))
        names = defined_symbols(exe, tmp)
        if "reach_exported" not in names:
            problems.append("cached step %d: no symbol reach_exported" % n)
        problems += ["cached step %d: the executable defines %s, which "
                     "nothing reaches" % (n, s)
                     for s in UNREACHED if s in names and s not in now]
        problems += ["cached step %d: the executable does not define %s"
                     % (n, s) for s in now if s not in names]
        if compiled is not None and compiled_modules(log) != compiled:
            problems.append("cached step %d: expected the C files of %s "
                            "compiled, got %s"
                            % (n, ", ".join(compiled) or "none",
                               ", ".join(compiled_modules(log)) or "none"))
    if exes[2] != exes[0]:
        problems.append("reverting the edit links another executable than "
                        "the first build")
    if problems:
        raise Failure("; ".join(problems))


def case_lexical_forward(compiler, tmp):
    """A read through a writer passes a large referent by address, while an
    overlapping mutable argument still requires a snapshot."""
    name = copy_source("lexical-forward.bhop", tmp)
    exe = build(compiler, tmp, name, "lexical-forward", ["--emit-c", "forward.c"])
    status, out, err = run_exe(exe, tmp)
    if (status, out, err) != (0, b"7 7 9\n", b""):
        raise Failure("expected the overlapping call to preserve the read snapshot, got %r" %
                      ((status, out, err),))
    with open(os.path.join(tmp, "forward.c"), encoding="utf-8") as f:
        if not re.search(r"_Buffer_peek\(BHOP_ARG\([^;]*\.f_buffer\)\)", f.read()):
            raise Failure("the read receiver was not passed directly through the lexical field")


class environ_set:
    """Sets environment variables for the compiler runs of a with block."""

    def __init__(self, **values):
        self.values, self.saved = values, {}

    def __enter__(self):
        for k, v in self.values.items():
            self.saved[k] = os.environ.get(k)
            os.environ[k] = v

    def __exit__(self, *exc):
        for k, v in self.saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v


# Fails when it compiles a C file of a module (DESIGN.md 9.9), not when it
# probes or links; else runs the C compiler named by $FAILING_CC_REAL.
FAILING_CC = """#!/bin/sh
for a in "$@"; do
  case "$a" in
    *.c) case "$*" in *" -S "*|*" -c "*)
           case "$a" in */bhop_rt.c) ;; *)
             echo "failing-cc: refusing $a" >&2; exit 1;; esac;; esac;;
  esac
done
exec $FAILING_CC_REAL "$@"
"""


def case_parallel_compiles(compiler, tmp):
    """A cached build compiles its modules in parallel (DESIGN.md 9.9):
    with one compile at a time and with eight, the executable is the same
    and the modules compiled are the same, and when the C compiler fails
    on every module, standard error holds one tool failure."""
    shutil.copytree(os.path.join(HERE, "inlining"),
                    os.path.join(tmp, "inlining"))
    exes, logs = [], []
    for jobs in ("1", "8"):
        log = os.path.join(tmp, "jobs%s.log" % jobs)
        with environ_set(BHOPC_JOBS=jobs):
            exe = build(compiler, tmp, "inlining", "prog" + jobs,
                        ["--cache=cache" + jobs, "--build-log=" + log])
        with open(exe, "rb") as f:
            exes.append(f.read())
        logs.append(compiled_modules(log))
    if exes[0] != exes[1]:
        raise Failure("BHOPC_JOBS=1 and BHOPC_JOBS=8 built different "
                      "executables")
    if logs[0] != logs[1] or not logs[0]:
        raise Failure("BHOPC_JOBS=1 compiled %s, BHOPC_JOBS=8 %s"
                      % (", ".join(logs[0]) or "none",
                         ", ".join(logs[1]) or "none"))
    cc = os.path.join(tmp, "failing-cc")
    with open(cc, "w") as f:
        f.write(FAILING_CC)
    os.chmod(cc, 0o755)
    with environ_set(BHOPC_JOBS="8", CC=cc,
                     FAILING_CC_REAL=os.environ.get("CC", "cc")):
        status, _, records = run_bhopc(
            compiler, ["build", "inlining", "-o", "bad", "--cache=cache-bad",
                       "--diagnostics=json"], tmp)
    one_fatal(records, status, "c-compiler-failed")


def coptions_key_steps(compiler, tmp, steps):
    """Builds coptions-key with one cache and the c-options of each step,
    (options, expected stderr, whether no declaration may be checked or
    generated); returns what went wrong."""
    problems = []
    for n, (flags, want, again) in enumerate(steps):
        log = os.path.join(tmp, "flags%d.log" % n)
        try:
            exe = build(compiler, tmp, "coptions-key", "prog",
                        flags + ["--cache=cache", "--build-log=" + log])
        except Failure as e:
            problems.append(str(e).split("\n")[0])
            continue
        status, out, err = run_exe(exe, tmp)
        if (status, err) != (0, want):
            problems.append("%s: expected stderr %r, got status %s, "
                            "stderr %r" % (" ".join(flags), want, status, err))
        if again and events(log, ("check", "codegen")):
            problems.append("%s: checked or generated code, though no "
                            "declaration was edited" % " ".join(flags))
    return problems


def case_coptions_key(compiler, tmp):
    """-L and -l options choose the library the program links
    (test-contract 1, `<c-options>`); builds with one cache and different
    options each run what a build from scratch with those options runs
    (test-contract 7.1), and the program's declarations, which no step
    edits, are not checked or generated again (7.3)."""
    need("cc", "ar")
    shutil.copytree(os.path.join(HERE, "coptions-key"),
                    os.path.join(tmp, "coptions-key"))
    cc = os.environ.get("CC", "cc").split()
    for name in ("one", "two"):
        d = os.path.join(tmp, "coptions-key", name)
        for cmd in (cc + ["-c", "val.c", "-o", "val.o"],
                    ["ar", "rcs", "libval.a", "val.o"]):
            status, out, err = tool_output(cmd, d)
            if status != 0:
                raise Failure("test error: %s failed: %s"
                              % (" ".join(cmd), err.strip()))
    one = ["-L", "coptions-key/one", "-lval"]
    two = ["-Lcoptions-key/two", "-l", "val"]
    problems = coptions_key_steps(compiler, tmp, [
        (one, b"10\n", None), (two, b"20\n", True),
        (one, b"10\n", True), (two, b"20\n", True)])
    if problems:
        raise Failure("; ".join(problems))


def case_csource_key(compiler, tmp):
    """A path ending in `.c` names a C source file that is compiled and
    linked with the program (test-contract 1, `<c-options>`); builds with
    one cache and different C files each run what a build from scratch
    with that file runs (test-contract 7.1), and the program's
    declarations, which no step edits, are not checked or generated again
    (7.3)."""
    shutil.copytree(os.path.join(HERE, "coptions-key"),
                    os.path.join(tmp, "coptions-key"))
    one, two = ["coptions-key/one/val.c"], ["coptions-key/two/val.c"]
    problems = coptions_key_steps(compiler, tmp, [
        (one, b"10\n", None), (two, b"20\n", True),
        (one, b"10\n", True), (two, b"20\n", True)])
    if problems:
        raise Failure("; ".join(problems))


def case_opt_invalid(compiler, tmp):
    """A level other than 1, 2, 3 and debug is a usage error."""
    name = write_levels(tmp, 0)
    problems = []
    for bad in ("--opt=0", "--opt=4", "--opt=fast", "--opt="):
        status, _, records = run_bhopc(
            compiler, ["build", name, "-o", "levels", "--diagnostics=json",
                       bad], tmp)
        try:
            one_fatal(records, status, "usage")
        except Failure as e:
            problems.append("%s: %s" % (bad, e))
    if problems:
        raise Failure("; ".join(problems))


def case_lto_modes(compiler, tmp):
    """The LTO flags are build-only, opt-in, and keyed in a shared cache."""
    name = "lto.bhop"
    source = os.path.join(tmp, name)
    def write(value):
        with open(source, "w") as f:
            f.write("pub fn main() i32 { return %d; }\n" % value)

    write(7)
    for flag in ("--lto", "--lto-incremental"):
        status, _, records = run_bhopc(
            compiler, ["check", name, flag, "--diagnostics=json"], tmp)
        one_fatal(records, status, "usage")

    # A selected toolchain may deliberately lack LTO. Probe the build and
    # exercise the supported modes, including the shared memo boundary.
    def built(flag, value, cache):
        extra = [flag] if flag else []
        extra += cache
        cmd = ["build", name, "-o", "lto", "--opt=3", "--diagnostics=json", *extra]
        status, _, records = run_bhopc(compiler, cmd, tmp)
        if flag and status == 2 and len(records) == 1 and records[0].get("slug") == "usage":
            return None
        if status != 0 or records:
            raise Failure("LTO build (%s) failed: %s" % (flag, records))
        output = os.path.join(tmp, "lto")
        if run_exe(output, tmp) != (value, b"", b""):
            raise Failure("LTO build (%s) did not run the current program" % flag)
        with open(output, "rb") as f:
            return f.read()

    shared = ["--cache=shared cache"]
    base = built(None, 7, shared)
    lto = built("--lto", 7, shared)
    if lto is None:
        raise Skip("C compiler and linker lack LTO")
    if lto == base or built(None, 7, shared) != base or built("--lto", 7, shared) != lto:
        raise Failure("ordinary and LTO builds alias in the shared cache")
    if built("--lto", 7, []) is None:
        raise Failure("LTO with a cache works but an uncached LTO build fails")

    # These exercise quoted cleanup clones and cold symbols in GCC LTO.
    for fixture, extra in (("oversized-stack-frame.bhop", []),
                           ("main-stack-overflow.bhop", shared)):
        shutil.copyfile(os.path.join(ROOT, "tests", "conformance", "11-concurrency", fixture),
                        os.path.join(tmp, fixture))
        build(compiler, tmp, fixture, "stack-lto", ["--opt=3", "--lto", *extra])

    incremental = built("--lto-incremental", 7, [])
    if incremental is None:
        return   # GCC before 15 and linkers without a native LTO cache
    caches = [os.path.join(tmp, ".bhop-cache", "lto-" + cc) for cc in ("clang", "gcc")]
    if not any(os.path.isdir(path) and os.listdir(path) for path in caches):
        raise Failure("incremental LTO did not populate its backend cache")
    if built("--lto-incremental", 7, []) != incremental:
        raise Failure("a warm incremental LTO build changed the executable")
    write(19)
    if built("--lto-incremental", 19, []) is None:
        raise Failure("incremental LTO failed after a source edit")


def case_gcc_lto_names(compiler, tmp):
    """ELF symbols and inline frames retain their BunnyHopper names under GCC LTO."""
    if sys.platform != "linux":
        raise Skip("GCC ELF LTO naming is tested on Linux")
    cc = (os.environ.get("CC") or "cc").split()
    status, macros, _ = tool_output(cc + ["-dM", "-E", "-x", "c", "/dev/null"], tmp)
    if status or "#define __GNUC__ " not in macros or "#define __clang__ " in macros:
        raise Skip("the selected C compiler is not GCC")
    need("nm", "objdump", "addr2line")
    name = copy_source("lto-names.bhop", tmp)
    for flag in ("--lto", "--lto-incremental"):
        args = ["build", name, "-o", "lto-names", "--opt=3", flag,
                "--cache=names-cache", "--diagnostics=json"]
        status, _, records = run_bhopc(compiler, args, tmp)
        if status == 2 and len(records) == 1 and records[0].get("slug") == "usage":
            if flag == "--lto":
                raise Skip("GCC lacks LTO")
            return  # Incremental LTO requires GCC 15 or later.
        if status or records:
            raise Failure("GCC %s build failed: %s" % (flag, records))
        exe = os.path.join(tmp, "lto-names")
        if run_exe(exe, tmp) != (8, b"", b""):
            raise Failure("GCC %s executable returned the wrong result" % flag)
        scale = sorted(n for n in defined_symbols(exe, tmp) if n.startswith("lto-names.scale[i32,i64]"))
        if not scale:
            raise Failure("GCC %s lost the generic symbol name" % flag)
        status, assembly, err = tool_output(["objdump", "-d", "--disassemble=" + scale[0], exe], tmp)
        if status:
            raise Failure("objdump failed: " + err)
        addresses = re.findall(r"^\s*([0-9a-f]+):", assembly, re.MULTILINE)
        if not addresses:
            raise Failure("objdump found no instructions for " + scale[0])
        status, frames, err = tool_output(["addr2line", "-f", "-i", "-e", exe, *addresses], tmp)
        if status or "lto-names.increment" not in frames.splitlines() or "lto-names.bhop:" not in frames:
            raise Failure("GCC %s lost the inlined BunnyHopper frame: %s%s" % (flag, frames, err))


def case_project_manifest(compiler, tmp):
    import subprocess
    from pathlib import Path
    root = Path(tmp)

    def run_in(args, cwd):
        return subprocess.run(compiler + args, cwd=str(cwd), capture_output=True, text=True, timeout=60)

    # 1. `bhopc init` on empty directory -> executable project + `bhopc build` (no path)
    app_dir = root / "hello-app"
    r = run_in(["init", str(app_dir)], root)
    if r.returncode != 0:
        raise Failure(f"init empty app failed: {r.stderr}")
    if not (app_dir / "bhop.manifest").exists() or not (app_dir / "src" / "main.bhop").exists():
        raise Failure("init empty app did not create bhop.manifest and src/main.bhop")
    r = run_in(["build"], app_dir)
    if r.returncode != 0:
        raise Failure(f"manifest build of scaffolded app failed: {r.stderr}")
    exe = app_dir / "build" / "hello-app"
    if not exe.exists():
        raise Failure(f"expected built binary at {exe}")
    out = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
    if out.returncode != 0 or "hello from hello-app" not in out.stdout:
        raise Failure(f"scaffolded app output mismatch: rc={out.returncode} out={out.stdout!r}")

    # 2. `bhopc init --lib` on empty directory -> library project checked without main()
    lib_dir = root / "mylib"
    r = run_in(["init", str(lib_dir), "--lib"], root)
    if r.returncode != 0:
        raise Failure(f"init empty lib failed: {r.stderr}")
    r = run_in(["check"], lib_dir)
    if r.returncode != 0:
        raise Failure(f"manifest check of library failed: {r.stderr}")

    # 3. `bhopc init --dry-run` guesses existing multi-target tree + unresolved imports
    guess_dir = root / "guessproj"
    (guess_dir / "src" / "util").mkdir(parents=True)
    (guess_dir / "cmd" / "cli").mkdir(parents=True)
    (guess_dir / "cmd" / "worker").mkdir(parents=True)
    (guess_dir / "src" / "util" / "util.bhop").write_text("pub fn answer() i64 { return 42; }\n")
    (guess_dir / "cmd" / "cli" / "main.bhop").write_text(
        'import "extlib/core";\npub fn main() {}\n'
    )
    (guess_dir / "cmd" / "worker" / "main.bhop").write_text("pub fn main() {}\n")
    r = run_in(["init", str(guess_dir), "--dry-run"], root)
    if r.returncode != 0:
        raise Failure(f"init --dry-run failed: {r.stderr}")
    for expected in ("package guessproj 0.1.0", "target lib src", "target bin cli cmd/cli",
                     "target bin worker cmd/worker", "info-root src", "# dep extlib path ../extlib"):
        if expected not in r.stdout:
            raise Failure(f"init --dry-run missing {expected!r}:\n{r.stdout}")
    if (guess_dir / "bhop.manifest").exists():
        raise Failure("init --dry-run unexpectedly wrote bhop.manifest")

    # 4. Multi-target project + local path dependencies + transitive dep + self-lib import
    base_dir = root / "baselib"
    (base_dir / "src").mkdir(parents=True)
    (base_dir / "bhop.manifest").write_text("package baselib 0.1.0\ntarget lib src\n")
    (base_dir / "src" / "base.bhop").write_text("pub fn ten() i64 { return 10; }\n")

    math_dir = root / "mathlib"
    (math_dir / "src" / "vec").mkdir(parents=True)
    (math_dir / "bhop.manifest").write_text(
        "package mathlib 0.1.0\ntarget lib src\ndep base path ../baselib\n"
    )
    (math_dir / "src" / "math.bhop").write_text(
        'import "base";\npub fn add_ten(x: i64) i64 { return x + base.ten(); }\n'
    )
    (math_dir / "src" / "vec" / "vec.bhop").write_text(
        "pub fn dot2(a: i64, b: i64, c: i64, d: i64) i64 { return a * c + b * d; }\n"
    )

    proj_dir = root / "multiapp"
    (proj_dir / "src").mkdir(parents=True)
    (proj_dir / "cmd" / "app1").mkdir(parents=True)
    (proj_dir / "cmd" / "app2").mkdir(parents=True)
    (proj_dir / "bhop.manifest").write_text(
        "package multiapp 0.1.0\n"
        "target lib src\n"
        "target bin app1 cmd/app1\n"
        "target bin app2 cmd/app2 opt=2\n"
        "dep math path ../mathlib\n"
    )
    (proj_dir / "src" / "shared.bhop").write_text("pub fn triple(x: i64) i64 { return x * 3; }\n")
    (proj_dir / "cmd" / "app1" / "main.bhop").write_text(
        'import "std/io";\n'
        'import "math";\n'
        'import "math/vec";\n'
        'import "multiapp";\n'
        'pub fn main() {\n'
        '    let v = math.add_ten(vec.dot2(2, 3, 4, 5)) + multiapp.triple(2);\n'
        '    io.print("{}\\n", v);\n'
        '}\n'
    )
    (proj_dir / "cmd" / "app2" / "main.bhop").write_text(
        'import "std/io";\n'
        'import "math";\n'
        'pub fn main() {\n'
        '    io.print("{}\\n", math.add_ten(5));\n'
        '}\n'
    )

    # Check all targets via manifest discovery (no path)
    r = run_in(["check"], proj_dir)
    if r.returncode != 0:
        raise Failure(f"multi-target check failed: {r.stderr}")

    # Build all targets via manifest discovery
    r = run_in(["build"], proj_dir)
    if r.returncode != 0:
        raise Failure(f"multi-target build failed: {r.stderr}")
    o1 = subprocess.run([str(proj_dir / "build" / "app1")], capture_output=True, text=True, timeout=10)
    o2 = subprocess.run([str(proj_dir / "build" / "app2")], capture_output=True, text=True, timeout=10)
    if o1.returncode != 0 or o1.stdout.strip() != "39":
        raise Failure(f"app1 expected 39, got rc={o1.returncode} out={o1.stdout!r}")
    if o2.returncode != 0 or o2.stdout.strip() != "15":
        raise Failure(f"app2 expected 15, got rc={o2.returncode} out={o2.stdout!r}")

    # Single target selection with --bin and -o
    custom_out = root / "custom_app2"
    r = run_in(["build", "--bin", "app2", "-o", str(custom_out)], proj_dir)
    if r.returncode != 0 or not custom_out.exists():
        raise Failure(f"build --bin app2 -o failed: {r.stderr}")

    # Package directory with `target lib .` + nested `target bin` built from outside its dir
    pkg_dir = root / "pkg_with_bin"
    (pkg_dir / "cmd" / "tool").mkdir(parents=True)
    (pkg_dir / "bhop.manifest").write_text(
        "package pkgtool 0.1.0\n"
        "target lib .\n"
        "target bin tool cmd/tool\n"
    )
    (pkg_dir / "lib.bhop").write_text("pub fn answer() i64 { return 42; }\n")
    (pkg_dir / "cmd" / "tool" / "main.bhop").write_text(
        "import \"std/io\";\n"
        "import \"pkgtool\";\n"
        "pub fn main() {\n"
        "    io.print(\"{}\\n\", pkgtool.answer());\n"
        "}\n"
    )
    caller_dir = root / "caller_cwd"
    caller_dir.mkdir()
    r = run_in(["check", str(pkg_dir)], caller_dir)
    if r.returncode != 0:
        raise Failure(f"check <pkg-dir> with `target lib .` + nested `target bin` failed: {r.stderr}")
    r = run_in(["build", str(pkg_dir), "--bin", "tool"], caller_dir)
    if r.returncode != 0:
        raise Failure(f"build <pkg-dir> --bin tool failed: {r.stderr}")
    out_exe = caller_dir / "build" / "tool"
    if not out_exe.exists() or (pkg_dir / "build" / "tool").exists():
        raise Failure(f"expected binary at {out_exe} without polluting {pkg_dir / 'build'}")
    ot = subprocess.run([str(out_exe)], capture_output=True, text=True, timeout=10)
    if ot.returncode != 0 or ot.stdout.strip() != "42":
        raise Failure(f"tool expected 42, got rc={ot.returncode} out={ot.stdout!r}")
    r = run_in(["run", str(pkg_dir), "--bin", "tool"], caller_dir)
    if r.returncode != 0 or r.stdout.strip() != "42":
        raise Failure(f"run <pkg-dir> --bin tool failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")

    # Standalone --lib check without manifest (and checking submodule errors)
    standalone_lib = root / "standalone_lib"
    (standalone_lib / "sub").mkdir(parents=True)
    (standalone_lib / "sub" / "bad.bhop").write_text("pub fn bad() i64 { return true; }\n")
    r = run_in(["check", str(standalone_lib), "--lib"], root)
    if r.returncode == 0:
        raise Failure("expected standalone --lib check to catch type error in submodule")
    (standalone_lib / "sub" / "bad.bhop").write_text("pub fn ok() i64 { return 1; }\n")
    r = run_in(["check", str(standalone_lib), "--lib"], root)
    if r.returncode != 0:
        raise Failure(f"expected standalone --lib check to succeed: {r.stderr}")

    # 5. Dependency cycle detection
    cyc_a = root / "cyc_a"
    cyc_b = root / "cyc_b"
    cyc_a.mkdir()
    cyc_b.mkdir()
    (cyc_a / "bhop.manifest").write_text("package a\ntarget lib .\ndep b path ../cyc_b\n")
    (cyc_b / "bhop.manifest").write_text("package b\ntarget lib .\ndep a path ../cyc_a\n")
    r = run_in(["check"], cyc_a)
    if r.returncode != 2 or "cycle" not in r.stderr.lower():
        raise Failure(f"expected dependency cycle error, got rc={r.returncode} stderr={r.stderr!r}")


def case_project_module_identity(compiler, tmp):
    """The two spellings of a library directory share globals and nominal types."""
    from pathlib import Path

    root = Path(tmp)
    (root / "bhop.manifest").write_text(
        "package demo 0.1.0\ntarget lib src\ntarget bin d shell\n"
    )
    for subdir in ("src/count", "src/api", "shell/other", "src/other"):
        (root / subdir).mkdir(parents=True)
    (root / "src/count/count.bhop").write_text(
        'pub struct V { pub n: i64; }\n'
        'var n: i64 = 0;\n'
        'pub fn bump() { unsafe { n += 1; } }\n'
        'pub fn get() V { return V{ n = unsafe { n } }; }\n'
    )
    # The short name can also resolve to a different directory under the bin root.
    (root / "shell/other/main.bhop").write_text('pub fn number() i64 { return 7; }\n')
    (root / "src/other/main.bhop").write_text('pub fn number() i64 { return 8; }\n')
    for inner, outer in (("count", "demo/count"), ("demo/count", "count")):
        (root / "src/api/api.bhop").write_text(
            f'import "{inner}";\n'
            'pub fn bump() { count.bump(); }\n'
            'pub fn get() count.V { return count.get(); }\n'
        )
        (root / "shell/main.bhop").write_text(
            'import "std/io";\nimport "demo/api";\n'
            f'import "{outer}";\n'
            'import "other";\nimport "demo/other" as lib;\n'
            'fn number(v: count.V) i64 { return v.n; }\n'
            'pub fn main() {\n'
            '    api.bump();\n    api.bump();\n'
            '    io.print("{} {} {} {}\\n", number(api.get()), count.get().n, other.number(), lib.number());\n'
            '}\n'
        )
        for name, driver in (("native", compiler), ("seed", C_COMPILER)):
            if not driver or (name == "seed" and driver == compiler):
                continue
            exe = build(driver, tmp, ".", name + ".exe", ["--bin", "d"])
            status, out, err = run_exe(exe, tmp)
            if status or out.strip() != b"2 2 7 8":
                raise Failure(f"{name} {inner}/{outer}: status={status} out={out!r} err={err!r}")


def case_project_run_test_git(compiler, tmp):
    import os
    import shutil
    import subprocess
    from pathlib import Path

    root = Path(tmp)

    def run_in(args, cwd, env=None):
        e = os.environ.copy()
        if env:
            e.update(env)
        return subprocess.run(compiler + args, cwd=str(cwd), env=e, capture_output=True, text=True, timeout=60)

    # 1. `bhopc run` with forwarded args (manifest mode + standalone file)
    app = root / "runner"
    (app / "src").mkdir(parents=True)
    (app / "bhop.manifest").write_text(
        "package runner 0.1.0\n"
        "target lib src\n"
        "target bin runner src\n"
    )
    (app / "src" / "main.bhop").write_text(
        'import "std/io";\n'
        'import "std/os";\n'
        'fn secret_double(x: i64) i64 { return x * 2; }\n'
        'pub fn main() {\n'
        '    let args = os.args() catch panic("args");\n'
        '    io.print("argc={} arg1={}\\n", args.len(), if (args.len() > 1) args[1] else "none");\n'
        '}\n'
    )
    r = run_in(["run", "--", "hello-arg"], app)
    if r.returncode != 0 or "argc=2 arg1=hello-arg" not in r.stdout:
        raise Failure(f"bhopc run failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")

    # 2. `bhopc test`: accesses private fn in module with main(), isolates panics, supports --filter
    (app / "src" / "main_test.bhop").write_text(
        'import "std/testing";\n'
        'pub fn test_private_helper() {\n'
        '    testing.expect_eq(secret_double(21), 42);\n'
        '}\n'
        'pub fn test_expected_fail() {\n'
        '    testing.expect_eq(1, 2);\n'
        '}\n'
    )
    r = run_in(["test"], app)
    if r.returncode != 1 or "ok    src::test_private_helper" not in r.stdout or "FAIL  src::test_expected_fail" not in r.stdout:
        raise Failure(f"bhopc test isolation mismatch: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")
    r = run_in(["test", "--filter", "private"], app)
    if r.returncode != 0 or "1 passed, 0 failed" not in r.stdout:
        raise Failure(f"bhopc test --filter failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")

    # 3. Git dependency with shared user-global cache + bhop.sum offline reuse across worktrees
    git_repo = root / "remote_math"
    (git_repo / "src").mkdir(parents=True)
    (git_repo / "bhop.manifest").write_text("package rmath 0.1.0\ntarget lib src\n")
    (git_repo / "src" / "math.bhop").write_text("pub fn quad(x: i64) i64 { return x * 4; }\n")
    git_env = {
        **os.environ,
        "GIT_AUTHOR_NAME": "Test",
        "GIT_AUTHOR_EMAIL": "test@example.com",
        "GIT_COMMITTER_NAME": "Test",
        "GIT_COMMITTER_EMAIL": "test@example.com",
    }
    for cmd in (
        ["git", "init", "-q"],
        ["git", "add", "."],
        ["git", "commit", "-q", "-m", "init"],
        ["git", "tag", "v0.1.0"],
    ):
        subprocess.run(cmd, cwd=str(git_repo), env=git_env, check=True)

    global_cache = root / "global_deps_cache"
    cache_env = {"BHOPC_DEPS_CACHE": str(global_cache)}

    wt1 = root / "wt1"
    (wt1 / "src").mkdir(parents=True)
    (wt1 / "bhop.manifest").write_text(
        f"package wtapp 0.1.0\n"
        f"target bin wtapp src\n"
        f"dep rmath git {git_repo} v0.1.0\n"
    )
    (wt1 / "src" / "main.bhop").write_text(
        'import "std/io";\n'
        'import "rmath";\n'
        'pub fn main() { io.print("{}\\n", rmath.quad(11)); }\n'
    )
    r = run_in(["fetch"], wt1, env=cache_env)
    if r.returncode != 0 or not (wt1 / "bhop.sum").exists():
        raise Failure(f"bhopc fetch failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")
    r = run_in(["run"], wt1, env=cache_env)
    if r.returncode != 0 or r.stdout.strip() != "44":
        raise Failure(f"wt1 run with git dep failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")

    # Delete the remote git repo to prove wt2 uses the shared user-global cache offline!
    shutil.rmtree(git_repo)

    wt2 = root / "wt2"
    (wt2 / "src").mkdir(parents=True)
    shutil.copy(wt1 / "bhop.manifest", wt2 / "bhop.manifest")
    shutil.copy(wt1 / "bhop.sum", wt2 / "bhop.sum")
    shutil.copy(wt1 / "src" / "main.bhop", wt2 / "src" / "main.bhop")
    r = run_in(["run"], wt2, env=cache_env)
    if r.returncode != 0 or r.stdout.strip() != "44":
        raise Failure(f"wt2 offline cache reuse failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")

    # Tamper with cached file -> bhop.sum checksum mismatch must reject the build!
    cached_math = list(global_cache.rglob("math.bhop"))
    if not cached_math:
        raise Failure("expected math.bhop in global deps cache")
    cached_math[0].write_text("pub fn quad(x: i64) i64 { return x * 999; }\n")
    r = run_in(["check"], wt2, env=cache_env)
    if r.returncode != 2 or "checksum mismatch" not in r.stderr.lower():
        raise Failure(f"expected bhop.sum checksum mismatch, got rc={r.returncode} stderr={r.stderr!r}")


def case_fetch_cache_paths(compiler, tmp):
    import os
    import sys
    from pathlib import Path
    import subprocess

    root = Path(tmp)
    repo = root / "origin"
    repo.mkdir()
    (repo / "bhop.manifest").write_bytes(b"package dep\ntarget lib .\n")
    subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
    subprocess.run(["git", "add", "."], cwd=repo, check=True)
    subprocess.run(["git", "-c", "user.name=Test", "-c", "user.email=test@example.com",
                    "commit", "-qm", "fixture"], cwd=repo, check=True)
    project = root / "project \u00e4"
    project.mkdir()
    host = {"darwin": "macos", "win32": "windows", "linux": "linux"}[sys.platform]
    other = "linux" if host == "windows" else "windows"
    (project / "bhop.manifest").write_text(
        f"{host}: package app\n{host}: dep dep git ../origin HEAD\n"
        f"{other}: dep missing path nonexistent\n"
    )
    cache = root / "cache & \u00f6"
    env = dict(os.environ, BHOPC_DEPS_CACHE=str(cache))
    def fetch(expected):
        r = subprocess.run(compiler + ["fetch"], cwd=project, env=env,
                           capture_output=True, timeout=60)
        if r.returncode != expected:
            raise Failure(f"fetch returned {r.returncode}: {r.stderr!r}")
        return r
    first = [subprocess.Popen(compiler + ["fetch"], cwd=project, env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(2)]
    for process in first:
        _, err = process.communicate(timeout=60)
        if process.returncode:
            raise Failure(f"concurrent fetch failed: {err!r}")
    pin = (project / "bhop.sum").read_bytes()
    sha = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo).strip()
    if sha not in pin:
        raise Failure("lockfile omitted the checked-out commit")
    repo.rename(root / "offline")
    fetch(0)
    [cached] = cache.rglob("bhop.manifest")
    if (cached.parent / ".git").exists():
        raise Failure("checkout still contains Git metadata")
    cached.write_bytes(b"changed")
    if b"checksum mismatch" not in fetch(2).stderr:
        raise Failure("missing checksum diagnostic")


def case_check_unicode_path(compiler, tmp):
    import json
    from pathlib import Path
    import subprocess

    root = Path(tmp)
    source = root / "source \u03bb.bhop"
    source.write_text("pub fn main() {}\n", encoding="utf-8")
    args = compiler + ["check", "--cache=cache \u03bb", "--diagnostics=json", source.name]
    for _ in range(2):
        r = subprocess.run(args, cwd=root, capture_output=True, timeout=60)
        if r.returncode or r.stderr:
            raise Failure(f"cached check failed: {r.returncode} {r.stderr!r}")
    source.write_text("pub fn main() { let x: i32 = true; }\n", encoding="utf-8")
    for _ in range(2):
        r = subprocess.run(args, cwd=root, capture_output=True, timeout=60)
        diagnostics = [json.loads(line) for line in r.stderr.splitlines()]
        if r.returncode != 1 or not diagnostics or source.name not in r.stderr.decode("utf-8"):
            raise Failure(f"expected source diagnostic: {r.returncode} {diagnostics!r}")


def case_info_manifest_root(compiler, tmp):
    import subprocess
    from pathlib import Path

    project = Path(tmp) / "project \u00e4"
    source = project / "docs \u00f6"
    nested = project / "tools" / "nested"
    source.mkdir(parents=True)
    nested.mkdir(parents=True)
    (source / "api.bhop").write_text("/// Local API docs.\npub fn local_api() {}\n", encoding="utf-8")
    for root in (source.name, str(source.resolve())):
        (project / "bhop.manifest").write_text(f"info-root {root}\n", encoding="utf-8")
        result = subprocess.run(compiler + ["info", "local_api"], cwd=nested,
                                capture_output=True, timeout=60)
        if result.returncode or b"Local API docs." not in result.stdout:
            raise Failure(f"info-root {root!r}: {result.stdout!r} {result.stderr!r}")


def case_leading_zero_hints(compiler, tmp):
    import subprocess
    from pathlib import Path
    digits = "12345670" * 5
    src = Path(tmp) / "leading_zero.bhop"
    for value, hint in (
        ("09", "write `9`"),
        ("t.01", "write `1`"),
        ("0" + digits, f"write `0o{digits}` for octal or `{digits}` for decimal"),
        ("0" + digits + "1", "use an `0o` prefix for octal"),
    ):
        src.write_text("fn f(t: (i32, i32)) { let x = " + value + "; }\n", encoding="utf-8")
        r = subprocess.run(compiler + ["check", str(src)], capture_output=True, text=True, timeout=TIMEOUT)
        if r.returncode != 1 or "error[leading-zero]" not in r.stderr or hint not in r.stderr:
            raise Failure(f"expected {hint!r} for {value}: {r.stderr!r}")


def case_info_queries(compiler, tmp):
    import subprocess

    def run_info(*args):
        r = subprocess.run(compiler + ["info", *args], cwd=tmp,
                           capture_output=True, text=True, timeout=60)
        if r.returncode != 0:
            raise Failure(f"info {args!r} failed ({r.returncode}): {r.stderr!r}")
        return r.stdout

    overview = run_info("--help")
    if "Reference topics:" not in overview or overview.count("std/prelude") != 1:
        raise Failure(f"unexpected overview: {overview!r}")

    str_out = run_info("str")
    for needle in ("builtin type str", "str.chars(", "str.cut(", "str.from_utf8("):
        if needle not in str_out:
            raise Failure(f"info str missing {needle!r}: {str_out!r}")

    bytes_out = run_info("bytes")
    if "builtin slice []u8" not in bytes_out or "bytes.find(" not in bytes_out:
        raise Failure(f"unexpected info bytes: {bytes_out!r}")

    # Every integer type name shows the integer constants and bit methods.
    for query in ("integers", "u64", "i32", "i64"):
        int_out = run_info(query)
        for needle in ("builtin integer types", "T.MAX", "count_ones() u32",
                       "rotate_left(n: u32)", "swap_bytes()"):
            if needle not in int_out:
                raise Failure(f"info {query} missing {needle!r}: {int_out!r}")
    for word in ("count_ones", "popcount"):
        found = run_info("--search", word)
        if "integers" not in found:
            raise Failure(f"info --search {word} misses the integers entry: {found!r}")

    err_out = run_info("Error")
    if "builtin type Error" not in err_out or "Error.from[" not in err_out:
        raise Failure(f"unexpected info Error: {err_out!r}")

    opts_out = run_info("fs.Options")
    if "Fields:" not in opts_out or "pub read: bool" not in opts_out:
        raise Failure(f"info fs.Options missing fields: {opts_out!r}")

    kind_out = run_info("IoKind")
    if "Variants:" not in kind_out or "NotFound;" not in kind_out:
        raise Failure(f"info IoKind missing variants: {kind_out!r}")

    par_out = run_info("par.map")
    if "List[R]" not in par_out:
        raise Failure(f"info par.map truncated multiline signature: {par_out!r}")

    fmt_out = run_info("formatting")
    if "# Formatting and printing" not in fmt_out:
        raise Failure(f"unexpected info formatting: {fmt_out!r}")

    search_out = run_info("--search", "utf8")
    if "str.from_utf8" not in search_out or "test_key_decoder_utf8" in search_out:
        raise Failure(f"unexpected info --search utf8: {search_out!r}")

    tut_out = run_info("tutorial")
    if "# BunnyHopper tutorial" not in tut_out or "StringBuilder" not in tut_out:
        raise Failure(f"unexpected info tutorial: {tut_out!r}")

    spec_out = run_info("spec")
    for needle in ("# BunnyHopper language specification", "07-memory", "A-grammar"):
        if needle not in spec_out:
            raise Failure(f"info spec missing {needle!r}: {spec_out!r}")

    for arg in (("spec", "07-memory"), ("spec", "7"), ("spec", "memory"), ("spec/07-memory",)):
        ch_out = run_info(*arg)
        if "# 7. Memory model and ownership" not in ch_out:
            raise Failure(f"info {arg!r} did not return ch 7: {ch_out[:120]!r}")

    gram_out = run_info("spec", "grammar")
    if "# Appendix A. Grammar" not in gram_out:
        raise Failure(f"info spec grammar failed: {gram_out[:120]!r}")

    math_mod = run_info("std/math")
    for needle in ("fn sqrt", "fn abs", "fn max", "fn min"):
        if needle not in math_mod:
            raise Failure(f"info std/math missing {needle!r}: {math_mod[:240]!r}")

    math_abs = run_info("math.abs")
    if "[std/math]" not in math_abs or "fn abs" not in math_abs:
        raise Failure(f"unexpected info math.abs: {math_abs!r}")

    seq_filled = run_info("seq.filled")
    if "[std/seq]" not in seq_filled or "fn filled" not in seq_filled:
        raise Failure(f"unexpected info seq.filled: {seq_filled!r}")

    # `@suggest_for` aliases are indexed by `bhopc info` direct lookup and `--search`.
    for query, want in (
        ("StringBuilder.finish", "StringBuilder.to_str"),
        ("StringBuilder.push", "StringBuilder.push_str"),
        ("Map.has", "Map[K, V].contains_key"),
        ("Duration.millis", "Duration.from_millis"),
        ("KeyCode.Escape", "enum KeyCode"),
    ):
        out = run_info(query)
        if want not in out:
            raise Failure(f"info {query!r} missing {want!r}: {out!r}")

    alias_search = run_info("--search", "contains_key")
    if "Map[K, V].contains_key" not in alias_search:
        raise Failure(f"info --search contains_key missing Map.contains_key: {alias_search!r}")


def case_info_error_hints(compiler, tmp):
    import json
    import subprocess
    from pathlib import Path

    root = Path(tmp)

    # 1. Type-aware hint on unknown-member for builtin `str`
    p1 = root / "bad_str.bhop"
    p1.write_text('pub fn main() { let s = "hi"; _ = s.substr(0, 1); }\n', encoding="utf-8")
    r1 = subprocess.run(compiler + ["check", str(p1)], capture_output=True, text=True, timeout=60)
    if r1.returncode != 1 or "hint: run 'bhopc info str'" not in r1.stderr:
        raise Failure(f"expected str hint: rc={r1.returncode} stderr={r1.stderr!r}")

    # 2. JSON diagnostics must NOT include plain hint lines
    r1j = subprocess.run(compiler + ["check", str(p1), "--diagnostics=json"],
                         capture_output=True, text=True, timeout=60)
    if r1j.returncode != 1:
        raise Failure(f"expected json failure: rc={r1j.returncode}")
    for line in r1j.stderr.splitlines():
        json.loads(line)

    # 3. Syntax error hint
    p2 = root / "bad_syntax.bhop"
    p2.write_text("pub fn main() { if true { } }\n", encoding="utf-8")
    r2 = subprocess.run(compiler + ["check", str(p2)], capture_output=True, text=True, timeout=60)
    if r2.returncode != 1 or "hint: run 'bhopc info cheatsheet'" not in r2.stderr:
        raise Failure(f"expected cheatsheet hint: rc={r2.returncode} stderr={r2.stderr!r}")

    # 4. Local user struct unknown-member should NOT emit a bogus hint
    p3 = root / "bad_local.bhop"
    p3.write_text("struct Widget { x: i32; }\npub fn main() { let w = Widget{ x = 1 }; _ = w.nope(); }\n",
                  encoding="utf-8")
    r3 = subprocess.run(compiler + ["check", str(p3)], capture_output=True, text=True, timeout=60)
    if r3.returncode != 1 or "hint: run 'bhopc info" in r3.stderr:
        raise Failure(f"unexpected hint for local struct: rc={r3.returncode} stderr={r3.stderr!r}")

    # 5. An undeclared name that a std module or a bundled package binds when
    # imported suggests the import; std wins over a package of the same name.
    for name, src, want in (
        ("fmt", 'import "std/io";\npub fn main() { io.print("{}\\n", fmt.str("{}", 1)); }\n',
         'hint: add \'import "std/fmt";\''),
        ("par", "pub fn main() { _ = par.map[i64, i64](0..3, 0, fn(_, i) => i); }\n",
         'hint: add \'import "pkg/par";\''),
    ):
        p = root / f"missing_{name}.bhop"
        p.write_text(src, encoding="utf-8")
        r = subprocess.run(compiler + ["check", str(p)], capture_output=True, text=True, timeout=60)
        if r.returncode != 1 or "error[undefined-name]" not in r.stderr or want not in r.stderr:
            raise Failure(f"expected {want!r}: rc={r.returncode} stderr={r.stderr!r}")
    p4 = root / "missing_other.bhop"
    p4.write_text("pub fn main() { _ = nosuchmodule.value(); }\n", encoding="utf-8")
    r4 = subprocess.run(compiler + ["check", str(p4)], capture_output=True, text=True, timeout=60)
    if r4.returncode != 1 or "hint: add" in r4.stderr:
        raise Failure(f"unexpected import hint: rc={r4.returncode} stderr={r4.stderr!r}")


def case_fmt_unicode_directory(compiler, tmp):
    import os
    import subprocess
    from pathlib import Path

    root = Path(tmp)
    directory = root / "sources \u00e4"
    directory.mkdir()
    source = directory / "entr\u00e9e.bhop"
    source.write_bytes(b"pub fn main(){let x=1;}\n")
    if os.name == "posix":
        source.chmod(0o600)
    for args, expected in ((["--check"], 1), ([], 0), (["--check"], 0)):
        result = subprocess.run(compiler + ["fmt", "."] + args, cwd=root,
                                capture_output=True, timeout=60)
        if result.returncode != expected:
            raise Failure(f"fmt {args}: {result.returncode} {result.stderr!r}")
    if b"let x = 1;" not in source.read_bytes():
        raise Failure("formatter missed the source in a Unicode directory")
    if os.name == "posix" and source.stat().st_mode & 0o777 != 0o600:
        raise Failure("formatting changed source permissions")


def case_fmt_stdin(compiler, tmp):
    import subprocess

    messy = "pub fn main(){let x=1;}\n"
    expected = "pub fn main() { let x = 1; }\n"
    for flag in ("--stdin", "-"):
        r = subprocess.run(compiler + ["fmt", flag], input=messy, cwd=tmp,
                           capture_output=True, text=True, timeout=60)
        if r.returncode != 0 or r.stdout != expected:
            raise Failure(f"fmt {flag}: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")

    r_check = subprocess.run(compiler + ["fmt", "--stdin", "--check"], input=messy, cwd=tmp,
                             capture_output=True, text=True, timeout=60)
    if r_check.returncode != 1:
        raise Failure(f"fmt --stdin --check messy: rc={r_check.returncode}")

    r_ok = subprocess.run(compiler + ["fmt", "--stdin", "--check"], input=expected, cwd=tmp,
                          capture_output=True, text=True, timeout=60)
    if r_ok.returncode != 0:
        raise Failure(f"fmt --stdin --check clean: rc={r_ok.returncode}")

    r_bad = subprocess.run(compiler + ["fmt", "--stdin"], input="pub fn main( {\n", cwd=tmp,
                           capture_output=True, text=True, timeout=60)
    if r_bad.returncode != 1 or r_bad.stdout != "":
        raise Failure(f"fmt --stdin syntax error: rc={r_bad.returncode} out={r_bad.stdout!r}")


def case_fmt_spacing_and_continuations(compiler, tmp):
    import subprocess

    canonical = (
        'fn f(b: u32, c: u32, s: []u8, refs: []&u32) u32 {\n'
        '    let n = "abc".as_bytes().len() as u32;\n'
        '    let x = (b as u32)\n'
        '        | (c as u32 << 8);\n'
        '    let y = b +\n'
        '        c;\n'
        '    let z = 3.cmp(4);\n'
        '    let _ = refs;\n'
        '    let _ = z;\n'
        '    return n + x + y + s.len() as u32;\n'
        '}\n'
        '\n'
        'fn g(b: []u32, i: i64) u32 {\n'
        '    let a = ~b[i] & b[0];\n'
        '    return a;\n'
        '}\n'
        '\n'
        'pub fn main() {}\n'
    )
    r = subprocess.run(compiler + ["fmt", "--stdin"], input=canonical, cwd=tmp,
                       capture_output=True, text=True, timeout=60)
    if r.returncode != 0 or r.stdout != canonical:
        raise Failure(f"fmt canonical changed:\nwant:\n{canonical}\ngot:\n{r.stdout}\nerr={r.stderr!r}")

    r2 = subprocess.run(compiler + ["fmt", "--stdin", "--check"], input=r.stdout, cwd=tmp,
                        capture_output=True, text=True, timeout=60)
    if r2.returncode != 0:
        raise Failure(f"fmt not idempotent: rc={r2.returncode}")


def case_editor_config_nvim(compiler, tmp):
    import os
    import shutil
    import subprocess
    from pathlib import Path

    root = Path(tmp)
    xdg = root / "xdg_data"
    env = dict(os.environ)
    env["XDG_DATA_HOME"] = str(xdg)
    env["NVIM_APPNAME"] = "nvim"
    if os.name == "nt":
        env["LOCALAPPDATA"] = str(xdg)
        pack = xdg / "nvim-data" / "site" / "pack" / "bhop" / "start" / "bhop"
    else:
        pack = xdg / "nvim" / "site" / "pack" / "bhop" / "start" / "bhop"

    def run_ec(*args):
        return subprocess.run(compiler + ["editor-config", *args], cwd=tmp, env=env,
                              capture_output=True, text=True, timeout=60)

    # 1. Dry-run writes nothing
    r = run_ec("nvim", "--dry-run")
    if r.returncode != 0 or pack.exists() or "ftdetect/bhop.vim" not in r.stdout:
        raise Failure(f"dry-run failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")

    # 2. Install creates the 3 runtime files and no autosave plugin
    r = run_ec("nvim")
    if r.returncode != 0:
        raise Failure(f"install failed: rc={r.returncode} err={r.stderr!r}")
    for rel in ("ftdetect/bhop.vim", "ftplugin/bhop.vim", "syntax/bhop.vim"):
        if not (pack / rel).is_file():
            raise Failure(f"missing installed file: {pack / rel}")
    if (pack / "plugin" / "bhop_autosave.vim").exists():
        raise Failure("unexpected autosave plugin without --autosave")

    # 3. Install with --autosave adds plugin/bhop_autosave.vim
    r = run_ec("nvim", "--autosave")
    if r.returncode != 0 or not (pack / "plugin" / "bhop_autosave.vim").is_file():
        raise Failure(f"--autosave failed: rc={r.returncode} err={r.stderr!r}")

    # 4. If nvim is installed, verify it auto-loads the installed package cleanly
    if shutil.which("nvim") and os.name != "nt":
        env["XDG_CONFIG_HOME"] = str(root / "xdg_config")
        env["XDG_STATE_HOME"] = str(root / "xdg_state")
        env["XDG_CACHE_HOME"] = str(root / "xdg_cache")
        init = root / "init.vim"
        env["BHOP_TEST_COMPILER"] = compiler[0]
        init.write_text("let g:bhop_compiler = $BHOP_TEST_COMPILER\nfiletype plugin on\nsyntax enable\n", encoding="utf-8")
        probe = root / "probe.bhop"
        probe.write_text("pub fn main() {}\n", encoding="utf-8")
        nv = subprocess.run(
            ["nvim", "--headless", "-u", str(init), "-i", "NONE", "-n", str(probe),
             "-c", "if &filetype !=# 'bhop' || &syntax !=# 'bhop' || get(g:, 'bhop_fmt_autosave', 0) != 1 | cquit 1 | endif",
             # Do not tear down the temporary bundle while the LSP is starting.
             "-c", "if has('nvim-0.8') | call wait(15000, {-> luaeval('next(vim.lsp.get_active_clients()) ~= nil')}) | endif",
             "-c", "qall!"],
            cwd=tmp, env=env, capture_output=True, text=True, timeout=60,
        )
        if nv.returncode != 0:
            raise Failure(f"nvim failed to load installed package: rc={nv.returncode} err={nv.stderr!r}")

    # 5. Remove cleans up the managed package directory
    r = run_ec("nvim", "--remove")
    if r.returncode != 0 or pack.exists():
        raise Failure(f"--remove failed: rc={r.returncode} exists={pack.exists()} err={r.stderr!r}")


def case_editor_config_vscode(compiler, tmp):
    import json
    import os
    import shutil
    import subprocess
    from pathlib import Path

    root = Path(tmp)
    fake_home = root / "home"
    fake_home.mkdir()
    env = dict(os.environ)
    env["HOME"] = str(fake_home)
    if os.name == "nt":
        env["USERPROFILE"] = str(fake_home)

    for editor, dotdir in (("vscode", ".vscode"), ("cursor", ".cursor")):
        ext = fake_home / dotdir / "extensions" / "bhop.bhop-0.1.0"

        def run_ec(*args):
            return subprocess.run(compiler + ["editor-config", *args], cwd=tmp, env=env,
                                  capture_output=True, text=True, timeout=60)

        r = run_ec(editor, "--dry-run")
        if r.returncode != 0 or ext.exists() or "package.json" not in r.stdout:
            raise Failure(f"{editor} dry-run failed: rc={r.returncode} out={r.stdout!r}")

        r = run_ec(editor)
        if r.returncode != 0:
            raise Failure(f"{editor} install failed: rc={r.returncode} err={r.stderr!r}")

        for rel in ("package.json", "language-configuration.json", "syntaxes/bhop.tmLanguage.json"):
            p = ext / rel
            if not p.is_file():
                raise Failure(f"missing {p}")
            json.loads(p.read_text(encoding="utf-8"))

        js = ext / "extension.js"
        if not js.is_file():
            raise Failure(f"missing {js}")
        if shutil.which("node"):
            chk = subprocess.run(["node", "--check", str(js)], capture_output=True, text=True, timeout=30)
            if chk.returncode != 0:
                raise Failure(f"extension.js syntax error: {chk.stderr!r}")

        r = run_ec(editor, "--remove")
        if r.returncode != 0 or ext.exists():
            raise Failure(f"{editor} --remove failed: rc={r.returncode} exists={ext.exists()}")


def case_lsp_basic(compiler, tmp):
    import json
    import subprocess
    from pathlib import Path

    root = Path(tmp)
    src = root / "demo.bhop"
    bad_code = 'import "std/io";\npub fn main(){let sb=StringBuilder.new();let s="hi";_=s.substr(0,1);io.print("{}\\n",sb.len());}\n'
    src.write_text(bad_code, encoding="utf-8")
    uri = src.as_uri()

    proc = subprocess.Popen(
        compiler + ["lsp"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )

    def send(obj):
        body = json.dumps(obj).encode("utf-8")
        proc.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
        proc.stdin.flush()

    def recv():
        headers = {}
        while True:
            line = proc.stdout.readline()
            if not line:
                raise Failure("unexpected EOF from bhopc lsp")
            if line in (b"\r\n", b"\n"):
                break
            k, v = line.decode("ascii").split(":", 1)
            headers[k.strip().lower()] = v.strip()
        n = int(headers["content-length"])
        return json.loads(proc.stdout.read(n).decode("utf-8"))

    try:
        # 1. initialize
        send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
        init = recv()
        caps = init["result"]["capabilities"]
        if not caps.get("documentFormattingProvider") or not caps.get("hoverProvider"):
            raise Failure(f"missing LSP capabilities: {caps!r}")
        send({"jsonrpc": "2.0", "method": "initialized", "params": {}})

        # 2. didOpen -> publishDiagnostics with unknown-member
        send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
            "textDocument": {"uri": uri, "languageId": "bhop", "version": 1, "text": bad_code}
        }})
        pub = recv()
        if pub.get("method") != "textDocument/publishDiagnostics":
            raise Failure(f"expected publishDiagnostics, got {pub!r}")
        diags = pub["params"]["diagnostics"]
        if not any(d.get("code") == "unknown-member" for d in diags):
            raise Failure(f"expected unknown-member diagnostic: {diags!r}")

        # 3. formatting
        send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/formatting", "params": {
            "textDocument": {"uri": uri}, "options": {"tabSize": 4, "insertSpaces": True}
        }})
        fmt_res = recv()
        edits = fmt_res["result"]
        if not edits or "let sb = StringBuilder.new();" not in edits[0]["newText"]:
            raise Failure(f"unexpected formatting edits: {edits!r}")

        # 4. hover on `StringBuilder` (line 1, col 24)
        send({"jsonrpc": "2.0", "id": 3, "method": "textDocument/hover", "params": {
            "textDocument": {"uri": uri}, "position": {"line": 1, "character": 24}
        }})
        hov = recv()
        md = (hov.get("result") or {}).get("contents", {}).get("value", "")
        if "StringBuilder" not in md:
            raise Failure(f"unexpected hover response: {hov!r}")

        # 4b. documentSymbol
        send({"jsonrpc": "2.0", "id": 31, "method": "textDocument/documentSymbol", "params": {
            "textDocument": {"uri": uri}
        }})
        syms = recv()["result"]
        if not any(s.get("name") == "main" for s in syms):
            raise Failure(f"documentSymbol missing main: {syms!r}")

        # 4c. completion inside import "..." and after `io.`
        comp_code = 'import "std/i\n/// Helper doc.\nfn helper() i64 { return 1; }\npub fn main() { let x = helper(); io.pr }\n'
        send({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": 10},
            "contentChanges": [{"text": comp_code}]
        }})
        _ = recv()  # publishDiagnostics
        send({"jsonrpc": "2.0", "id": 32, "method": "textDocument/completion", "params": {
            "textDocument": {"uri": uri}, "position": {"line": 0, "character": 13}
        }})
        imp_comp = recv()["result"]
        if not any(c.get("label") == "std/io" for c in imp_comp):
            raise Failure(f"import completion missing std/io: {imp_comp!r}")

        send({"jsonrpc": "2.0", "id": 33, "method": "textDocument/completion", "params": {
            "textDocument": {"uri": uri}, "position": {"line": 3, "character": 39}
        }})
        mem_comp = recv()["result"]
        if not any(c.get("label") == "print" for c in mem_comp):
            raise Failure(f"member completion missing io.print: {mem_comp!r}")

        # 4d. go-to-definition + local hover on `helper` (line 3, col 26)
        send({"jsonrpc": "2.0", "id": 34, "method": "textDocument/definition", "params": {
            "textDocument": {"uri": uri}, "position": {"line": 3, "character": 26}
        }})
        def_res = recv()["result"]
        if not def_res or def_res["range"]["start"]["line"] != 2:
            raise Failure(f"definition for helper failed: {def_res!r}")

        send({"jsonrpc": "2.0", "id": 35, "method": "textDocument/hover", "params": {
            "textDocument": {"uri": uri}, "position": {"line": 3, "character": 26}
        }})
        lhov = recv()["result"]
        if not lhov or "Helper doc." not in lhov["contents"]["value"]:
            raise Failure(f"local hover for helper failed: {lhov!r}")

        # 5. didChange (unsaved syntax error!) -> live diagnostics without saving
        send({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": 2},
            "contentChanges": [{"text": "pub fn main() { if true { } }\n"}]
        }})
        pub_change = recv()
        if not any(d.get("code") == "syntax-error" for d in pub_change["params"]["diagnostics"]):
            raise Failure(f"expected live syntax-error on didChange: {pub_change!r}")

        # 6. didSave after fixing -> empty diagnostics
        good_code = 'import "std/io";\npub fn main() { io.print("ok\\n"); }\n'
        src.write_text(good_code, encoding="utf-8")
        send({"jsonrpc": "2.0", "method": "textDocument/didSave", "params": {
            "textDocument": {"uri": uri}, "text": good_code
        }})
        pub2 = recv()
        if pub2["params"]["diagnostics"] != []:
            raise Failure(f"expected empty diagnostics after fix: {pub2!r}")

        # 6. shutdown + exit
        send({"jsonrpc": "2.0", "id": 4, "method": "shutdown", "params": None})
        recv()
        send({"jsonrpc": "2.0", "method": "exit", "params": None})
        rc = proc.wait(timeout=10)
        if rc != 0:
            raise Failure(f"lsp exit code {rc}")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def case_debug_native_lldb(compiler, tmp):
    import os
    import shutil
    import subprocess
    from pathlib import Path

    if os.name == "nt" or not shutil.which("lldb"):
        raise Skip("lldb is not installed")

    root = Path(tmp)
    src = root / "dbg_vars.bhop"
    exe = root / "dbg_vars"
    src.write_text(
        'import "std/io";\n'
        'struct Info { name: str; count: i64; }\n'
        'fn compute(a: i64, b: f64, label: str, items: []str) i64 {\n'
        '    let sum = a + 42;\n'
        '    let info = Info{ name = label, count = sum };\n'
        '    var nums = List[i64].new();\n'
        '    nums.push(10);\n'
        '    nums.push(20);\n'
        '    nums.push(30);\n'
        '    var scores = Map[str, i64].new();\n'
        '    _ = scores.insert("a", 1);\n'
        '    _ = scores.insert("b", 2);\n'
        '    let empty_map = Map[str, i64].new();\n'
        '    io.print("{} {} {} {} {} {} {} {} {}\\n", info.name, info.count, b, items[0], items.len(), label, nums.len(), scores.len(), empty_map.len());\n'
        '    return sum;\n'
        '}\n'
        'pub fn main() {\n'
        '    let arr = [_]{ "first", "second" };\n'
        '    _ = compute(10, 3.5, "hello bhop", arr[..]);\n'
        '}\n',
        encoding="utf-8",
    )
    b = subprocess.run(
        compiler + ["build", str(src), "-o", str(exe), "--opt=debug", "--backend=native"],
        cwd=tmp, capture_output=True, text=True, timeout=60,
    )
    if b.returncode != 0:
        raise Failure(f"native debug build failed: {b.stderr!r}")

    lldb_path = shutil.which("lldb")
    for dbg_cmd in ("lldb", lldb_path):
        r = subprocess.run(
            compiler + [
                dbg_cmd, "--batch",
                "-o", "b dbg_vars.bhop:14",
                "-o", "run",
                "-o", "frame variable",
                "-o", "kill",
                str(exe),
            ],
            cwd=tmp, capture_output=True, text=True, timeout=60,
        )
        out = r.stdout + "\n" + r.stderr
        for needle in (
            "dbg_vars.bhop:14",
            "a = 10",
            "b = 3.5",
            'label = "hello bhop"',
            "sum = 52",
            '(Info) info = (name = "hello bhop", count = 52)',
            "([]str) items =",
            "len = 2",
            "nums = len=3",
            "[0] = 10",
            "[1] = 20",
            "[2] = 30",
            "scores = len=2",
            "empty_map = len=0",
        ):
            if needle not in out:
                raise Failure(f"bhopc {dbg_cmd} output missing {needle!r}:\n{out}")


def case_project_fmt(compiler, tmp):
    import subprocess
    from pathlib import Path

    root = Path(tmp)

    def run_in(args, cwd):
        return subprocess.run(compiler + args, cwd=str(cwd), capture_output=True, text=True, timeout=60)

    # 1. Project with unformatted source: warning[unformatted] by default, suppressed by --no-warn-fmt
    proj = root / "fmtproj"
    (proj / "src").mkdir(parents=True)
    (proj / "bhop.manifest").write_text("package fmtproj 0.1.0\ntarget bin fmtproj src\n")
    messy = (
        "// file header comment\n\n"
        'import "pkg/json";\n'
        'import "std/os";\n'
        'import "std/io";\n\n\n\n'
        "pub fn main(){\n"
        "  let x=1+2*3;   // trailing comment\n"
        "  if(x==7){\n"
        '    io.print("{}\\n",x);\n'
        "  }\n"
        "}\n"
    )
    main_kee = proj / "src" / "main.bhop"
    main_kee.write_text(messy)

    r = run_in(["check"], proj)
    if r.returncode != 0 or "warning[unformatted]" not in r.stderr:
        raise Failure(f"expected warning[unformatted] in manifest project: rc={r.returncode} err={r.stderr!r}")

    r = run_in(["check", "--no-warn-fmt"], proj)
    if r.returncode != 0 or "unformatted" in r.stderr:
        raise Failure(f"expected --no-warn-fmt to suppress warning: rc={r.returncode} err={r.stderr!r}")

    # Standalone file: no warning by default, warns with --warn-fmt
    standalone = root / "alone.bhop"
    standalone.write_text("pub fn main(){let x=1;}\n")
    r = run_in(["check", str(standalone)], root)
    if r.returncode != 0 or "unformatted" in r.stderr:
        raise Failure(f"standalone file should not warn without --warn-fmt: err={r.stderr!r}")
    r = run_in(["check", "--warn-fmt", str(standalone)], root)
    if r.returncode != 0 or "warning[unformatted]" not in r.stderr:
        raise Failure(f"standalone file should warn with --warn-fmt: err={r.stderr!r}")

    # 2. `bhopc fmt --check` exits 1, `bhopc fmt --diff` prints diff, `bhopc fmt` rewrites canonically
    r = run_in(["fmt", "--check"], proj)
    if r.returncode != 1 or "main.bhop" not in r.stdout:
        raise Failure(f"fmt --check expected rc=1 with main.bhop: rc={r.returncode} out={r.stdout!r}")
    r = run_in(["fmt", "--diff"], proj)
    if r.returncode != 1 or "--- " not in r.stdout or "+++ " not in r.stdout:
        raise Failure(f"fmt --diff expected diff output: rc={r.returncode} out={r.stdout!r}")

    r = run_in(["fmt"], proj)
    if r.returncode != 0:
        raise Failure(f"bhopc fmt failed: rc={r.returncode} err={r.stderr!r}")

    formatted = main_kee.read_text()
    # Verify sorted imports, preserved comments, 4-space indent, normalized spacing
    for expected in (
        "// file header comment",
        'import "std/io";\nimport "std/os";\n\nimport "pkg/json";',
        "    let x = 1 + 2 * 3; // trailing comment",
        "    if (x == 7) {",
        '        io.print("{}\\n", x);',
    ):
        if expected not in formatted:
            raise Failure(f"formatted output missing {expected!r}:\n{formatted}")

    # 3. Idempotence + zero warning[unformatted] after formatting
    r = run_in(["fmt", "--check"], proj)
    if r.returncode != 0:
        raise Failure(f"fmt not idempotent: rc={r.returncode} out={r.stdout!r}")
    r = run_in(["check"], proj)
    if r.returncode != 0 or "unformatted" in r.stderr:
        raise Failure(f"expected no unformatted warning after fmt: rc={r.returncode} err={r.stderr!r}")

    # 4. Syntax error safety: `bhopc fmt` refuses to overwrite invalid syntax
    bad = root / "bad.bhop"
    bad_text = "pub fn main( {\n"
    bad.write_text(bad_text)
    r = run_in(["fmt", str(bad)], root)
    if r.returncode != 2 or bad.read_text() != bad_text:
        raise Failure(f"fmt must leave invalid syntax untouched: rc={r.returncode}")


def case_project_c_library(compiler, tmp):
    import os
    import shutil
    import subprocess
    import sys
    from pathlib import Path

    root = Path(tmp)
    sample_src = Path(__file__).resolve().parents[2] / "samples" / "c-library"
    work = root / "c-library"
    shutil.copytree(sample_src, work)
    build_dir = work / "build"
    build_dir.mkdir(exist_ok=True)

    # 1. Run BunnyHopper unit tests inside the library
    r = subprocess.run(compiler + ["test"], cwd=str(work), capture_output=True, text=True, timeout=60)
    if r.returncode != 0 or "2 passed, 0 failed" not in r.stdout:
        raise Failure(f"c-library bhopc test failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")

    # 2 & 3. Emit static + shared libraries and C header on BOTH C and native backends
    windows = os.name == "nt"
    cc = os.environ.get("CC", "clang" if windows else "cc")
    static_lib = build_dir / ("libgeom.lib" if windows else "libgeom.a")
    system_flags = ["--rtlib=compiler-rt", "-fuse-ld=lld"] if windows else ["-lm", "-pthread"]
    exe = ".exe" if windows else ""
    ext = "dylib" if sys.platform == "darwin" else "so"
    rpath = "@executable_path" if sys.platform == "darwin" else "$ORIGIN"

    for backend in ("c", "native"):
        driver = C_COMPILER if backend == "c" and C_COMPILER else compiler
        # Do not let a previous backend's artifacts satisfy these checks.
        shlib = build_dir / ("geom.dll" if windows else f"libgeom.{ext}")
        hdr = build_dir / f"geom_{backend}.h"
        for artifact in (static_lib, shlib, hdr):
            artifact.unlink(missing_ok=True)
        r = subprocess.run(
            driver + ["build", f"--backend={backend}", "--emit-lib=static", "--emit-header", str(hdr)],
            cwd=str(work), capture_output=True, text=True, timeout=60,
        )
        if r.returncode != 0 or not hdr.exists() or not static_lib.exists():
            raise Failure(f"static lib build ({backend}) failed: rc={r.returncode} err={r.stderr!r}")
        shutil.copy(hdr, build_dir / "geom.h")

        caller_static = build_dir / f"caller_static_{backend}{exe}"
        r = subprocess.run(
            [cc, "-std=c11", f"-I{build_dir}", str(work / "c_caller" / "main.c"),
             str(static_lib), *system_flags, "-o", str(caller_static)],
            capture_output=True, text=True, timeout=60,
        )
        if r.returncode != 0:
            raise Failure(f"linking static C caller ({backend}) failed: {r.stderr}")
        out = subprocess.run([str(caller_static)], capture_output=True, text=True, timeout=10)
        if out.returncode != 0 or "hyp=5.0 clamped=10 dot=32.0" not in out.stdout:
            raise Failure(f"static C caller ({backend}) output mismatch: rc={out.returncode} out={out.stdout!r}")

        r = subprocess.run(
            driver + ["build", f"--backend={backend}", "--emit-lib=shared"],
            cwd=str(work), capture_output=True, text=True, timeout=60,
        )
        if r.returncode != 0 or not shlib.exists():
            raise Failure(f"shared lib build ({backend}) failed: rc={r.returncode} err={r.stderr!r}")

        shared_flags = [str(build_dir / "geom.lib")] if windows else [f"-L{build_dir}", "-lgeom", f"-Wl,-rpath,{rpath}"]
        caller_shared = build_dir / f"caller_shared_{backend}{exe}"
        r = subprocess.run(
            [cc, "-std=c11", f"-I{build_dir}", str(work / "c_caller" / "main.c"),
             *shared_flags, *system_flags, "-o", str(caller_shared)],
            capture_output=True, text=True, timeout=60,
        )
        if r.returncode != 0:
            raise Failure(f"linking shared C caller ({backend}) failed: {r.stderr}")
        out = subprocess.run([str(caller_shared)], capture_output=True, text=True, timeout=10)
        if out.returncode != 0 or "hyp=5.0 clamped=10 dot=32.0" not in out.stdout:
            raise Failure(f"shared C caller ({backend}) output mismatch: rc={out.returncode} out={out.stdout!r}")


def case_project_linker_controls(compiler, tmp):
    import os
    import subprocess
    from pathlib import Path

    root = Path(tmp)
    cc = os.environ.get("CC", "cc")

    # Build a static C archive with two members: one referenced, one unreferenced ("plugin" op)
    c_used = root / "used.c"
    c_plugin = root / "plugin.c"
    c_used.write_text("int used_fn(void) { return 7; }\n")
    c_plugin.write_text(
        "int kept_plugin_sym(void) { return 11; }\n"
        "int other_plugin_sym(void) { return 22; }\n"
    )
    o_used = root / "used.o"
    o_plugin = root / "plugin.o"
    archive = root / "libplug.a"
    c_flags = [cc, "-std=c11", "-c"]
    if sys.platform.startswith("linux"):
        c_flags.append("-ffunction-sections")
    subprocess.run(c_flags + [str(c_used), "-o", str(o_used)], check=True)
    subprocess.run(c_flags + [str(c_plugin), "-o", str(o_plugin)], check=True)
    subprocess.run(["ar", "rcs", str(archive), str(o_used), str(o_plugin)], check=True)

    proj = root / "app"
    (proj / "src").mkdir(parents=True)
    (proj / "src" / "main.bhop").write_text(
        'import "std/io";\n'
        'extern fn used_fn() i32;\n'
        'pub fn main() {\n'
        '    let v = unsafe { used_fn() };\n'
        '    io.print("{}\\n", v);\n'
        '}\n'
    )

    def syms_of(exe):
        r = subprocess.run(["nm", str(exe)], capture_output=True, text=True, check=True)
        return r.stdout

    # 1. Default dead-strip: unreferenced archive symbols are NOT pulled in
    (proj / "bhop.manifest").write_text(
        f"package app 0.1.0\n"
        f"target bin app src\n"
    )
    exe1 = root / "exe_default"
    r = subprocess.run(
        compiler + ["build", "--bin", "app", "-o", str(exe1), f"-L{root}", "-lplug"],
        cwd=str(proj), capture_output=True, text=True, timeout=60,
    )
    if r.returncode != 0:
        raise Failure(f"default build failed: {r.stderr}")
    s1 = syms_of(exe1)
    if "kept_plugin_sym" in s1 or "other_plugin_sym" in s1:
        raise Failure("expected unreferenced archive symbols to be absent under default dead-strip")

    # 2. Selective `keep-symbol`: keeps `kept_plugin_sym` while still stripping `other_plugin_sym`
    (proj / "bhop.manifest").write_text(
        f"package app 0.1.0\n"
        f"target bin app src\n"
        f"keep-symbol kept_plugin_sym\n"
    )
    exe2 = root / "exe_keep"
    r = subprocess.run(
        compiler + ["build", "--bin", "app", "-o", str(exe2), f"-L{root}", "-lplug"],
        cwd=str(proj), capture_output=True, text=True, timeout=60,
    )
    if r.returncode != 0:
        raise Failure(f"keep-symbol build failed: {r.stderr}")
    s2 = syms_of(exe2)
    if "kept_plugin_sym" not in s2:
        raise Failure("expected kept_plugin_sym to be retained by `keep-symbol`")
    if "other_plugin_sym" in s2:
        raise Failure("expected other_plugin_sym to still be dead-stripped")

    # 3. `lib-whole` + `dead-strip off`: retains ALL archive members and symbols (libtorch.a pattern)
    (proj / "bhop.manifest").write_text(
        f"package app 0.1.0\n"
        f"target bin app src\n"
        f"lib-whole {archive}\n"
        f"dead-strip off\n"
    )
    exe3 = root / "exe_whole"
    r = subprocess.run(
        compiler + ["build", "--bin", "app", "-o", str(exe3)],
        cwd=str(proj), capture_output=True, text=True, timeout=60,
    )
    if r.returncode != 0:
        raise Failure(f"lib-whole + dead-strip off build failed: {r.stderr}")
    s3 = syms_of(exe3)
    if "kept_plugin_sym" not in s3 or "other_plugin_sym" not in s3:
        raise Failure("expected lib-whole + dead-strip off to retain all archive symbols")


def case_completions(compiler, tmp):
    import subprocess
    for shell, needle in [
        ("zsh", "#compdef bhopc"),
        ("bash", "complete -F _bhopc_completions bhopc"),
        ("fish", "complete -c bhopc"),
    ]:
        r = subprocess.run(
            compiler + ["completions", shell],
            capture_output=True, text=True, timeout=30,
        )
        if r.returncode != 0:
            raise Failure(f"completions {shell} failed: rc={r.returncode} err={r.stderr!r}")
        if needle not in r.stdout:
            raise Failure(f"completions {shell} missing {needle!r}")
        for required in ("build", "check", "fmt", "lsp", "derive", "std/io"):
            if required not in r.stdout:
                raise Failure(f"completions {shell} missing {required!r}")


def case_watch(compiler, tmp):
    import subprocess
    from pathlib import Path
    root = Path(tmp)
    src = root / "hello.bhop"
    src.write_text('pub fn main() { let x: i64 = 42; }\n')
    env = dict(os.environ)
    env["BHOPC_WATCH_ONCE"] = "1"
    r = subprocess.run(
        compiler + ["check", "--watch", str(src)],
        capture_output=True, text=True, timeout=30, env=env,
    )
    if r.returncode != 0:
        raise Failure(f"check --watch failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")
    if "[bhopc check --watch: ok]" not in r.stderr:
        raise Failure(f"unexpected watch output: {r.stderr!r}")


def case_derive(compiler, tmp):
    import subprocess
    from pathlib import Path
    root = Path(tmp)
    src = root / "point.bhop"
    src.write_text(
        "pub struct Point: Eq, Format {\n"
        "    pub x: i64;\n"
        "    pub y: i64;\n"
        "}\n"
    )
    r = subprocess.run(
        compiler + ["derive", str(src), "--stdout"],
        capture_output=True, text=True, timeout=30,
    )
    if r.returncode != 0:
        raise Failure(f"derive --stdout failed: rc={r.returncode} err={r.stderr!r}")
    if "fn (p: Point) eq(" not in r.stdout and "eq(" not in r.stdout:
        raise Failure(f"derive output missing eq method:\n{r.stdout}")
    if "format(" not in r.stdout:
        raise Failure(f"derive output missing format method:\n{r.stdout}")


def case_coff_debug_vars(compiler, tmp):
    import shutil
    import subprocess
    from pathlib import Path

    root = Path(tmp)
    src = root / "win_dbg.bhop"
    obj = root / "win_dbg.obj"
    src.write_text(
        "fn add(a: i64, b: f64) i64 {\n"
        "    let sum = a + 42;\n"
        "    return sum + (b as i64);\n"
        "}\n"
        "pub fn main() {\n"
        "    _ = add(10, 3.5);\n"
        "}\n"
    )
    r = subprocess.run(
        compiler + [
            "build", str(src), "--emit-obj", str(obj),
            "--opt=debug", "--backend=native", "--target=aarch64-windows",
        ],
        capture_output=True, text=True, timeout=60,
    )
    if r.returncode != 0:
        raise Failure(f"aarch64-windows emit-obj failed: rc={r.returncode} err={r.stderr!r}")
    data = obj.read_bytes()
    if len(data) < 20 or data[:2] != b"\x64\xaa":
        raise Failure("expected an ARM64 COFF object")
    if b".debug$S" not in data or b"bhopc\x00" not in data:
        raise Failure("COFF object missing .debug$S or S_COMPILE3 bhopc marker")
    try:
        readobj = llvm_tool("llvm-readobj")
    except Skip:
        readobj = shutil.which("llvm-readobj")  # Windows .exe suffix
    if readobj:
        r2 = subprocess.run([readobj, "--codeview", "--relocs", str(obj)], capture_output=True, text=True, timeout=30)
        if r2.returncode != 0:
            raise Failure(f"llvm-readobj --codeview failed: rc={r2.returncode} err={r2.stderr!r}")
        for needle in ("S_COMPILE3", "Machine: ARM64", "S_REGREL32", "Register: ARM64_FP",
                       "VarName: a", "VarName: b", "S_END", "IMAGE_REL_ARM64_SECREL",
                       "IMAGE_REL_ARM64_SECTION", "FunctionLineTable", "win_dbg.bhop"):
            if needle not in r2.stdout:
                raise Failure(f"llvm-readobj --codeview missing {needle!r}:\n{r2.stdout[:2000]}")


def case_xcode_integration(compiler, tmp):
    import shutil
    import subprocess
    from pathlib import Path

    root = Path(tmp)
    # 1. bhopc editor-config xcode (+ --remove) in isolated HOME
    home = root / "home"
    home.mkdir()
    env = dict(os.environ, HOME=str(home))
    r = subprocess.run(compiler + ["editor-config", "xcode"], env=env, capture_output=True, text=True, timeout=30)
    if r.returncode != 0:
        raise Failure(f"editor-config xcode failed: rc={r.returncode} err={r.stderr!r}")
    if not (home / ".config/bhop/bhop_lldb.py").is_file():
        raise Failure("editor-config xcode did not install bhop_lldb.py")
    lldbinit = home / ".lldbinit"
    if not lldbinit.is_file() or "command script import" not in lldbinit.read_text():
        raise Failure("editor-config xcode did not update ~/.lldbinit")
    r = subprocess.run(compiler + ["editor-config", "xcode", "--remove"], env=env, capture_output=True, text=True, timeout=30)
    if r.returncode != 0 or (home / ".config/bhop/bhop_lldb.py").exists() or "bhop_lldb.py" in lldbinit.read_text():
        raise Failure(f"editor-config xcode --remove failed: rc={r.returncode} err={r.stderr!r}")

    # 2. --diagnostics=xcode format
    bad = root / "bad.bhop"
    bad.write_text('pub fn main() { let x: i64 = "oops"; }\n')
    r = subprocess.run(compiler + ["check", "--diagnostics=xcode", str(bad)], capture_output=True, text=True, timeout=30)
    if r.returncode == 0 or ": error: " not in r.stderr or "[type-mismatch]" not in r.stderr:
        raise Failure(f"unexpected --diagnostics=xcode output: rc={r.returncode} err={r.stderr!r}")

    # 3. bhopc xcode (+ xcodebuild on macOS when available)
    proj = root / "demo"
    r = subprocess.run(compiler + ["init", str(proj)], capture_output=True, text=True, timeout=30)
    if r.returncode != 0:
        raise Failure(f"bhopc init failed: {r.stderr!r}")
    r = subprocess.run(compiler + ["xcode", str(proj)], capture_output=True, text=True, timeout=30)
    if r.returncode != 0:
        raise Failure(f"bhopc xcode failed: rc={r.returncode} err={r.stderr!r}")
    xcodeproj = proj / "demo.xcodeproj"
    pbx = xcodeproj / "project.pbxproj"
    scheme = xcodeproj / "xcshareddata/xcschemes/demo.xcscheme"
    if not pbx.is_file() or not scheme.is_file():
        raise Failure("bhopc xcode missing project.pbxproj or demo.xcscheme")
    if "PBXLegacyTarget" not in pbx.read_text() or "lastKnownFileType = folder" not in pbx.read_text():
        raise Failure("project.pbxproj missing PBXLegacyTarget or live folder reference")
    if sys.platform == "darwin" and shutil.which("xcodebuild"):
        r = subprocess.run(
            ["xcodebuild", "-project", str(xcodeproj), "-scheme", "demo", "-configuration", "Debug", "build"],
            capture_output=True, text=True, timeout=120,
        )
        if r.returncode != 0:
            raise Failure(f"xcodebuild failed: rc={r.returncode}\n{r.stdout[-1000:]}\n{r.stderr[-1000:]}")
        exe = proj / ".bhop-build/xcode/demo"
        if not exe.is_file():
            raise Failure(f"xcodebuild did not produce {exe}")





CASES = [
    ("ranges", case_ranges),
    ("ranges-cached", case_ranges_cached),
    ("missing-input", case_missing_input),
    ("missing-cc", case_missing_cc),
    ("unknown-option", case_unknown_option),
    ("runtime-notices", case_runtime_notices),
    ("version", case_version),
    ("not-implemented", case_not_implemented),
    ("debug-lines", case_debug_lines),
    ("debug-symbols", case_debug_symbols),
    ("frame-pointers", case_frame_pointers),
    ("debug-columns", case_debug_columns),
    ("opt-debug", case_opt_debug),
    ("opt-debug-names", case_opt_debug_names),
    ("opt-debug-cached", case_opt_debug_cached),
    ("opt-levels-behave", case_opt_levels_behave),
    *((f"kernel-broadcast-{t}", kernel_oracle(t, "broadcast")) for t in ("c", "native", "metal", "ptx")),
    *((f"kernel-oracle-{t}", kernel_oracle(t)) for t in ("c", "native", "metal", "ptx")),
    ("extern-packed", case_extern_packed),
    ("extern-guard", case_extern_guard),
    ("extern-mma-vulkan", case_extern_mma_vulkan),
    ("extern-mma", case_extern_mma),
    ("extern-fragment", case_extern_fragment),
    ("extern-kernel-cpu", case_extern_kernel_cpu),
    ("extern-kernel", case_extern_kernel),
    ("extern-kernel-vulkan", case_extern_kernel_vulkan),
    ("ptx-kernels", case_ptx_kernels),
    ("ptx-target-versions", case_ptx_target_versions),
    ("target-cpu", case_target_cpu),
    ("d3d12-horde", case_d3d12_horde),
    ("d3d12-particles", case_d3d12_particles),
    ("d3d12-fft", case_d3d12_fft),
    ("d3d12-device", case_d3d12_device),
    ("d3d12-kernel-emission", case_d3d12_kernel_emission),
    ("gpu-portable-kernels", case_gpu_portable_kernels),
    ("gpu-tile-kernels", case_gpu_tile_kernels),
    ("check-kernel-maybe", case_check_kernel_maybe),
    ("native-windows-arm64-executable", case_native_windows_arm64_executable),
    ("windows-child-process", case_windows_child_process),
    ("windows-readiness", case_windows_readiness),
    ("windows-pipe-read", case_windows_pipe_read),
    ("c-windows-scoped-tasks", case_c_windows_scoped_tasks),
    ("native-windows-arm64-scoped-tasks", case_native_windows_arm64_scoped_tasks),
    ("native-windows-arm64-thread-callback", case_native_windows_arm64_thread_callback),
    ("native-windows-arm64-regex", case_native_windows_arm64_regex),
    ("native-windows-arm64-object", case_native_windows_arm64_object),
    ("relocated-debug-build", case_relocated_debug_build),
    ("native-target-objects", case_native_target_objects),
    ("native-x86-object", case_native_x86_object),
    ("native-x86-rotate-and-spills", case_native_x86_rotate_and_spills),
    ("native-x86-entry", case_native_x86_entry),
    ("native-range-values", case_native_range_values),
    ("native-logscan", case_native_logscan),
    ("opt3-symbols", case_opt3_symbols),
    ("opt-levels-cached", case_opt_levels_cached),
    ("opt-invalid", case_opt_invalid),
    ("lto-modes", case_lto_modes),
    ("gcc-lto-names", case_gcc_lto_names),
    ("inline-across-modules", case_inline_across_modules),
    ("inline-across-modules-extern", case_inline_across_modules_extern),
    ("extern-noop-rebuild", case_extern_noop_rebuild),
    ("coptions-key", case_coptions_key),
    ("csource-key", case_csource_key),
    ("parallel-compiles", case_parallel_compiles),
    ("dsym-cached", case_dsym_cached),
    ("symbol-macros", case_symbol_macros),
    ("inherited-streams", case_inherited_streams),
    ("reachable-code", case_reachable_code),
    ("lexical-forward", case_lexical_forward),
    ("project-manifest", case_project_manifest),
    ("project-module-identity", case_project_module_identity),
    ("project-run-test-git", case_project_run_test_git),
    ("fetch-cache-paths", case_fetch_cache_paths),
    ("check-unicode-path", case_check_unicode_path),
    ("info-manifest-root", case_info_manifest_root),
    ("leading-zero-hints", case_leading_zero_hints),
    ("info-queries", case_info_queries),
    ("info-error-hints", case_info_error_hints),
    ("fmt-unicode-directory", case_fmt_unicode_directory),
    ("fmt-stdin", case_fmt_stdin),
    ("fmt-spacing-and-continuations", case_fmt_spacing_and_continuations),
    ("editor-config-nvim", case_editor_config_nvim),
    ("editor-config-vscode", case_editor_config_vscode),
    ("lsp-basic", case_lsp_basic),
    ("debug-native-lldb", case_debug_native_lldb),
    ("completions", case_completions),
    ("watch", case_watch),
    ("derive", case_derive),
    ("coff-debug-vars", case_coff_debug_vars),
    ("xcode-integration", case_xcode_integration),
    ("project-fmt", case_project_fmt),
    ("project-c-library", case_project_c_library),
    ("project-linker-controls", case_project_linker_controls),
]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--pattern", default="*", help="glob matching a driver case name")
    global C_COMPILER
    ap.add_argument("--compiler", default=conf.DEFAULT_COMPILER)
    ap.add_argument("--c-compiler", help="driver for C emission and separate compilation")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args(argv)
    cases = [(name, case) for name, case in CASES if conf.test_matches(name, args.pattern)]
    if not cases:
        ap.error("no driver cases matching %r" % args.pattern)
    compiler = conf.compiler_command(args.compiler)
    if compiler is None:
        raise SystemExit("run.py: no compiler at %s (build it with "
                         "`make -C bootstrap`)" % args.compiler)
    C_COMPILER = conf.compiler_command(args.c_compiler) if args.c_compiler else None
    if args.c_compiler and not C_COMPILER:
        ap.error("no C backend driver at %s" % args.c_compiler)
    separate_compilation = {
        "ranges-cached", "opt-debug-cached", "opt-levels-cached", "gcc-lto-names", "lto-modes",
        "inline-across-modules", "inline-across-modules-extern", "extern-noop-rebuild",
        "coptions-key", "csource-key", "parallel-compiles", "dsym-cached", "reachable-code",
    }
    failed = skipped = 0
    for name, case in cases:
        with tempfile.TemporaryDirectory(prefix="bhop-driver-") as tmp:
            try:
                driver = C_COMPILER if C_COMPILER and name in separate_compilation else compiler
                case(driver, tmp)
            except Failure as e:
                failed += 1
                print("FAIL  %s: %s" % (name, e))
                continue
            except Skip as e:
                skipped += 1
                print("skip  %s: %s" % (name, e))
                continue
        if args.verbose:
            print("ok    %s" % name)
    print("%d passed, %d failed, %d skipped"
          % (len(cases) - failed - skipped, failed, skipped))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
