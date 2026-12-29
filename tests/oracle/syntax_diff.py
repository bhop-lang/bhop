#!/usr/bin/env python3
"""Syntax oracle: differential test of the compiler's parser against Appendix A.

Spec: Appendix A (grammar, A.1 token classes and contextual keywords, A.7, A.8)
and chapter 2 (lexical structure). Contract: docs/test-contract.md section 5.

Every input is classified by tools/grammar/check.py's LALR(1) tables, an
independent implementation of Appendix A, and checked with

    bhopc check <file> --stop-after=parse --diagnostics=json

The two must agree:

- the grammar accepts: bhopc reports no `syntax-error` and no lexical error
  (a slug whose spec section is 2.x in docs/diagnostics.md). Other errors are
  allowed, since the grammar cannot judge the A.7 forms.
- the grammar rejects: bhopc reports `syntax-error` or a lexical error, and a
  `syntax-error` (or lexical error) on the line of the token the grammar
  could not accept.
- a crash, a hang (5 s), an exit status other than 0 or 1, or standard error
  that is not one JSON diagnostic per line is always a failure.

Inputs are the ```c examples that check.py parses, seeded token-level
mutations of them, and small programs derived from the grammar's productions.
Each disagreement is printed with a reduced reproduction.

    python3 tests/oracle/syntax_diff.py [--compiler PATH] [--seed N]
        [--count N] [--generate N] [--jobs N] [--self-check] [-v]
"""

import argparse
import json
import multiprocessing
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                     "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tools", "grammar"))
import check  # noqa: E402  (tools/grammar/check.py)

DIAGNOSTICS = os.path.join(ROOT, "docs", "diagnostics.md")
DEFAULT_COMPILER = os.path.join(ROOT, "bootstrap", "build", "bhopc")
TIMEOUT = 5.0
SYNTAX_ERROR = "syntax-error"
# A.8 rule 14: a `?` after an expression that begins no optional chain is
# not a program, and the compiler reports it with this slug instead of
# `syntax-error`. It is judged as a syntax rejection, on the same line rule.
SYNTAX_SLUGS = {SYNTAX_ERROR, "postfix-question"}


# ---------------------------------------------------------------------------
# The grammar side

