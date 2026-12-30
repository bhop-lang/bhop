#!/usr/bin/env python3
"""Check the BunnyHopper grammar in spec/A-grammar.md.

1. Extracts the ```ebnf blocks from the appendix and converts them to plain
   productions (expanding ?, *, + and groups, and the \\ exclusion operator).
2. Builds the LALR(1) parse table and reports every conflict, with the
   items involved and a token sequence that reaches the conflicting state.
3. Reads every contextual keyword as IDENT, so a conflict-free table proves
   that contextual keywords never make the grammar ambiguous.
4. Checks that every keyword the grammar uses is reserved or contextual.
5. Parses every ```c code example in chapters 1-14, in docs/ and in
   CHEATSHEET.md with the table.
6. Checks that no code, including inline code in the text, uses a reserved
   word as a member or module name (`x.select`, `parallel.reduce`) or calls
   it (`select(a)`) where the grammar does not allow a parenthesis after it.

Exits with status 1 if any check fails. Uses only the Python standard library.
"""

import glob
import os
import re
import sys
from collections import deque
from pathlib import Path

ROOT = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", ".."))
SPEC = os.path.join(ROOT, "spec")
GRAMMAR = os.path.join(SPEC, "A-grammar.md")
LEXICAL = os.path.join(SPEC, "02-lexical.md")
DOCS = os.path.join(ROOT, "docs")

TOKEN_CLASSES = {"IDENT", "INT", "FLOAT", "CHAR", "STRING", "CSTRING", "BSTRING"}
END = "$end"


# ---------------------------------------------------------------------------
# EBNF reading

def code_blocks(path, lang):
    text = Path(path).read_text(encoding="utf-8")
    return re.findall(r"^```" + lang + r"\n(.*?)^```", text, re.S | re.M)


EBNF_TOKEN = re.compile(
    r'\s*(?:\(\*.*?\*\)|("(?:[^"\\]|\\.)*")|([A-Za-z_][A-Za-z0-9_]*)|(\S))', re.S)


def tokenize_ebnf(text):
    out = []
    for m in EBNF_TOKEN.finditer(text):
        lit, name, ch = m.groups()
        if lit is not None:
            out.append(("lit", lit[1:-1]))
        elif name is not None:
            out.append(("name", name))
        elif ch is not None:
            out.append(("op", ch))
    return out


class EbnfParser:
    """Parses `rule = alt ;` definitions into nested tuples.

    Literal tokens listed in `as_ident` (the contextual keywords) are read as
    IDENT: the parser treats them as identifiers and the compiler checks their
    spelling. A conflict-free result proves that they never cause ambiguity.
    """

    def __init__(self, tokens, as_ident=()):
        self.toks = tokens
        self.i = 0
        self.as_ident = set(as_ident)
        self.literals = set()

    def peek(self):
        return self.toks[self.i] if self.i < len(self.toks) else (None, None)

    def take(self, kind=None, value=None):
        tok = self.peek()
        if (kind and tok[0] != kind) or (value and tok[1] != value):
            raise SyntaxError("grammar: expected %s %s, got %r near token %d"
                              % (kind, value, tok, self.i))
        self.i += 1
        return tok

    def rules(self):
        rules = {}
        order = []
        while self.peek()[0] is not None:
            name = self.take("name")[1]
            self.take("op", "=")
            alt = self.alternation()
            self.take("op", ";")
            if name in rules:
                raise SyntaxError("grammar: rule %s defined twice" % name)
            rules[name] = alt
            order.append(name)
        return rules, order

    def alternation(self):
        seqs = [self.sequence()]
        while self.peek() == ("op", "|"):
            self.take()
            seqs.append(self.sequence())
        return ("alt", seqs)

    def sequence(self):
        items = []
        while True:
            tok = self.peek()
            if tok[0] is None or tok in (("op", "|"), ("op", ";"), ("op", ")")):
                break
            items.append(self.item())
        if not items:
            raise SyntaxError("grammar: empty sequence near token %d" % self.i)
        return items

    def item(self):
        atom = self.atom()
        if self.peek() == ("op", "\\"):
            self.take()
            if atom[0] != "nt":
                raise SyntaxError("grammar: \\ applies only to a rule name")
            atom = ("excl", atom[1], self.exclusion_set())
        op = ""
        if self.peek()[0] == "op" and self.peek()[1] in "?*+":
            op = self.take()[1]
        return (atom, op)

    def atom(self):
        kind, value = self.take()
        if kind == "lit":
            self.literals.add(value)
            if value in self.as_ident:
                return ("t", "IDENT")
            return ("t", '"%s"' % value)
        if kind == "name":
            return ("t", value) if value in TOKEN_CLASSES else ("nt", value)
        if (kind, value) == ("op", "("):
            alt = self.alternation()
            self.take("op", ")")
            return ("group", alt)
        raise SyntaxError("grammar: unexpected %r" % (value,))

    def exclusion_set(self):
        def one():
            kind, value = self.take()
            if kind == "lit":
                return '"%s"' % value
            if kind == "name" and value in TOKEN_CLASSES:
                return value
            raise SyntaxError("grammar: bad exclusion %r" % (value,))
        if self.peek() == ("op", "("):
            self.take()
            out = {one()}
            while self.peek() == ("op", "|"):
                self.take()
                out.add(one())
            self.take("op", ")")
            return frozenset(out)
        return frozenset({one()})


