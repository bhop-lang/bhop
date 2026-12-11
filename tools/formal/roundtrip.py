#!/usr/bin/env python3
"""The annotation round trip of formal-core T.5 (a).

    python3 tools/formal/roundtrip.py [paths...] [--compiler PATH] [--jobs N]
                                      [--oracle] [--no-run] [--keep DIR]
                                      [--json FILE] [--verbose]

For every test that `bhopc check` accepts (default: tests/conformance),
the runner writes every inferred type back into the source with
tools/formal/annotate.py, checks the annotated copy again, and compares:

- the outcome: the annotated copy must be accepted with the same
  warnings, and a run-mode test must still pass (unless --no-run);
- the dumped types: every expression, binding, function literal and
  generic use of the original must have the same type, coercion,
  resolution and flags in the annotated copy, and the same instances
  must exist.

--oracle adds the accepted programs of the oracle generator
tests/oracle/arith.py, compared on types only.

Each failure is classified (formal-core T.5 a) as:

  printer      the annotator wrote a type that does not parse, names the
               wrong thing, or says something else than the dump
  nameability  a type that the dump holds cannot be written at its site
               (the annotator's skips; also `not-public` on an annotation)
  lemma-u      the annotated program is checked to different types, or
               rejected at an annotation (the inferred solution is not
               the unique one the annotations force)
  k1           the types are the same but a decision differs: a coercion,
               a chain or `??` form, an unwrap, or the program's behaviour

The classification is mechanical; every lemma-u and k1 case needs a
look before it is called a finding (formal/roundtrip.md).

Skipped annotation sites are counted per reason, not failures. The
instance-edge assertion (formal-core T.6) is checked on every dump: any
`"assert"` record is reported.

Uses only the Python standard library.
"""

import argparse
import bisect
import json
import os
import random
import sys
import tempfile
import time
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tests"))
sys.path.insert(0, os.path.join(ROOT, "tests", "oracle"))

import annotate                                    # noqa: E402
import run as conformance                          # noqa: E402

DEFAULT_COMPILER = os.path.join(ROOT, "bootstrap", "build", "bhopc")
DEFAULT_TESTS = os.path.join(ROOT, "tests", "conformance")

# Node fields compared between the original and the annotated dump.
TYPE_FIELDS = ("t", "rt", "ta")
DECISION_FIELDS = ("c", "f", "raw", "conv", "r", "rd")
# Nodes whose own type a decision of D picks (Core-T 4): the chain's
# flattening, the form of `??`, what `try` and `catch` unwrap. A different
# type there, with every binding's type the same, is a K1 failure.
DECISION_NODES = {"CHAIN", "COALESCE", "TRY", "CATCH"}
ALL_FIELDS = TYPE_FIELDS + DECISION_FIELDS + ("args",)
# Errors that say an annotation is not well formed as written.
PRINTER_SLUGS = {"syntax-error", "not-a-type", "undefined-name", "unknown-member",
                 "type-argument-count", "unknown-module", "missing-expected-type"}
# `mut-escapes` once the annotator keeps mutable views out of written
# tuples and type arguments: a type argument written in a generic body
# (`once[T](mut it)`) is a written type that contains `T`, which takes
# away 3.6's exception for a `mut T` parameter.
NAMEABILITY_SLUGS = {"not-public", "mut-escapes"}
# A partial annotation (some type arguments could not be written) may be
# rejected at a strict argument or a knowledge point, as T.5 (b) allows
# an erasure to be; those errors, away from any annotation, count against
# nameability. Each needs a look all the same (formal/roundtrip.md).
PARTIAL_SLUGS = {"type-mismatch", "cannot-infer-type", "try-without-error"}


