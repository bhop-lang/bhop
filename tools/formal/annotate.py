#!/usr/bin/env python3
"""Write the types bhopc inferred back into BunnyHopper source (formal-core T.5 a).

    python3 tools/formal/annotate.py <path> -o <dir> [--compiler PATH]
                                     [--dump FILE] [--report FILE]

<path> is a .bhop file or a module directory, as `bhopc check` takes it.
The annotator runs `bhopc check --dump-types=json` on it (or reads the
dump from --dump), copies it into <dir> under the same base name, and
inserts into the copy:

- the type of every `let` and `var` binding written without one
  (`let x: T = ...`, also `let (a, b): (A, B) = ...`);
- the type of every function literal parameter written without one,
  and the result type of a block literal that has none;
- the type arguments of every generic use that has none (`f[T](x)`,
  `h.at[T](xs)`, `List[T].new()`, `Pair[A, B]{ ... }`); a method's
  prefix comes from its receiver and is left as it is;
- the type of every untyped constant that took its default type, as
  `(e as T)`.

Nothing else changes, and no annotation holds a line break, so every
line keeps its number. Bodies of generic functions are annotated from
their definition, whose types name the type parameters.

A type that cannot be written at its site is not written. The reasons
(the "nameability" class of the round trip) are: a type from a module
the file does not import, a type only the standard library or the
compiler can name, an inference variable or error left in the dump, and
a site the grammar gives no place for a type (a `for` variable, a
pattern binding, the result of an arrow literal) -- the last kind is
counted, not reported.

The report (--report, JSON) lists every insertion, as
{"file", "at", "text", "kind"}, and every skipped site, as
{"file", "at", "kind", "why"}; tools/formal/roundtrip.py reads it to map
spans of the annotated copy back to the original.

Uses only the Python standard library.
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", ".."))
DEFAULT_COMPILER = os.path.join(ROOT, "bootstrap", "build", "bhopc")

# A declared name in bhopc's canonical form: `module/path:Name`.
QUALIFIED = re.compile(r"((?:[A-Za-z0-9_.-]+/)*[A-Za-z0-9_.-]+):([A-Za-z_][A-Za-z0-9_]*)")
C_QUALIFIED = re.compile(r'c:"([^"]*)":([A-Za-z_][A-Za-z0-9_]*)')
IMPORT = re.compile(r'^\s*import\s+(c\s+)?"([^"]+)"(?:\s+as\s+([A-Za-z_][A-Za-z0-9_]*))?\s*;',
                    re.M)
# What only the compiler or the standard library can spell, or what is
# left of a failed inference.
UNWRITABLE = [
    ("<error>", "an error type"), ("<none>", "no type"), ("<?>", "an unknown type"),
    ("untyped", "an untyped constant"), ("?T", None),
    ("builtin.Buf[", "builtin.Buf, which only the standard library names"),
    ("(constant expression)", "a constant expression"),
    ("#", "a closure argument of a kernel specialization"),
]


# Nodes that an `as` can follow without parentheses.
ATOMS = {"INT_LIT", "FLOAT_LIT", "CHAR_LIT", "NAME", "MEMBER", "PAREN", "CALL", "INDEX"}


class Unnameable(Exception):
    """The type cannot be written at this site; the message says why."""


def run_dump(compiler, path):
    """(status, dump lines, diagnostics) of `bhopc check --dump-types=json`."""
    p = subprocess.run([compiler, "check", path, "--diagnostics=json", "--dump-types=json"],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
    recs = [json.loads(l) for l in p.stdout.decode("utf-8", "replace").splitlines() if l.strip()]
    diags = []
    for l in p.stderr.decode("utf-8", "replace").splitlines():
        try:
            diags.append(json.loads(l))
        except ValueError:
            diags.append({"severity": "error", "slug": "<not json>", "message": l})
    return p.returncode, recs, diags


def imports_of(text):
    """({module path: the name the file binds it to}, the same for C headers)."""
    out, c = {}, {}
    for m in IMPORT.finditer(text):
        path, alias = m.group(2), m.group(3)
        if not alias:
            alias = path.rsplit("/", 1)[-1]
            if m.group(1):
                alias = alias.rsplit(".", 1)[0]
        (c if m.group(1) else out)[path] = alias
    return out, c


def split_top(s, sep=","):
    """s split at sep outside brackets and parentheses."""
    parts, depth, cur = [], 0, []
    for ch in s:
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        if ch == sep and depth == 0:
            parts.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
    if "".join(cur).strip():
        parts.append("".join(cur).strip())
    return parts


def fn_parts(t):
    """(parameter types without modes, result type) of a canonical fn type."""
    s = t
    for pre in ("pure ", "extern "):
        if s.startswith(pre):
            s = s[len(pre):]
    if not s.startswith("fn("):
        raise ValueError("not a function type: %s" % t)
    depth = 0
    for i, ch in enumerate(s):
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
            if depth == 0:
                break
    params = []
    for p in split_top(s[3:i]):
        for mode in ("mut ", "move "):
            if p.startswith(mode):
                p = p[len(mode):]
        params.append(p)
    rest = s[i + 1:].strip()
    return params, rest or "void"


def grouped_error_union(t):
    """Whether t has an error union in parentheses, as the dump writes one
    under a prefix or as another error union's value type: `[3](i32 ! E)`
    has no spelling, since types have no parentheses (A.3)."""
    for i, ch in enumerate(t):
        if ch != "(" or t[:i].endswith("fn"):
            continue
        depth = 0
        for j in range(i, len(t)):
            depth += t[j] in "([" and 1 or t[j] in ")]" and -1 or 0
            if depth == 0:
                break
        if len(split_top(t[i + 1:j])) == 1:
            return True
    return False


def mutable_view_inside(t):
    """Whether t holds a mutable view inside a tuple or a type argument,
    which no written type may (`mut-escapes`, 7.4); fn parameters may."""
    stack = []
    i = 0
    while i < len(t):
        ch = t[i]
        if ch == "(":
            stack.append("fn" if t[:i].endswith("fn") else "(")
        elif ch == "[":
            close = t.index("]", i)
            if t[i + 1:close].strip(",") == "":
                if t[close + 1:].startswith("mut ") and stack and "fn" not in stack:
                    return True
                i = close + 1
                continue
            stack.append("[")
        elif ch in ")]":
            stack.pop()
        elif (t.startswith("&mut ", i) or t.startswith("dyn mut ", i)) and stack \
                and "fn" not in stack:
            return True
        i += 1
    return False


class Printer:
    """Writes canonical types as the source of one file spells them."""

    def __init__(self, text, module):
        self.imports, self.c_imports = imports_of(text)
        self.module = module

    def c_alias(self, header):
        for path, alias in self.c_imports.items():
            if header == path or header.endswith("/" + path):
                return alias
        raise Unnameable("a type of C header %s, which the file does not import" % header)

    def type(self, t):
        for bad, why in UNWRITABLE:
            if bad in t:
                if bad == "?T" and not re.search(r"\?T\d", t):
                    continue
                raise Unnameable(why or "an inference variable")

        if grouped_error_union(t):
            raise Unnameable("an error union under a prefix or inside another error union")
        if mutable_view_inside(t):
            raise Unnameable("a mutable view inside a tuple or a type argument")
        t = C_QUALIFIED.sub(lambda m: self.c_alias(m.group(1)) + "." + m.group(2), t)
        if re.search(r"\bc_void\b", t):
            if not self.c_imports:
                raise Unnameable("`c_void`, which only a C import names")
            alias = next(iter(self.c_imports.values()))
            t = re.sub(r"\bc_void\b", alias + ".c_void", t)

        def qualify(m):
            path, name = m.group(1), m.group(2)
            if path == self.module:
                return name
            alias = self.imports.get(path)
            if alias is None:
                raise Unnameable("`%s` is in module %s, which the file does not import" % (name, path))
            return alias + "." + name
        return QUALIFIED.sub(qualify, t)

    def type_arg(self, t):
        """A type in an expression's brackets (`f[T]`, A.5 index_arg)."""
        s = self.type(t)
        if " ! " in s.replace("fn(", "\0"):
            # `T ! E` is no expression; it can only be a written type.
            raise Unnameable("an error union as a type argument in an expression")
        if s.startswith(("fn(", "pure fn(", "extern fn(")):
            raise Unnameable("a function type as a type argument in an expression")
        return s