# ---------------------------------------------------------------------------
# Conversion to plain productions

class Grammar:
    def __init__(self, rules, order):
        self.ebnf = rules
        self.order = order
        self.prods = []            # list of (lhs, rhs tuple)
        self.by_lhs = {}
        self.helpers = {}
        self.variants = {}         # variant name -> (base, exclusions)
        self.terminals = set()
        for name in order:
            for rhs in self.expand_alt(rules[name]):
                self.add(name, rhs)
        self.resolve_variants()
        self.check_defined()

    def add(self, lhs, rhs):
        if (lhs, rhs) not in self.prods:
            self.prods.append((lhs, rhs))
            self.by_lhs.setdefault(lhs, []).append(rhs)

    def expand_alt(self, alt):
        out = []
        for seq in alt[1]:
            out.extend(self.expand_seq(seq))
        return out

    def expand_seq(self, items):
        results = [()]
        for atom, op in items:
            base = self.expand_atom(atom)
            if op == "":
                choices = base
            elif op == "?":
                choices = [()] + base
            elif op == "+":
                choices = [(self.plus(atom, base),)]
            else:  # "*" is written as an optional "+" so that no empty
                # production is needed, which avoids spurious conflicts.
                choices = [(), (self.plus(atom, base),)]
            results = [r + c for r in results for c in choices]
        return results

    def expand_atom(self, atom):
        kind = atom[0]
        if kind == "t":
            self.terminals.add(atom[1])
            return [(atom[1],)]
        if kind == "nt":
            return [(atom[1],)]
        if kind == "excl":
            name = self.variant_name(atom[1], atom[2])
            return [(name,)]
        return self.expand_alt(atom[1])

    def plus(self, atom, base):
        key = repr(atom)
        if key in self.helpers:
            return self.helpers[key]
        if atom[0] == "nt":
            name = atom[1] + "+"
        elif atom[0] == "t":
            name = "'%s'+" % atom[1]
        else:
            name = "list%d+" % len(self.helpers)
        self.helpers[key] = name
        for rhs in base:                       # left recursion: H = x | H x
            self.add(name, rhs)
            self.add(name, (name,) + rhs)
        return name

    def variant_name(self, base, excl):
        if base in self.variants:              # nested exclusions combine
            b, e = self.variants[base]
            base, excl = b, e | excl
        name = "%s\\{%s}" % (base, ",".join(sorted(excl)))
        self.variants.setdefault(name, (base, frozenset(excl)))
        return name

    def resolve_variants(self):
        done = set()
        empty = set()
        while True:
            pending = [v for v in self.variants if v not in done]
            if not pending:
                break
            nullable = self.nullable()
            for v in pending:
                done.add(v)
                base, excl = self.variants[v]
                if base not in self.by_lhs:
                    raise SyntaxError("grammar: undefined rule %s" % base)
                count = 0
                for rhs in list(self.by_lhs[base]):
                    first = rhs[0]
                    if first in self.by_lhs or first in self.variants:
                        if first in nullable:
                            raise SyntaxError("grammar: %s begins with nullable %s"
                                              % (base, first))
                        self.add(v, (self.variant_name(first, excl),) + rhs[1:])
                        count += 1
                    elif first not in excl:
                        self.add(v, rhs)
                        count += 1
                if count == 0:
                    empty.add(v)
        # A form that begins with an emptied variant is dropped from its rule;
        # a rule left with no forms is an error.
        while empty:
            touched = {l for l, r in self.prods if set(r) & empty}
            self.prods = [(l, r) for l, r in self.prods if not set(r) & empty]
            self.by_lhs = {}
            for l, r in self.prods:
                self.by_lhs.setdefault(l, []).append(r)
            empty = touched - set(self.by_lhs)
            for l in empty:
                if l not in self.variants:
                    raise SyntaxError("grammar: %s excludes every form" % l)

    def nullable(self):
        null = set()
        changed = True
        while changed:
            changed = False
            for lhs, rhs in self.prods:
                if lhs not in null and all(s in null for s in rhs):
                    null.add(lhs)
                    changed = True
        return null

    def check_defined(self):
        for lhs, rhs in self.prods:
            for s in rhs:
                if s not in self.by_lhs and s not in self.terminals:
                    raise SyntaxError("grammar: %s uses undefined rule %s" % (lhs, s))