class Source:
    """One file's insertions: maps offsets between original and copy."""

    def __init__(self, inserts):
        ins = sorted((i["at"], i["order"], len(i["text"].encode("utf-8")), i)
                     for i in inserts)
        self.ins = ins
        self.at = [x[0] for x in ins]
        self.before = [0]                   # bytes inserted before ins[k]
        for x in ins:
            self.before.append(self.before[-1] + x[2])

    def new_range(self, o):
        """Possible offsets in the copy of original offset o."""
        lo = bisect.bisect_left(self.at, o)
        hi = bisect.bisect_right(self.at, o)
        return o + self.before[lo], o + self.before[hi]

    def old(self, n):
        """(original offset, insertion or None) of copy offset n."""
        shift = 0
        for at, order, ln, rec in self.ins:
            if n < at + shift:
                break
            if n < at + shift + ln:
                return at, rec
            shift += ln
        return n - shift, None


def line_starts(data):
    out = [0]
    for i, b in enumerate(data):
        if b == 10:
            out.append(i + 1)
    return out


def body_keys(recs):
    """{body number: a key that names the same body in both dumps}."""
    keys, seen = {}, Counter()
    for r in recs:
        if "body" in r:
            k = (r["module"], r["fn"], r["kind"], tuple(r.get("args", ())))
            seen[k] += 1
            keys[r["body"]] = k + (seen[k],)
    return keys


def rec_kind(r):
    for k in ("node", "bind", "lit", "use", "assert"):
        if k in r:
            return k, (r[k] if k in ("node", "bind", "use") else "")
    return None, None


class Case:
    def __init__(self, name, path, mode):
        self.name = name
        self.path = path        # a .bhop file or module directory
        self.mode = mode        # "test", "oracle"
        self.status = None      # "rejected", "ok", "fail", "error"
        self.failures = []      # [(class, detail)]
        self.skips = Counter()
        self.counts = Counter()
        self.asserts = []
        self.seconds = 0.0
        self.no_run = False

    def fail(self, cls, detail):
        self.failures.append((cls, detail))


def relpath(f, root):
    absf, absr = os.path.abspath(f), os.path.abspath(root)
    if absf == absr:
        return ""
    return os.path.relpath(absf, absr)