class Annotator:
    def __init__(self, recs):
        self.recs = recs
        self.bodies = {}
        for r in recs:
            if "body" in r:
                self.bodies[r["body"]] = r
        self.inserts = []       # (file, offset, order, text, kind)
        self.skips = []         # (file, offset, kind, why)
        self.counts = {}
        self.wrapped = []       # (file, start, end) of each constant put under `as`

    def count(self, what):
        self.counts[what] = self.counts.get(what, 0) + 1

    def source_bodies(self):
        """Bodies written in source: not instances."""
        return {b for b, r in self.bodies.items() if r["kind"] != "instance"}

    def run(self, texts):
        """texts: {file path: source text}. Collects the insertions."""
        printers = {}
        def printer(b):
            body = self.bodies[b]
            f = body["file"]
            if f not in printers:
                printers[f] = Printer(texts[f], body["module"])
            return f, printers[f]

        src = self.source_bodies()
        seen = set()
        raw = {}
        const_spans = {}
        for r in self.recs:
            b = r.get("b")
            if b not in src or self.bodies[b]["file"] not in texts:
                continue
            f, pr = printer(b)
            if "bind" in r:
                if r["bind"] == "const":
                    if "init" in r:
                        const_spans.setdefault(f, []).append(tuple(r["init"]))
                    continue
                if r["typed"]:
                    continue
                key = (f, "bind", r["e"])
                if key in seen:
                    continue
                seen.add(key)
                self.site(f, r["e"], 1, lambda: ": " + pr.type(r["t"]), "bind")
            elif "lit" in r:
                params, ret = fn_parts(r["t"])
                for i, (s, e, typed) in enumerate(r["params"]):
                    if typed:
                        continue
                    key = (f, "param", e)
                    if key in seen:
                        continue
                    seen.add(key)
                    self.site(f, e, 1, lambda i=i: ": " + pr.type(params[i]), "param")
                if not r["ret_typed"] and ret != "void":
                    if r["arrow"] or "block" not in r:
                        self.count("no site: arrow literal result")
                    elif (f, "ret", r["block"]) not in seen:
                        seen.add((f, "ret", r["block"]))
                        self.site(f, r["block"], 1, lambda: pr.type(ret) + " ", "result")
            elif "use" in r:
                if r["written"]:
                    continue
                if r["kind"] == "type":
                    if r["at"] not in ("NAME", "MEMBER"):
                        self.count("no site: type use at " + r["at"])
                        continue
                    args, at = r["args"], r["e"]
                else:
                    args = r["args"][r["np"]:]
                    if not args:
                        continue
                    if r.get("resk") not in ("NAME", "MEMBER"):
                        self.count("no site: call through " + (r.get("resk") or r["at"]))
                        continue
                    if r["at"] == "CALL" and [r["s"], r["e"]] == r["res"]:
                        self.count("no site: decorator")
                        continue
                    at = r["res"][1]
                    if f not in raw:
                        raw[f] = texts[f].encode("utf-8", "surrogateescape")
                    # Spans are byte offsets.
                    written = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*$",
                                        raw[f][r["res"][0]:at].decode("utf-8", "replace"))
                    callee = re.split(r"[.:]", r["use"])[-1]
                    if not written or written.group(1) != callee:
                        # `List.from` of an array calls `List.from_array[N]`.
                        self.skips.append((f, at, "targs", "the call resolves to `%s`, "
                                           "which the source does not name" % callee))
                        self.count("nameability")
                        continue
                key = (f, "use", at)
                if key in seen:
                    continue
                seen.add(key)
                self.site(f, at, 1, lambda args=args: "[" + ", ".join(pr.type_arg(a) for a in args) + "]",
                          "targs")
        # Untyped constants that took their default type: the outermost
        # ones only, and not where the constant's type is the point
        # (the operand of `as`, a pattern, a local `const`).
        dflt = {}
        for r in self.recs:
            b = r.get("b")
            if b in src and r.get("dflt") and self.bodies[b]["file"] in texts:
                f = self.bodies[b]["file"]
                if r["p"] == "CAST" or r["p"].startswith("PAT_"):
                    continue
                if r["node"] not in ATOMS:
                    r = dict(r, wrap=True)
                if any(s <= r["s"] and r["e"] <= e for s, e in const_spans.get(f, [])):
                    continue
                dflt.setdefault(f, {})[(r["s"], r["e"])] = (r["t"], r.get("wrap", False))
        for f, spans in dflt.items():
            pr = printers.get(f) or Printer(texts[f], "")
            for (s, e), (t, wrap) in sorted(spans.items()):
                if any((s2, e2) != (s, e) and s2 <= s and e <= e2 for s2, e2 in spans):
                    continue
                try:
                    tt = pr.type(t)
                except Unnameable as ex:
                    self.skips.append((f, s, "default", str(ex)))
                    continue
                # `as` binds tighter than every binary operator.
                self.inserts.append((f, s, 0, "((" if wrap else "(", "default"))
                self.inserts.append((f, e, 2, (") as %s)" if wrap else " as %s)") % tt, "default"))
                self.wrapped.append((f, s, e))
                self.count("default")

    def site(self, f, at, order, make, kind):
        try:
            text = make()
        except Unnameable as ex:
            self.skips.append((f, at, kind, str(ex)))
            self.count("nameability")
            return
        self.inserts.append((f, at, order, text, kind))
        self.count(kind)