# ---------------------------------------------------------------------------
# LALR(1) construction, by merging LR(1) states with equal cores

class Table:
    def __init__(self, g, start):
        self.g = g
        self.prods = [("$start", (start,))] + g.prods
        self.by_lhs = {}
        for i, (lhs, _) in enumerate(self.prods):
            self.by_lhs.setdefault(lhs, []).append(i)
        self.nts = set(self.by_lhs)
        self.compute_first()
        self.build()

    def compute_first(self):
        self.null = set()
        self.first = {nt: set() for nt in self.nts}
        changed = True
        while changed:
            changed = False
            for lhs, rhs in self.prods:
                f = self.first[lhs]
                before = len(f)
                all_null = True
                for s in rhs:
                    if s in self.nts:
                        f |= self.first[s]
                        if s not in self.null:
                            all_null = False
                            break
                    else:
                        f.add(s)
                        all_null = False
                        break
                if all_null and lhs not in self.null:
                    self.null.add(lhs)
                    changed = True
                if len(f) != before:
                    changed = True
        self.seq_cache = {}

    def first_seq(self, seq):
        hit = self.seq_cache.get(seq)
        if hit is not None:
            return hit
        out = set()
        nullable = True
        for s in seq:
            if s in self.nts:
                out |= self.first[s]
                if s not in self.null:
                    nullable = False
                    break
            else:
                out.add(s)
                nullable = False
                break
        result = (frozenset(out), nullable)
        self.seq_cache[seq] = result
        return result

    def closure(self, kernel):
        items = {k: set(v) for k, v in kernel.items()}
        work = deque(items)
        while work:
            p, d = work.popleft()
            rhs = self.prods[p][1]
            if d >= len(rhs) or rhs[d] not in self.nts:
                continue
            first, nullable = self.first_seq(rhs[d + 1:])
            la = set(first)
            if nullable:
                la |= items[(p, d)]
            for q in self.by_lhs[rhs[d]]:
                key = (q, 0)
                cur = items.setdefault(key, set())
                if not la <= cur:
                    cur |= la
                    work.append(key)
        return items

    def build(self):
        self.kernels = []          # state -> {item: lookaheads}
        self.index = {}            # core -> state
        self.trans = []            # state -> {symbol: state}
        self.states = []           # state -> closure
        start = {(0, 0): {END}}
        self.add_state(start)
        work = deque([0])
        queued = {0}
        while work:
            s = work.popleft()
            queued.discard(s)
            items = self.closure(self.kernels[s])
            self.states[s] = items
            moves = {}
            for (p, d), la in items.items():
                rhs = self.prods[p][1]
                if d < len(rhs):
                    moves.setdefault(rhs[d], {})[(p, d + 1)] = la
            for sym, kernel in moves.items():
                t, changed = self.add_state(kernel)
                self.trans[s][sym] = t
                if changed and t not in queued:
                    work.append(t)
                    queued.add(t)

    def add_state(self, kernel):
        core = frozenset(kernel)
        if core in self.index:
            t = self.index[core]
            changed = False
            for item, la in kernel.items():
                cur = self.kernels[t][item]
                if not la <= cur:
                    cur |= la
                    changed = True
            return t, changed
        t = len(self.kernels)
        self.index[core] = t
        self.kernels.append({k: set(v) for k, v in kernel.items()})
        self.trans.append({})
        self.states.append(None)
        return t, True

    def actions(self):
        """Returns (action table, list of conflicts)."""
        table = []
        conflicts = []
        for s, items in enumerate(self.states):
            act = {}
            for sym, t in self.trans[s].items():
                if sym not in self.nts:
                    act[sym] = ("s", t)
            for (p, d), la in items.items():
                if d != len(self.prods[p][1]):
                    continue
                for a in la:
                    new = ("acc",) if p == 0 else ("r", p)
                    old = act.get(a)
                    if old is None:
                        act[a] = new
                    elif old != new:
                        conflicts.append((s, a, old, new))
            table.append(act)
        return table, conflicts

    def item_str(self, p, d):
        lhs, rhs = self.prods[p]
        syms = list(rhs)
        syms.insert(d, "•")
        return "%s = %s" % (lhs, " ".join(syms))

    def path_to(self, target):
        prev = {0: None}
        q = deque([0])
        while q:
            s = q.popleft()
            if s == target:
                break
            for sym, t in self.trans[s].items():
                if t not in prev:
                    prev[t] = (s, sym)
                    q.append(t)
        out = []
        s = target
        while prev.get(s):
            s, sym = prev[s]
            out.append(sym)
        return list(reversed(out))