def compare(case, path, dest, recs0, recs1, report, diags0, diags1):
    """Fills case.failures from the two dumps."""
    # A C header's types are named by its path: the copy's are the same.
    old_dir, new_dir = os.path.dirname(os.path.abspath(path)), os.path.dirname(dest)
    recs1 = [json.loads(json.dumps(r).replace(json.dumps(new_dir)[1:-1], json.dumps(old_dir)[1:-1]))
             for r in recs1]
    srcs = {}
    by_file = {}
    for i in report["inserts"]:
        by_file.setdefault(i["file"], []).append(i)
    keys0, keys1 = body_keys(recs0), body_keys(recs1)
    files0 = {r["body"]: r["file"] for r in recs0 if "body" in r}
    for f in set(files0.values()):
        srcs[f] = Source(by_file.get(f, []))

    # Index the annotated records by (body, record kind, node kind, start).
    index = {}
    for r in recs1:
        b = r.get("b")
        if b is None:
            continue
        k, sub = rec_kind(r)
        index.setdefault((keys1[b], k, sub, r["s"]), []).append(r)

    inserted_bind = {}
    for i in report["inserts"]:
        if i["kind"] == "bind":
            inserted_bind[(i["file"], i["at"])] = i["text"][2:]

    # The same bodies, instances included.
    b0, b1 = set(keys0.values()), set(keys1.values())
    for k in sorted(b0 - b1, key=str)[:3]:
        case.fail("lemma-u", "body %s %s%s is gone after annotation" % (k[2], k[1], list(k[3])))
    for k in sorted(b1 - b0, key=str)[:3]:
        case.fail("lemma-u", "body %s %s%s appears after annotation" % (k[2], k[1], list(k[3])))

    # A constant put under `as` takes its type from the `as` now.
    wrapped = {}
    for w in report.get("wrapped", ()):
        wrapped.setdefault(w["file"], []).append((w["s"], w["e"]))

    shown = Counter()
    used = set()
    for r in recs0:
        b = r.get("b")
        if b is None:
            continue
        k, sub = rec_kind(r)
        if k == "assert":
            continue
        if k == "node" and any(ws <= r["s"] and r["e"] <= we
                               for ws, we in wrapped.get(files0[b], ())):
            continue
        src = srcs[files0[b]]
        slo, shi = src.new_range(r["s"])
        elo, ehi = src.new_range(r["e"])
        # Several nodes may share a span (a decorator's call); take the
        # one that agrees if there is one, and each one once.
        cands = [c for s in range(slo, shi + 1) for c in index.get((keys0[b], k, sub, s), ())
                 if elo <= c["e"] <= ehi and id(c) not in used]
        match = next((c for c in cands if all(r.get(f) == c.get(f) for f in ALL_FIELDS)),
                     cands[0] if cands else None)
        if match is not None:
            used.add(id(match))
        if match is None:
            # A node whose span an annotation splits (the callee of
            # `f[T](x)`) is not found again; that is no difference.
            case.counts["unmatched " + (sub or k)] += 1
            continue
        case.counts["compared"] += 1
        where = "%s:%d" % (relpath(files0[b], path) or os.path.basename(path), r["s"])
        if k == "bind":
            if r["t"] != match["t"]:
                text = inserted_bind.get((files0[b], r["e"]))
                cls = "printer" if text is not None else "lemma-u"
                if shown[cls] < 5:
                    case.fail(cls, "%s: binding `%s` was %s, is %s" % (
                        where, r["bind"], r["t"], match["t"]))
                shown[cls] += 1
            continue
        if k == "use":
            if r["args"] != match["args"] or r["use"] != match["use"]:
                if shown["lemma-u"] < 5:
                    case.fail("lemma-u", "%s: use of %s%s is %s%s" % (
                        where, r["use"], r["args"], match["use"], match["args"]))
                shown["lemma-u"] += 1
            continue
        if k == "lit":
            if r["t"] != match["t"]:
                if shown["lemma-u"] < 5:
                    case.fail("lemma-u", "%s: literal was %s, is %s" % (where, r["t"], match["t"]))
                shown["lemma-u"] += 1
            continue
        diff_t = [f for f in TYPE_FIELDS if r.get(f) != match.get(f)]
        diff_d = [f for f in DECISION_FIELDS if r.get(f) != match.get(f)]
        if diff_t and sub not in DECISION_NODES:
            if shown["lemma-u"] < 5:
                case.fail("lemma-u", "%s: %s %s was %s, is %s" % (
                    where, sub, "/".join(diff_t), [r.get(f) for f in diff_t],
                    [match.get(f) for f in diff_t]))
            shown["lemma-u"] += 1
        elif diff_t or diff_d:
            diff_d = diff_t + diff_d
            if shown["k1"] < 5:
                case.fail("k1", "%s: %s %s was %s, is %s" % (
                    where, sub, "/".join(diff_d), [r.get(f) for f in diff_d],
                    [match.get(f) for f in diff_d]))
            shown["k1"] += 1
    for cls, n in shown.items():
        if n > 5:
            case.fail(cls, "... %d more" % (n - 5))

    # The same warnings, at the same lines.
    def warn_set(diags, root):
        return {(d.get("slug"), relpath(d.get("file", ""), root), d.get("line"))
                for d in diags if d.get("severity") == "warning"}
    # Writing a deprecated type's name is a use of it, and warns. The
    # test's expected warnings then no longer hold, so it is not run.
    loc = Locator(report)
    named = [d for d in diags1 if d.get("slug") == "deprecated" and loc.insertion(d)]
    if named:
        case.counts["not run: an annotation names a deprecated declaration"] += 1
        case.no_run = True
    diags1 = [d for d in diags1 if d not in named]
    w0, w1 = warn_set(diags0, path), warn_set(diags1, dest)
    for w in sorted(w1 - w0, key=str):
        case.fail("lemma-u", "new warning %s at %s:%s" % w)
    for w in sorted(w0 - w1, key=str):
        case.fail("k1", "warning %s at %s:%s is gone" % w)