class Grammar:
    """Appendix A as two LALR(1) tables built by check.py.

    `loose` is exactly check.py's table, in which every contextual keyword is
    an IDENT; it decides how examples are split and wrapped, as check.py does.

    `strict` keeps the contextual keywords that the grammar quotes ("view",
    "task_local", "once", "c") as tokens of their own. check.py reads them as
    IDENT to prove they cause no ambiguity, so it accepts `x struct S {}`; by
    A.1 they are keywords in those positions, so the strict table rejects it.
    The other contextual keywords (`result`, `cancelled`, the options of
    `spawn` and `scope`) are IDENTs whose spelling the compiler checks, and
    stay IDENT in both.
    """

    def __init__(self):
        self.reserved, contextual = check.keywords()
        src = "\n".join(check.code_blocks(check.GRAMMAR, "ebnf"))
        tokens = check.tokenize_ebnf(src)

        reader = check.EbnfParser(tokens, as_ident=contextual)
        g = check.Grammar(*reader.rules())
        self.loose = check.Table(g, "module")
        self.loose_actions, conflicts = self.loose.actions()
        if conflicts:
            sys.exit("syntax_diff: the grammar has conflicts; run tools/grammar/check.py")
        # check.parse reads the goto table from a global that check.main sets.
        check.goto = goto_table(self.loose)

        self.quoted = {w for w in reader.literals if w in contextual}
        strict_reader = check.EbnfParser(tokens, as_ident=contextual - self.quoted)
        self.g = check.Grammar(*strict_reader.rules())
        self.strict = check.Table(self.g, "module")
        self.actions, conflicts = self.strict.actions()
        if conflicts:
            sys.exit("syntax_diff: the grammar with quoted contextual keywords "
                     "has conflicts")
        self.goto = goto_table(self.strict)
        # LALR lookaheads may allow both in one state, but only for the same
        # reduction; the token is looked at again after it.
        for state in self.actions:
            for w in self.quoted:
                a = state.get('"%s"' % w)
                if w not in ("scoped", "once", "rank") and a and state.get("IDENT", a) != a:
                    sys.exit("syntax_diff: %s and IDENT can both appear "
                             "(contradicts A.1)" % w)

        # One identifier and one literal, so that a mutation can also put a
        # name where a contextual keyword was, or a value where a type was.
        self.vocabulary = (sorted(self.reserved | self.quoted) + sorted(check.PUNCT)
                           + ["x", "1"])

    def loose_parses(self, src):
        try:
            check.parse(src, self.loose_actions, self.loose.prods, self.reserved)
            return True
        except SyntaxError:
            return False

    def classify(self, src):
        """Returns None if `src` is a module, else (lines, message).

        `lines` is the set of lines a compiler may report the error on: the
        line of the first token that cannot continue a valid prefix. At the
        end of input it is either the line of the last token or the last
        line, since both are reasonable places to say that the file ended.
        """
        toks = []
        try:
            for tok in check.lex(src):
                toks.append(tok)
        except SyntaxError:
            pos = lex_failure(src, toks)
            return {line_of(src, pos)}, "cannot lex %r" % src[pos:pos + 10]
        toks.append(("end", "", len(src)))
        stack = [0]
        i = 0
        while True:
            kind, text, pos = toks[i]
            act = self.actions[stack[-1]]
            if kind == "end":
                sym = check.END
            elif kind == "ident":
                if text in self.reserved:
                    sym = '"%s"' % text
                # A.1: these contextual keywords need one token of lookahead.
                elif text == "rank" and '"rank"' in act and check.CLASS.get(toks[i + 1][0]) == "INT":
                    sym = '"rank"'
                elif (text == "scoped" and '"scoped"' in act and toks[i + 1][0] == "ident"
                      and toks[i + 1][1] not in self.reserved):
                    sym = '"scoped"'
                elif text == "once" and '"once"' in act and toks[i + 1][1] == "fn":
                    sym = '"once"'
                elif text in self.quoted and "IDENT" not in act:
                    sym = '"%s"' % text     # a keyword only where IDENT cannot be
                else:
                    sym = "IDENT"
            elif kind == "punct":
                sym = '"%s"' % text
            else:
                sym = check.CLASS[kind]
            a = act.get(sym)
            if a is None:
                if kind == "end":
                    lines = {line_of(src, len(src.rstrip()))}
                    if i > 0:
                        lines.add(line_of(src, toks[i - 1][2]))
                    return lines, "unexpected end of input"
                return {line_of(src, pos)}, "unexpected %r" % text
            if a[0] == "s":
                stack.append(a[1])
                i += 1
            elif a[0] == "r":
                lhs, rhs = self.strict.prods[a[1]]
                if rhs:
                    del stack[-len(rhs):]
                stack.append(self.goto[stack[-1]][lhs])
            else:
                return None


def goto_table(t):
    return [{s: d for s, d in t.trans[i].items() if s in t.nts}
            for i in range(len(t.states))]


def line_of(src, pos):
    return src.count("\n", 0, pos) + 1


def lex_failure(src, toks):
    """Position where check.lex stopped: after the last token and whitespace."""
    pos = toks[-1][2] + len(toks[-1][1]) if toks else 0
    while pos < len(src):
        m = check.LEX.match(src, pos)
        if not m or m.group("ws") is None:
            break
        pos = m.end()
    return pos


# ---------------------------------------------------------------------------
# Inputs

class Input:
    def __init__(self, origin, text):
        self.origin = origin
        self.text = text


def example_inputs(gram, stats):
    """The ```c examples, as complete files.

    check.py's try_parse removes or replaces `...`, splits an example into
    top-level units, and consumes the longest run of units that parses as a
    module or, failing that, as a function body. The same decisions are
    replayed here to produce one file: module runs as they are, body runs
    wrapped in a function. If the joined file does not parse (an `import`
    after a wrapped run, say), each run becomes an input of its own.
    """
    out = []
    for path in check.documents():
        rel = os.path.relpath(path, ROOT)
        for n, block in enumerate(check.code_blocks(path, "c"), 1):
            stats["examples"] += 1
            origin = "%s, example %d" % (rel, n)
            if check.try_parse(block, gram.loose_actions, gram.loose.prods,
                               gram.reserved) is not None:
                stats["examples check.py rejects"] += 1
                continue
            runs = example_runs(gram, block)
            texts = [file_of(runs)]
            if gram.classify(texts[0]) is not None:
                texts = [file_of([r]) for r in runs]
            for k, text in enumerate(texts):
                suffix = "" if len(texts) == 1 else " (part %d)" % (k + 1)
                if gram.classify(text) is None:
                    out.append(Input(origin + suffix, text))
                else:
                    stats["examples rejected by A.1 contextual keywords"] += 1
    return out