# ---------------------------------------------------------------------------
# Keywords, from chapter 2

def keywords():
    text = Path(LEXICAL).read_text(encoding="utf-8")
    sect = text[text.index("## 2.5"):text.index("## 2.6")]
    blocks = re.findall(r"^```\n(.*?)^```", sect, re.S | re.M)
    reserved = set()
    for b in blocks:
        reserved |= set(b.split())
    contextual = set()
    for row in re.findall(r"^\| (.*?) \|", sect, re.M):
        contextual |= set(re.findall(r"`([A-Za-z_]+)`", row))
    return reserved, contextual


# ---------------------------------------------------------------------------
# Lexer and parser for the examples

PUNCT = sorted("""
+%= -%= *%= <<= >>= ..= .== .!= .<= .>= += -= *= /= %= &= |= ^= == != <= >= && || << >> +% -% *%
.< .> .. ?? ?. => + - * / % & | ^ ~ ! < > = . , ; : ? @ ( ) [ ] { }
""".split(), key=len, reverse=True)

# Chapter 2: whitespace is space, tab, LF and CR (2.1). Underscores go only
# between digits (2.7), and a number followed directly by a letter, digit or
# `_` is malformed, not a number and a name. In str and char literals `\xHH`
# is at most \x7F; b"..." and c"..." take any byte.
DEC = r"[0-9]+(?:_[0-9]+)*"
# A decimal integer other than 0 has no leading zero (spec 2.7).
INT_DEC = r"(?:0|[1-9][0-9]*(?:_[0-9]+)*)"
HEX = r"[0-9A-Fa-f]+(?:_[0-9A-Fa-f]+)*"
ESC = r"\\(?:[nrt0\\\"']|x[0-7][0-9A-Fa-f]|u\{[0-9A-Fa-f]+\})"
BESC = r"\\(?:[nrt0\\\"']|x[0-9A-Fa-f]{2}|u\{[0-9A-Fa-f]+\})"
END_NUM = r"(?![A-Za-z0-9_])"