def apply(text, inserts):
    """text with the insertions [(offset, order, text)] made."""
    out, last = [], 0
    data = text.encode("utf-8", "surrogateescape")
    pieces = []
    for at, order, ins in sorted(inserts, key=lambda x: (x[0], x[1])):
        pieces.append(data[last:at])
        pieces.append(ins.encode("utf-8"))
        last = at
    pieces.append(data[last:])
    return b"".join(pieces)


def annotate(path, outdir, recs):
    """Copies path into outdir with the annotations; returns the report."""
    base = os.path.basename(os.path.normpath(path))
    dest = os.path.join(outdir, base)
    if os.path.isdir(path):
        shutil.copytree(path, dest)
    else:
        shutil.copyfile(path, dest)
    texts = {}
    for r in recs:
        if "body" in r and r["file"] not in texts and os.path.isfile(r["file"]):
            with open(r["file"], "rb") as fh:
                texts[r["file"]] = fh.read().decode("utf-8", "surrogateescape")
    a = Annotator(recs)
    a.run(texts)
    by_file = {}
    for f, at, order, text, kind in a.inserts:
        by_file.setdefault(f, []).append((at, order, text))
    src_root = os.path.abspath(path)
    report = {"inserts": [], "skips": [], "counts": a.counts, "files": {},
              "wrapped": [{"file": f, "s": s, "e": e} for f, s, e in a.wrapped]}
    for f, ins in by_file.items():
        absf = os.path.abspath(f)
        rel = "" if absf == src_root else os.path.relpath(absf, src_root)
        if rel.startswith(".."):
            continue            # not a file of this test
        target = dest if rel == "" else os.path.join(dest, rel)
        with open(target, "wb") as fh:
            fh.write(apply(texts[f], ins))
        report["files"][f] = target
    for f, at, order, text, kind in a.inserts:
        report["inserts"].append({"file": f, "at": at, "order": order, "text": text, "kind": kind})
    for f, at, kind, why in a.skips:
        report["skips"].append({"file": f, "at": at, "kind": kind, "why": why})
    report["dest"] = dest
    return report


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("path")
    ap.add_argument("-o", dest="outdir", required=True, help="directory for the annotated copy")
    ap.add_argument("--compiler", default=DEFAULT_COMPILER)
    ap.add_argument("--dump", help="read this dump instead of running bhopc")
    ap.add_argument("--report", help="write the report (JSON) here")
    args = ap.parse_args(argv)
    if args.dump:
        with open(args.dump) as fh:
            recs = [json.loads(l) for l in fh if l.strip()]
    else:
        status, recs, diags = run_dump(args.compiler, args.path)
        if status != 0:
            print("annotate.py: bhopc check exited %d; nothing to annotate" % status, file=sys.stderr)
            return 1
    os.makedirs(args.outdir, exist_ok=True)
    report = annotate(args.path, args.outdir, recs)
    if args.report:
        with open(args.report, "w") as fh:
            json.dump(report, fh, indent=1)
    for s in report["skips"]:
        print("%s: offset %d: %s not written: %s" % (s["file"], s["at"], s["kind"], s["why"]))
    print("annotated %s: %s" % (report["dest"], ", ".join(
        "%d %s" % (n, k) for k, n in sorted(report["counts"].items()))))
    return 0


if __name__ == "__main__":
    sys.exit(main())