def example_runs(gram, block):
    for text in (block.replace("...", ""), block.replace("...", "_x")):
        try:
            units = check.units(text)
        except SyntaxError:
            continue
        runs = []
        i = 0
        while i < len(units):
            for k in range(len(units), i, -1):
                chunk = "".join(units[i:k])
                if gram.loose_parses(chunk):
                    runs.append(("module", chunk))
                    break
                if gram.loose_parses(wrap(chunk, 0)):
                    runs.append(("body", chunk))
                    break
            else:
                break
            i = k
        else:
            return runs
    raise AssertionError("try_parse accepted an example that cannot be replayed")


def wrap(chunk, n):
    # check.py's wrapper; numbered so that a file of several runs has
    # distinct function names.
    return "fn __example%s() {\n%s\n}" % (n or "", chunk)


def file_of(runs):
    parts = []
    for n, (kind, chunk) in enumerate(runs, 1):
        parts.append(chunk if kind == "module" else wrap(chunk, n))
    return "\n".join(parts) + "\n"


def tokens(text):
    return [(t, pos, pos + len(t)) for _, t, pos in check.lex(text)]


def splice(text, start, end, new):
    # Spaces around new text keep it from merging with its neighbours into
    # another token; they never change a line number.
    return text[:start] + " " + new + " " + text[end:]


def mutate(text, rng, vocabulary):
    toks = tokens(text)
    if not toks:
        return None, None
    op = rng.choice(("delete", "duplicate", "swap", "replace", "insert"))
    i = rng.randrange(len(toks))
    t, s, e = toks[i]
    if op == "delete":
        return splice(text, s, e, ""), "delete %r" % t
    if op == "duplicate":
        return splice(text, s, e, t + " " + t), "duplicate %r" % t
    if op == "swap":
        if i + 1 >= len(toks):
            return None, None
        u, s2, e2 = toks[i + 1]
        middle = text[e:s2] or " "
        return (text[:s] + " " + u + middle + t + " " + text[e2:],
                "swap %r %r" % (t, u))
    word = rng.choice(vocabulary)
    if op == "replace":
        if word == t:
            return None, None
        return splice(text, s, e, word), "replace %r with %r" % (t, word)
    return splice(text, s, s, word), "insert %r before %r" % (word, t)


def mutation_inputs(seeds, count, rng, vocabulary):
    out = []
    seen = {s.text for s in seeds}
    attempts = 0
    while len(out) < count and attempts < count * 20:
        attempts += 1
        seed = rng.choice(seeds)
        text, what = mutate(seed.text, rng, vocabulary)
        if text is None:
            continue
        if rng.random() < 0.2:          # some inputs carry two changes
            text2, what2 = mutate(text, rng, vocabulary)
            if text2 is not None:
                text, what = text2, what + "; " + what2
        if text in seen:
            continue
        seen.add(text)
        out.append(Input("%s, mutated: %s" % (seed.origin, what), text))
    return out


TERMINAL_TEXT = {
    "IDENT": ("x", "y", "T", "f", "_", "Point"),
    "INT": ("1", "0", "0xFF", "1_000"),
    "FLOAT": ("1.5", "2e3"),
    "CHAR": ("'a'",),
    "STRING": ('"s"',),
    "CSTRING": ('c"s"',),
    "BSTRING": ('b"s"',),
}