LEX = re.compile(r"""
  (?P<ws>[ \t\r\n]+|//[^\n]*|/\*.*?\*/)
| (?P<raw>r(?P<h>\#*)"(?:.|\n)*?"(?P=h))
| (?P<cstring>c"(?:[^"\\\n]|""" + BESC + r""")*")
| (?P<bstring>b"(?:[^"\\\n]|""" + BESC + r""")*")
| (?P<string>"(?:[^"\\\n]|""" + ESC + r""")*")
| (?P<byte>b'(?:[\x00-\x26\x28-\x5b\x5d-\x7f]|""" + BESC + r""")')
| (?P<char>'(?:[^'\\\n]|""" + ESC + r""")')
| (?P<float>(?:0x""" + HEX + r"\." + HEX + r"p[+-]?[0-9]+"
          + "|" + DEC + r"\." + DEC + r"(?:[eE][+-]?[0-9]+)?"
          + "|" + DEC + r"[eE][+-]?[0-9]+)" + END_NUM + r""")
| (?P<int>(?:0x""" + HEX + "|0o[0-7]+(?:_[0-7]+)*|0b[01]+(?:_[01]+)*|" + INT_DEC + ")"
          + END_NUM + r""")
| (?P<ident>[A-Za-z_][A-Za-z0-9_]*)
| (?P<punct>""" + "|".join(re.escape(p) for p in PUNCT) + r""")
""", re.S | re.X)

CLASS = {"raw": "STRING", "cstring": "CSTRING", "bstring": "BSTRING",
         "string": "STRING", "char": "CHAR", "float": "FLOAT", "int": "INT",
         "byte": "INT"}


TUPLE_INDEX = re.compile(INT_DEC + END_NUM)


def lex(src):
    pos = 0
    prev = None
    while pos < len(src):
        m = LEX.match(src, pos)
        if prev in (("punct", "."), ("punct", "?.")) and m and m.lastgroup == "float":
            m = TUPLE_INDEX.match(src, pos)     # t.0.1 is t . 0 . 1
            yield "int", m.group(0), pos
            prev = ("int", m.group(0))
            pos = m.end()
            continue
        if not m:
            raise SyntaxError("cannot lex %r" % src[pos:pos + 20])
        kind = m.lastgroup if m.lastgroup != "h" else "raw"
        for name in ("ws", "raw", "cstring", "bstring", "byte", "string", "char",
                     "float", "int", "ident", "punct"):
            if m.group(name) is not None:
                kind = name
                break
        if kind != "ws":
            yield kind, m.group(0), pos
            prev = (kind, m.group(0))
        pos = m.end()


def parse(src, table, prods, reserved):
    stack = [0]
    toks = list(lex(src)) + [("end", "", len(src))]
    i = 0
    while True:
        kind, text, pos = toks[i]
        state = stack[-1]
        act = table[state]
        if kind == "end":
            sym = END
        elif kind == "ident":
            sym = '"%s"' % text if text in reserved else "IDENT"
        elif kind == "punct":
            sym = '"%s"' % text
        else:
            sym = CLASS[kind]
        a = act.get(sym)
        if a is None:
            line = src.count("\n", 0, pos) + 1
            raise SyntaxError("line %d: unexpected %r" % (line, text or "end of input"))
        if a[0] == "s":
            stack.append(a[1])
            i += 1
        elif a[0] == "r":
            lhs, rhs = prods[a[1]]
            if rhs:
                del stack[-len(rhs):]
            stack.append(goto[stack[-1]][lhs])
        else:
            return


def documents():
    return (sorted(glob.glob(os.path.join(SPEC, "[0-9][0-9]-*.md")))
            + sorted(glob.glob(os.path.join(DOCS, "*.md")))
            + [os.path.join(ROOT, "CHEATSHEET.md")])