class Locator:
    """Finds the insertion, if any, that a diagnostic of the copy points into."""

    def __init__(self, report):
        self.srcs = {}
        self.by_file = {}
        for i in report["inserts"]:
            f = os.path.abspath(report["files"].get(i["file"], i["file"]))
            self.by_file.setdefault(f, []).append(i)

    def insertion(self, d):
        f = os.path.abspath(d.get("file", ""))
        if f not in self.by_file or not d.get("line"):
            return None
        if f not in self.srcs:
            with open(f, "rb") as fh:
                self.srcs[f] = (Source(self.by_file[f]), line_starts(fh.read()))
        src, starts = self.srcs[f]
        line = d["line"]
        if line > len(starts):
            return None
        return src.old(starts[line - 1] + max(d.get("col", 1) - 1, 0))[1]


def classify_errors(case, dest, report, diags1):
    """Classifies the errors of a rejected annotated copy."""
    loc = Locator(report)
    for d in diags1:
        if d.get("severity") != "error":
            continue
        f = os.path.abspath(d.get("file", ""))
        ins = loc.insertion(d)
        slug = d.get("slug")
        where = "%s:%s" % (relpath(f, dest) or os.path.basename(dest), d.get("line"))
        partial = ins is None and slug in PARTIAL_SLUGS and any(
            sk["kind"] == "targs" for sk in report["skips"])
        if slug in NAMEABILITY_SLUGS or partial:
            cls = "nameability"
        elif slug in PRINTER_SLUGS:
            cls = "printer"
        else:
            cls = "lemma-u"
        detail = "%s: error[%s] %s" % (where, slug, d.get("message", ""))
        if partial:
            detail += " (type arguments left unwritten: %s)" % "; ".join(sorted(
                {sk["why"] for sk in report["skips"] if sk["kind"] == "targs"}))
        if ins is not None:
            detail += " (in the inserted %s `%s`)" % (ins["kind"], ins["text"])
        case.fail(cls, detail)


def round_trip(case, compiler, workroot, run_tests):
    t0 = time.time()
    try:
        status, recs0, diags0 = annotate.run_dump(compiler, case.path)
    except Exception as e:      # a timeout, unreadable output
        case.status = "error"
        case.fail("error", "bhopc check: %s" % e)
        return case
    if status != 0:
        case.status = "rejected"
        return case
    case.asserts += [r for r in recs0 if "assert" in r]
    work = tempfile.mkdtemp(prefix="rt-", dir=workroot)
    report = annotate.annotate(case.path, work, recs0)
    dest = report["dest"]
    for s in report["skips"]:
        case.skips[s["why"]] += 1
    case.counts.update(report["counts"])
    try:
        status1, recs1, diags1 = annotate.run_dump(compiler, dest)
    except Exception as e:
        case.status = "error"
        case.fail("error", "bhopc check of the annotated copy: %s" % e)
        return case
    case.asserts += [r for r in recs1 if "assert" in r]
    if status1 != 0:
        classify_errors(case, dest, report, diags1)
        if not case.failures:
            case.fail("lemma-u", "bhopc check exited %d without an error" % status1)
    else:
        compare(case, case.path, dest, recs0, recs1, report, diags0, diags1)
        if run_tests and case.mode == "test" and not case.failures and not case.no_run:
            test = conformance.load(dest)
            if not test.parse_only and test.error is None:
                why = conformance.execute(test, [compiler], None)
                if why is not None:
                    orig = conformance.execute(conformance.load(case.path), [compiler], None)
                    if orig is None:
                        case.fail("k1", "the annotated test fails: %s" % why.splitlines()[0])
    case.status = "fail" if case.failures else "ok"
    case.seconds = time.time() - t0
    return case