def grammar_inputs(gram, count, rng):
    """Small random derivations of `module` from the strict productions.

    Below a random depth any production may be chosen; past it, only those
    that reach terminals soonest, so every derivation ends.
    """
    by_lhs = gram.g.by_lhs
    height = {}
    changed = True
    while changed:
        changed = False
        for lhs, rhss in by_lhs.items():
            for rhs in rhss:
                if all(s not in by_lhs or s in height for s in rhs):
                    h = 1 + max([height.get(s, 0) for s in rhs] or [0])
                    if h < height.get(lhs, 1 << 30):
                        height[lhs] = h
                        changed = True

    def rhs_height(rhs):
        return max([height[s] for s in rhs if s in by_lhs] or [0])

    def derive(sym, depth, limit, out):
        if len(out) > 400:
            raise OverflowError
        if sym not in by_lhs:
            if sym == "INT" and out and out[-1] == ".":
                # Digits after `.` form a decimal integer (2.7), so `t.0xFF`
                # is not a tuple index although check.py lexes it as one.
                out.append(rng.choice(("0", "1")))
            elif sym in TERMINAL_TEXT:
                out.append(rng.choice(TERMINAL_TEXT[sym]))
            else:
                out.append(sym[1:-1])
            return
        choices = by_lhs[sym]
        if depth >= limit:
            best = min(rhs_height(r) for r in choices)
            choices = [r for r in choices if rhs_height(r) == best]
        for s in rng.choice(choices):
            derive(s, depth + 1, limit, out)

    out = []
    seen = set()
    attempts = 0
    while len(out) < count and attempts < count * 50:
        attempts += 1
        toks = []
        try:
            derive("module", 0, rng.randint(6, 14), toks)
        except OverflowError:
            continue
        if not toks or len(toks) > 300:
            continue
        text = "".join(t + ("\n" if t in (";", "{", "}") else " ") for t in toks)
        if text in seen:
            continue
        seen.add(text)
        out.append(Input("derived from the grammar (%d tokens)" % len(toks), text))
    return out


def build_inputs(gram, args, stats):
    rng = random.Random(args.seed)
    examples = example_inputs(gram, stats)
    derived = grammar_inputs(gram, args.generate, rng)
    mutations = mutation_inputs(examples + derived, args.count, rng, gram.vocabulary)
    stats["inputs from examples"] = len(examples)
    stats["inputs derived from the grammar"] = len(derived)
    stats["mutated inputs"] = len(mutations)
    return examples + derived + mutations


# ---------------------------------------------------------------------------
# The compiler side

def lexical_slugs():
    """Error slugs that docs/diagnostics.md assigns to chapter 2."""
    text = open(DIAGNOSTICS).read()
    start = text.index("## Compile-time errors")
    end = text.index("\n## ", start + 1)
    return {slug for slug, sect in
            re.findall(r"^\|\s*`([a-z0-9-]+)`\s*\|\s*([0-9A-Z.]+)", text[start:end], re.M)
            if sect.startswith("2.")}


class Result:
    def __init__(self, failure=None, status=None, diags=(), kind=None):
        self.failure = failure          # crash, hang or malformed output
        self.kind = kind or failure     # the failure without its details
        self.status = status
        self.diags = list(diags)

    def describe(self):
        if self.failure:
            return self.failure
        if not self.diags:
            return "exit %d, no diagnostics" % self.status
        return "exit %d; %s" % (self.status, ", ".join(
            "%s[%s] line %s" % (d.get("severity"), d.get("slug"), d.get("line"))
            for d in self.diags))