def spec_examples():
    for path in documents():
        for block in code_blocks(path, "c"):
            yield os.path.relpath(path, ROOT), block


def all_code(path):
    """Yields every code block and every inline code span of a document."""
    text = Path(path).read_text(encoding="utf-8")
    for m in re.finditer(r"^```[a-z]*\n(.*?)^```", text, re.S | re.M):
        yield m.group(1)
    prose = re.sub(r"^```.*?^```", "", text, flags=re.S | re.M)
    for m in re.finditer(r"`([^`\n]+)`", prose):
        yield m.group(1)


def keyword_misuse(code, reserved, callable_kws):
    """Reserved words used as names: of members (`x.select`) or modules
    (`parallel.reduce`), or called like functions (`select(a)`)."""
    try:
        lexed = list(lex(code))
    except SyntaxError:
        return []
    toks = [t for k, t, _ in lexed]
    # `fail .Variant` is a keyword before an enum literal, not a member access.
    tight = [i + 1 < len(lexed) and lexed[i][2] + len(t) == lexed[i + 1][2]
             for i, t in enumerate(toks)]
    out = []
    for i, w in enumerate(toks):
        if w not in reserved:
            continue
        after_dot = i > 0 and toks[i - 1] == "." and (i < 2 or toks[i - 2] != "..")
        if w in ("self", "Self"):
            continue
        if after_dot:
            out.append("." + w)
        elif tight[i] and toks[i + 1] == ".":
            out.append(w + ".")
        elif i + 1 < len(toks) and toks[i + 1] == "(" and w not in callable_kws:
            out.append(w + "(")
    return out


def units(src):
    """Splits an example into top-level units: text ending in ; or } at depth 0."""
    out = []
    start = depth = 0
    for kind, text, pos in lex(src):
        if text in ("(", "[", "{"):
            depth += 1
        elif text in (")", "]", "}"):
            depth -= 1
        if depth == 0 and text in (";", "}"):
            out.append(src[start:pos + 1])
            start = pos + 1
    rest = src[start:]
    if rest.strip():
        out.append(rest)
    return out


def parses(src, table, prods, reserved):
    for wrapped in (src, "fn __example() {\n%s\n}" % src):
        try:
            parse(wrapped, table, prods, reserved)
            return None
        except SyntaxError as e:
            err = str(e)
    return err


def try_parse(block, table, prods, reserved):
    """Parses an example that may mix declarations and statements.

    The example is split into top-level units, and the longest run of units
    that parses, either as declarations or as the body of a function, is
    consumed repeatedly. Fails if some unit cannot start a parsable run.
    """
    for text in (block.replace("...", ""), block.replace("...", "_x")):
        try:
            us = units(text)
        except SyntaxError as e:
            err = str(e)
            continue
        i = 0
        err = None
        while i < len(us):
            best = None
            for k in range(len(us), i, -1):
                if parses("".join(us[i:k]), table, prods, reserved) is None:
                    best = k
                    break
            if best is None:
                err = parses(us[i], table, prods, reserved)
                break
            i = best
        if err is None:
            return None
    return err


# ---------------------------------------------------------------------------