def guarded(case, compiler, workroot, run_tests):
    """round_trip, with a crash of the runner reported as the case's error."""
    try:
        return round_trip(case, compiler, workroot, run_tests)
    except Exception as e:
        case.status = "error"
        case.fail("error", "the round trip crashed: %r" % e)
        return case


def oracle_cases(workroot):
    """The programs of the arith oracle generator, written to files."""
    out = []
    d = os.path.join(workroot, "oracle")
    os.makedirs(d)
    import arith
    rng = random.Random(1)
    for p in arith.make_programs(arith.select_cases(rng, 2000)):
        path = os.path.join(d, "arith-%s.bhop" % p.name)
        with open(path, "w") as fh:
            fh.write(p.source)
        out.append(Case("oracle/arith/" + p.name, path, "oracle"))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("paths", nargs="*")
    ap.add_argument("--compiler", default=DEFAULT_COMPILER)
    ap.add_argument("--jobs", type=int, default=min(os.cpu_count() or 4, 12))
    ap.add_argument("--oracle", action="store_true", help="add the oracle corpora")
    ap.add_argument("--no-run", action="store_true", help="compare types only")
    ap.add_argument("--keep", metavar="DIR", help="keep the annotated copies here")
    ap.add_argument("--json", metavar="FILE", help="write every result here")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args(argv)
    compiler = os.path.abspath(args.compiler)
    t0 = time.time()

    if args.keep:
        os.makedirs(args.keep, exist_ok=True)
        tmp = None
        workroot = os.path.abspath(args.keep)
    else:
        tmp = tempfile.TemporaryDirectory(prefix="kee-roundtrip-")
        workroot = tmp.name
    paths = args.paths or [DEFAULT_TESTS]
    cases = []
    for t in conformance.find_tests(paths):
        name = os.path.relpath(t, ROOT)
        cases.append(Case(t if name.startswith("..") else name, os.path.abspath(t), "test"))
    if args.oracle:
        cases += oracle_cases(workroot)

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        done = list(pool.map(lambda c: guarded(c, compiler, workroot, not args.no_run), cases))

    by_status = Counter(c.status for c in done)
    by_class = Counter()
    failed = [c for c in done if c.failures]
    for c in failed:
        for cls in sorted({f[0] for f in c.failures}):
            by_class[cls] += 1
    skips, counts = Counter(), Counter()
    for c in done:
        skips.update(c.skips)
        counts.update(c.counts)
    asserts = [(c.name, a) for c in done for a in c.asserts]

    for c in failed:
        print("FAIL %s" % c.name)
        for cls, detail in c.failures:
            print("  [%s] %s" % (cls, detail))
    for name, a in asserts:
        print("ASSERT %s: %s" % (name, json.dumps(a)))
    if args.verbose:
        for why, n in skips.most_common():
            print("skip %5d  %s" % (n, why))
        for what, n in sorted(counts.items()):
            print("count %5d  %s" % (n, what))
    print("%d programs: %d accepted (%d round-tripped, %d failed), %d rejected, %d errors" % (
        len(done), by_status["ok"] + by_status["fail"], by_status["ok"], by_status["fail"],
        by_status["rejected"], by_status["error"]))
    print("failures by class: %s" % (", ".join("%s %d" % kv for kv in sorted(by_class.items()))
                                      or "none"))
    print("annotations: %s" % ", ".join("%d %s" % (n, k) for k, n in sorted(counts.items())
                                        if not k.startswith(("unmatched", "compared"))))
    print("skipped sites: %d; instance-edge assertions: %d; %.0f s" % (
        sum(skips.values()), len(asserts), time.time() - t0))
    if args.json:
        with open(args.json, "w") as fh:
            json.dump([{"name": c.name, "status": c.status, "failures": c.failures,
                        "skips": dict(c.skips), "asserts": c.asserts} for c in done], fh, indent=1)
    if tmp:
        tmp.cleanup()
    return 1 if failed or asserts else 0


if __name__ == "__main__":
    sys.exit(main())