def run_compiler(compiler, text, workdir):
    fd, path = tempfile.mkstemp(suffix=".bhop", dir=workdir)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(text.encode("utf-8"))
        try:
            p = subprocess.run([compiler, "check", path, "--stop-after=parse",
                                "--diagnostics=json"],
                               stdin=subprocess.DEVNULL, capture_output=True,
                               timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            return Result("timed out after %g s" % TIMEOUT, kind="hang")
    finally:
        os.unlink(path)
    if p.returncode < 0:
        return Result("killed by signal %d" % -p.returncode, kind="crash")
    if p.returncode not in (0, 1):
        return Result("exit status %d" % p.returncode, kind="bad exit status")
    diags = []
    for line in p.stderr.decode("utf-8", "replace").splitlines():
        try:
            d = json.loads(line)
        except ValueError:
            d = None
        if not isinstance(d, dict) or not {"severity", "slug", "line"} <= set(d):
            return Result("standard error is not JSON diagnostics: %r" % line[:80],
                          kind="malformed diagnostics")
        diags.append(d)
    errors = any(d["severity"] == "error" for d in diags)
    if errors != (p.returncode == 1):
        return Result("exit status %d with%s error diagnostics"
                      % (p.returncode, "" if errors else " no"), p.returncode, diags,
                      kind="exit status contradicts diagnostics")
    return Result(None, p.returncode, diags)


def judge(verdict, result, lexical):
    """Returns the kind of disagreement, or None when the two agree."""
    if result.failure:
        return "compiler failure (%s)" % result.kind
    syntax = [d for d in result.diags if d["severity"] == "error"
              and (d["slug"] in SYNTAX_SLUGS or d["slug"] in lexical)]
    if verdict is None:
        return "rejects a grammatical input" if syntax else None
    if not syntax:
        return "accepts an ungrammatical input"
    lines, _ = verdict
    if not any(d["line"] in lines for d in syntax):
        return "syntax error on the wrong line"
    return None


# ---------------------------------------------------------------------------
# Running in parallel. Workers are forked, so they share the tables built
# before the pool starts.

GRAM = None
OPTIONS = {}


def classify_job(job):
    index, text = job
    return index, GRAM.classify(text)


def compare_job(job):
    index, text = job
    verdict = GRAM.classify(text)
    result = run_compiler(OPTIONS["compiler"], text, OPTIONS["workdir"])
    return index, verdict, result, judge(verdict, result, OPTIONS["lexical"])


def pool_map(fn, jobs, n):
    if n <= 1:
        return [fn(j) for j in jobs]
    with multiprocessing.get_context("fork").Pool(n) as pool:
        return list(pool.imap_unordered(fn, jobs, chunksize=16))


# ---------------------------------------------------------------------------
# Reduction

def reduce(text, still_fails, budget=400):
    """Delta debugging (ddmin) over lines, then over tokens.

    `still_fails(text)` says whether a candidate shows the same disagreement.
    Removed tokens are replaced by a space so that neighbours stay apart.
    """
    calls = [0]

    def test(candidate):
        if calls[0] >= budget:
            return False
        calls[0] += 1
        return still_fails(candidate)

    def ddmin(parts, join):
        n = 2
        while len(parts) >= 2:
            size = max(1, len(parts) // n)
            chunks = [(i, min(i + size, len(parts))) for i in range(0, len(parts), size)]
            for a, b in chunks:
                rest = parts[:a] + parts[b:]
                if rest and test(join(rest)):
                    parts = rest
                    n = max(n - 1, 2)
                    break
            else:
                if size == 1:
                    break
                n = min(n * 2, len(parts))
        # ddmin stops when no single part can go, but syntax often needs two
        # or three neighbours removed together (`as x`, `: T`).
        progress = True
        while progress:
            progress = False
            for width in (2, 3):
                for a in range(len(parts) - width + 1):
                    rest = parts[:a] + parts[a + width:]
                    if rest and test(join(rest)):
                        parts = rest
                        progress = True
                        break
                if progress:
                    break
        return parts

    lines = ddmin(text.splitlines(keepends=True), "".join)
    text = "".join(lines)
    try:
        toks = tokens(text)
    except SyntaxError:
        return text

    def from_tokens(kept):
        # Each kept token keeps the whitespace that preceded it; a token
        # whose neighbour was removed gets a space so that it cannot merge.
        out = []
        prev = -1
        for k in kept:
            t, s, _ = toks[k]
            gap = text[toks[k - 1][2]:s] if k else text[:s]
            out.append((gap or ("" if prev in (k - 1, -1) else " ")) + t)
            prev = k
        return "".join(out) + "\n"

    kept = ddmin(list(range(len(toks))), from_tokens)
    if len(kept) < len(toks):
        text = from_tokens(kept)
    return text


# ---------------------------------------------------------------------------

def self_check(gram, inputs, stats, args):
    verdicts = dict(pool_map(classify_job, list(enumerate(i.text for i in inputs)),
                             args.jobs))
    by_source = Counter()
    for k, inp in enumerate(inputs):
        source = ("mutation" if ", mutated:" in inp.origin else
                  "derived" if inp.origin.startswith("derived") else "example")
        by_source[source, verdicts[k] is None] += 1
        if args.verbose:
            v = verdicts[k]
            print("%-6s %s%s" % ("accept" if v is None else "reject", inp.origin,
                                 "" if v is None else " (line %s: %s)"
                                 % (min(v[0]), v[1])))
    # The strict reading may only reject more than check.py, never less.
    looser = sum(1 for k, inp in enumerate(inputs)
                 if verdicts[k] is None and not gram.loose_parses(inp.text))
    for key, value in stats.items():
        print("%s: %d" % (key, value))
    for source in ("example", "derived", "mutation"):
        print("%s inputs: %d accepted, %d rejected"
              % (source, by_source[source, True], by_source[source, False]))
    accepted = sum(v for (s, ok), v in by_source.items() if ok)
    print("total: %d inputs, %d accepted, %d rejected"
          % (len(inputs), accepted, len(inputs) - accepted))
    bad = by_source["derived", False] + by_source["example", False] + looser
    if looser:
        print("error: %d inputs accepted by the strict reading but not by check.py" % looser)
    if by_source["derived", False] or by_source["example", False]:
        print("error: some example or derived inputs are not grammatical")
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--compiler", default=DEFAULT_COMPILER)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--count", type=int, default=6000, help="number of mutated inputs")
    ap.add_argument("--generate", type=int, default=300,
                    help="number of inputs derived from the grammar")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    ap.add_argument("--max-reports", type=int, default=10,
                    help="disagreements to reduce and print in full")
    ap.add_argument("--self-check", action="store_true",
                    help="only generate and classify the inputs")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    global GRAM
    GRAM = Grammar()
    stats = Counter()
    inputs = build_inputs(GRAM, args, stats)
    if args.self_check:
        return self_check(GRAM, inputs, stats, args)

    compiler = shutil.which(args.compiler) or args.compiler
    if not (os.path.isfile(compiler) and os.access(compiler, os.X_OK)):
        print("syntax_diff: no compiler at %s" % args.compiler, file=sys.stderr)
        return 2
    lexical = lexical_slugs()
    workdir = tempfile.mkdtemp(prefix="syntax_diff.")
    OPTIONS.update(compiler=compiler, workdir=workdir, lexical=lexical)
    try:
        results = pool_map(compare_job, list(enumerate(i.text for i in inputs)), args.jobs)
        results.sort(key=lambda r: r[0])
        failures = [r for r in results if r[3]]
        if args.verbose:
            for index, verdict, result, kind in results:
                print("%-6s %-40s %s: %s" % (
                    "accept" if verdict is None else "reject", kind or "agree",
                    inputs[index].origin, result.describe()))

        reported = set()
        for n, (index, verdict, result, kind) in enumerate(failures):
            inp = inputs[index]
            if n >= args.max_reports:
                print("%s: %s" % (kind, inp.origin))
                continue

            def still_fails(text, kind=kind):
                v = GRAM.classify(text)
                return judge(v, run_compiler(compiler, text, workdir), lexical) == kind

            small = reduce(inp.text, still_fails)
            if small in reported:
                print("%s: %s (reduces to an input shown above)" % (kind, inp.origin))
                continue
            reported.add(small)
            v = GRAM.classify(small)
            r = run_compiler(compiler, small, workdir)
            print("=" * 72)
            print("%s: %s" % (kind, inp.origin))
            print("  grammar: %s" % ("accepts" if v is None else "rejects at line %s: %s"
                                     % ("/".join(map(str, sorted(v[0]))), v[1])))
            print("  bhopc:   %s" % r.describe())
            print("  reduced input:")
            for line in small.splitlines():
                print("    | " + line)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    accepted = sum(1 for r in results if r[1] is None)
    print("\nsyntax oracle: %d inputs (%d grammatical, %d not), %d disagreements"
          % (len(results), accepted, len(results) - accepted, len(failures)))
    for kind, n in sorted(Counter(r[3] for r in failures).items()):
        print("  %s: %d" % (kind, n))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