def main():
    global goto
    failed = False
    reserved, contextual = keywords()
    src = "\n".join(code_blocks(GRAMMAR, "ebnf"))
    reader = EbnfParser(tokenize_ebnf(src), as_ident=contextual)
    rules, order = reader.rules()
    g = Grammar(rules, order)
    t = Table(g, "module")
    table, conflicts = t.actions()
    goto = [{s: d for s, d in t.trans[i].items() if s in t.nts}
            for i in range(len(t.states))]
    print("grammar: %d rules, %d productions, %d terminals, %d LALR(1) states"
          % (len(rules), len(g.prods), len(g.terminals), len(t.states)))

    seen = set()
    for s, a, old, new in conflicts:
        if (s, a) in seen:
            continue
        seen.add((s, a))
        failed = True
        kinds = "/".join(sorted({x[0] for x in (old, new)}))
        print("\nCONFLICT (%s) in state %d on %r" % (kinds, s, a))
        print("  reached by: %s" % " ".join(t.path_to(s)))
        for (p, d), la in sorted(t.states[s].items()):
            rhs = t.prods[p][1]
            if (d == len(rhs) and a in la) or (d < len(rhs) and rhs[d] == a):
                print("    " + t.item_str(p, d))

    words = {w for w in reader.literals if re.fullmatch(r"[A-Za-z_]+", w)}
    unknown = words - reserved - contextual
    if unknown:
        failed = True
        print("\nkeywords used by the grammar but not listed in 2.5: %s"
              % ", ".join(sorted(unknown)))
    unused = reserved - words
    if unused:
        print("note: reserved words not used by the grammar: %s"
              % ", ".join(sorted(unused)))

    # Keep spec/02-lexical.md, bootstrap/src/token.h, and pkg/compiler/syntax/token.bhop
    # reserved keyword sets strictly synchronized.
    token_h = Path(ROOT) / "bootstrap" / "src" / "token.h"
    if token_h.exists():
        th_src = token_h.read_text(encoding="utf-8")
        m_kw = re.search(r"#define\s+BHOPC_KEYWORDS\(X\)(.*?)(?:\n\n|\Z)", th_src, re.S)
        if m_kw:
            c_kws = set(re.findall(r'X\([A-Z0-9_]+,\s*"([^"]+)"\)', m_kw.group(1)))
            if c_kws != reserved:
                failed = True
                print("\nbootstrap/src/token.h reserved keywords diverge from spec/02-lexical.md:")
                if c_kws - reserved:
                    print("  extra in token.h: %s" % ", ".join(sorted(c_kws - reserved)))
                if reserved - c_kws:
                    print("  missing in token.h: %s" % ", ".join(sorted(reserved - c_kws)))

    token_bhop = Path(ROOT) / "pkg" / "compiler" / "syntax" / "token.bhop"
    if token_bhop.exists():
        tb_src = token_bhop.read_text(encoding="utf-8")
        bhop_kws = set(re.findall(r'if\s*\(\s*s\s*==\s*"([^"]+)"\s*\)\s*\{\s*return\s+\.Kw[A-Za-z0-9_]+;\s*\}', tb_src))
        if bhop_kws != reserved:
            failed = True
            print("\npkg/compiler/syntax/token.bhop reserved keywords diverge from spec/02-lexical.md:")
            if bhop_kws - reserved:
                print("  extra in token.bhop: %s" % ", ".join(sorted(bhop_kws - reserved)))
            if reserved - bhop_kws:
                print("  missing in token.bhop: %s" % ", ".join(sorted(reserved - bhop_kws)))

    total = bad = 0
    for name, block in spec_examples():
        total += 1
        err = try_parse(block, table, t.prods, reserved)
        if err:
            bad += 1
            failed = True
            first = block.strip().splitlines()[0]
            print("\nexample in %s does not parse: %s\n    %s" % (name, err, first))
    print("\nexamples: %d of %d parse" % (total - bad, total))

    callable_kws = {rhs[i][1:-1] for _, rhs in t.prods
                    for i in range(len(rhs) - 1) if rhs[i].startswith('"')
                    and '"("' in t.first_seq(tuple(rhs[i + 1:]))[0]}
    for path in documents():
        for code in all_code(path):
            for w in keyword_misuse(code, reserved, callable_kws):
                failed = True
                print("reserved word in %s: %s in `%s`"
                      % (os.path.relpath(path, ROOT), w, code.strip()[:60]))
    if conflicts:
        print("conflicts: %d" % len(seen))

    # The Lean frontend's grammar is generated from this appendix; it must
    # be regenerated when the grammar changes (compiler/DESIGN-PROOFS.md).
    gen = os.path.join(ROOT, "compiler", "tools", "gen_grammar.py")
    if os.path.exists(gen):
        import subprocess
        if subprocess.run([sys.executable, gen, "--check"]).returncode != 0:
            failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
