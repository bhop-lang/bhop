#!/usr/bin/env python3
"""Rewrite `match` and `select` arms to the one written form of spec 6.6.

Usage: python3 tools/migrate/match_arms.py [--check] [--last-comma] [-] <file-or-dir>...

Before the change, a `match` statement and a `select` had arms
`patterns => statement` with no commas. Now every arm is
`patterns => body,` where the body is an expression, a jump or a block:

    A => f();              ->  A => f(),
    A => { ... }           ->  A => { ... },
    A => return x;         ->  A => return x,
    A => x = 1;            ->  A => { x = 1; },
    A => if (c) { ... }    ->  A => { if (c) { ... } },

Any statement that is neither an expression statement, a jump nor a block
is put in braces. Nothing moves to another line. The arms of a `match`
expression were already in this form and are left alone; `--last-comma`
adds the comma after their last arm where it is missing.

The tool reads tokens and tracks brackets; it does not check the program.
It tells a block of statements from the braces of a literal by the token
before it. A file it cannot follow (unbalanced brackets, a syntax error)
is left unchanged and named on stderr. Running it twice changes nothing.

`--check` prints the files that would change and writes nothing. `-` reads
one source text from stdin and writes the result to stdout.
"""

import os
import re
import sys

TOKEN = re.compile(r"""
    (?P<ws>\s+)
  | (?P<line>//[^\n]*)
  | (?P<blk>/\*.*?\*/)
  | (?P<raw>r(?P<h>\#*)".*?"(?P=h))
  | (?P<str>[cb]?"(?:\\.|[^"\\])*")
  | (?P<chr>b?'(?:\\.[^']*|[^'\\])')
  | (?P<num>\d\w*(?:\.\d\w*)?)
  | (?P<id>[A-Za-z_]\w*)
  | (?P<op><<=|>>=|\+%=|-%=|\*%=|\.\.=|=>|==|!=|<=|>=|&&|\|\||\?\?|\?\.|\+=|-=|\*=|/=|%=
          |&=|\|=|\^=|<<|>>|\+%|-%|\*%|\.\.|.)
""", re.S | re.X)

ASSIGN = {"=", "+=", "-=", "*=", "/=", "%=", "+%=", "-%=", "*%=", "&=", "|=", "^=", "<<=", ">>="}
CLOSER = {"(": ")", "[": "]", "{": "}"}
JUMPS = {"return", "fail", "break", "continue"}
TYPE_WORDS = {"shared", "dyn", "mut", "fn", "const", "pure", "hermetic", "extern", "void", "never"}
EOF = "<eof>"


class Lost(Exception):
    pass


def tokenize(src):
    toks = []
    pos = 0
    while pos < len(src):
        m = TOKEN.match(src, pos)
        if not m:
            raise Lost("cannot read a token at offset %d" % pos)
        kind = m.lastgroup
        if kind == "h":
            kind = "raw"
        if kind not in ("ws", "line", "blk"):
            text = m.group()
            toks.append((text if kind in ("id", "op") else kind + "-literal", m.start(), m.end(), kind))
        pos = m.end()
    toks.append((EOF, len(src), len(src), "eof"))
    return toks


class Migrator:
    def __init__(self, src, last_comma=False):
        self.src = src
        self.toks = tokenize(src)
        self.edits = []         # (offset, delete length, text), in the order made
        self.last_comma = last_comma

    def t(self, i):
        if i >= len(self.toks):
            raise Lost("unexpected end of file")
        return self.toks[i][0]

    def is_id(self, i):
        return self.toks[i][3] == "id"

    def expect(self, i, text):
        if self.t(i) != text:
            raise Lost("expected `%s` at offset %d, found `%s`" % (text, self.toks[i][1], self.t(i)))
        return i + 1

    def insert_after(self, i, text):
        self.edits.append((self.toks[i][2], 0, text))

    def insert_before(self, i, text):
        self.edits.append((self.toks[i][1], 0, text))

    def replace(self, i, text):
        self.edits.append((self.toks[i][1], self.toks[i][2] - self.toks[i][1], text))

    # ---- Declarations -------------------------------------------------

    def decls(self, i, closer):
        """Items of a module, or of the braces of a struct, enum or
        interface, up to `closer`."""
        while True:
            t = self.t(i)
            if t == closer:
                return i
            if t == EOF or t in (")", "]", "}"):
                raise Lost("unbalanced `%s` at offset %d" % (t, self.toks[i][1]))
            if t == "fn" and self.t(i + 1) != "(":
                j = i + 1
                while self.t(j) != "(":
                    if self.t(j) == "[":
                        j = self.group(j)
                    elif self.t(j) in (EOF, "{", "}", ";"):
                        raise Lost("a function without parameters at offset %d" % self.toks[i][1])
                    else:
                        j += 1
                j = self.group(j)
                while self.t(j) not in ("{", ";"):
                    if self.t(j) in ("(", "["):
                        j = self.group(j)
                    elif self.t(j) in (EOF, "}", ")", "]"):
                        raise Lost("a function without a body at offset %d" % self.toks[i][1])
                    else:
                        j += 1
                i = self.block(j) if self.t(j) == "{" else j + 1
            elif t == "=":
                i = self.expr(i + 1, (";",))[0]
            elif t == "{":
                i = self.decls(i + 1, "}") + 1
            elif t in ("(", "["):
                i = self.group(i)
            else:
                i += 1

    # ---- Expressions --------------------------------------------------

    def group(self, i):
        """A bracketed run of expressions; returns the index after its
        closer."""
        if self.t(i) not in CLOSER:
            raise Lost("expected a bracket at offset %d, found `%s`" % (self.toks[i][1], self.t(i)))
        closer = CLOSER[self.t(i)]
        j = i + 1
        while True:
            j = self.expr(j, ())[0]
            if self.t(j) == closer:
                return j + 1
            raise Lost("unbalanced `%s` at offset %d" % (self.t(i), self.toks[i][1]))

    def expr(self, i, stops):
        """Scans to the first token of `stops`, or closing bracket, that
        is not inside brackets. Returns its index and whether an
        assignment operator was passed."""
        assign = False
        while True:
            t = self.t(i)
            if t in stops or t in (")", "]", "}"):
                return i, assign
            if t == EOF:
                raise Lost("unexpected end of file")
            if t in ("(", "[", "{"):
                i = self.group(i)
            elif t == "match" and self.t(i + 1) == "(":
                j = self.group(i + 1)
                i = self.arms(j, False, False) if self.t(j) == "{" else j
            elif t == "unsafe" and self.t(i + 1) == "{":
                i = self.block(i + 1)
            elif t == "do" and self.t(i + 1) == "(":
                j = self.group(i + 1)
                i = self.block(j) if self.t(j) == "{" else j
            elif t == "catch":
                j = i + 1
                if self.t(j) == "(":
                    j = self.group(j)
                i = self.block(j) if self.t(j) == "{" else j
            elif t == "fn" and self.t(i + 1) == "(":
                j = self.group(i + 1)
                k = j
                while True:
                    if self.t(k) in ("(", "["):
                        k = self.group(k)
                    elif self.t(k) in (".", "?", "!", "*") or (self.is_id(k) and (
                            self.t(k) in TYPE_WORDS or not self.reserved_start(k))):
                        k += 1
                    else:
                        break
                if self.t(k) == "{":
                    i = self.block(k)
                elif self.t(j) == "=>":
                    i = j + 1
                else:
                    i = j
            else:
                if t in ASSIGN:
                    assign = True
                i += 1

    def reserved_start(self, k):
        return self.t(k) in ("if", "else", "match", "catch", "try", "return", "fail", "break",
                             "continue", "as", "in", "do", "unsafe", "move")

    # ---- Statements ---------------------------------------------------

    def block(self, i):
        """A block of statements, which may end in an expression; returns
        the index after its `}`."""
        i = self.expect(i, "{")
        while self.t(i) != "}":
            j = self.stmt(i, False)[0]
            if j == i:
                raise Lost("cannot read a statement at offset %d" % self.toks[i][1])
            i = j
        return i + 1

    def if_stmt(self, i):
        """After `if`. Returns the index after the statement, or None when
        this is an `if` expression."""
        if self.t(i) == "let":
            j = self.group(i + 1)
        else:
            j = self.group(i)
            if self.t(j) != "{":
                return None
        j = self.block(j)
        if self.t(j) == "else":
            if self.t(j + 1) == "if":
                k = self.if_stmt(j + 2)
                if k is None:
                    raise Lost("`else if` without a block at offset %d" % self.toks[j][1])
                return k
            return self.block(j + 1)
        return j

    def stmt(self, i, arm):
        """One statement. Returns (index after it, kind, index of its
        terminator), the kind one of "block", "expr", "jump", "other".
        An expression or jump ends at `;`, which is passed, or before a
        `}`, or, as the body of an arm, before a `,`."""
        t = self.t(i)
        stops = (";", ",") if arm else (";",)
        if t == "{":
            return self.block(i), "block", None
        if t in ("let", "var", "const", "assert"):
            j = self.expr(i + 1, (";",))[0]
            return self.expect(j, ";"), "other", None
        if t in JUMPS:
            j = self.expr(i + 1, stops)[0]
            return (j + 1 if self.t(j) == ";" else j), "jump", j
        if t == "defer":
            return self.stmt(i + 1, False)[0], "other", None
        if t == "errdefer":
            j = i + 1
            if self.t(j) == "(":
                j = self.group(j)
            return self.stmt(j, False)[0], "other", None
        if t == "if":
            j = self.if_stmt(i + 1)
            if j is not None:
                return j, "other", None
        if t == "while":
            return self.block(self.group(i + 1)), "other", None
        if t in ("for", "parallel"):
            j = i + 2 if t == "parallel" else i + 1
            j = self.group(j)
            if self.t(j) == "on":
                j = self.group(j + 1)
            return self.block(j), "other", None
        if self.is_id(i) and self.t(i + 1) == ":" and self.t(i + 2) in ("while", "for", "parallel"):
            return self.stmt(i + 2, False)[0], "other", None
        if t == "match" and self.t(i + 1) == "(":
            j = self.group(i + 1)
            return self.arms(j, True, False), "other", None
        if t == "select" and self.t(i + 1) == "{":
            return self.arms(i + 1, True, True), "other", None
        if t == "scope" and self.t(i + 1) in ("(", "{"):
            j = self.group(i + 1) if self.t(i + 1) == "(" else i + 1
            return self.block(j), "other", None
        if t == "unsafe" and self.t(i + 1) == "{":
            return self.block(i + 1), "other", None
        j, assign = self.expr(i, stops)
        if assign:
            return self.expect(j, ";"), "other", None
        return (j + 1 if self.t(j) == ";" else j), "expr", j

    def arms(self, i, statement, select):
        """The braces of a `match` or `select`; returns the index after
        them."""
        i = self.expect(i, "{")
        while self.t(i) != "}":
            h = self.expr(i, ("=>",))[0]
            b = self.expect(h, "=>")
            if not statement:
                if self.t(b) == "{":
                    i = self.block(b)
                    if self.t(i) == ",":
                        i += 1
                    continue
                e = self.expr(b, (",",))[0]
                if e == b:
                    raise Lost("an arm without a body at offset %d" % self.toks[b][1])
                if self.t(e) == ",":
                    i = e + 1
                else:
                    if self.last_comma and self.t(e) == "}":
                        self.insert_after(e - 1, ",")
                    i = e
                continue
            e, kind, term = self.stmt(b, True)
            if e == b:
                raise Lost("an arm without a body at offset %d" % self.toks[b][1])
            if kind == "block":
                if self.t(e) == ",":
                    e += 1
                else:
                    self.insert_after(e - 1, ",")
            elif kind in ("expr", "jump"):
                if self.t(term) == ";":
                    self.replace(term, ",")
                elif self.t(term) == ",":
                    e = term + 1
                elif self.t(term) == "}":
                    self.insert_after(term - 1, ",")
                else:
                    raise Lost("an arm that does not end at offset %d" % self.toks[term][1])
            else:
                self.insert_before(b, "{ ")
                self.insert_after(e - 1, " },")
            i = e
        return i + 1

    def run(self):
        end = self.decls(0, EOF)
        assert self.t(end) == EOF
        out = self.src
        order = sorted(range(len(self.edits)), key=lambda n: (self.edits[n][0], n))
        for n in reversed(order):
            at, cut, text = self.edits[n]
            out = out[:at] + text + out[at + cut:]
        return out


def migrate(src, last_comma=False):
    return Migrator(src, last_comma).run()


def files(args):
    for a in args:
        if os.path.isdir(a):
            for root, _, names in os.walk(a):
                for n in sorted(names):
                    if n.endswith(".bhop"):
                        yield os.path.join(root, n)
        else:
            yield a


def main(argv):
    check = "--check" in argv
    last_comma = "--last-comma" in argv
    args = [a for a in argv if not a.startswith("--")]
    if args == ["-"]:
        sys.stdout.write(migrate(sys.stdin.read(), last_comma))
        return 0
    if not args:
        sys.stderr.write(__doc__)
        return 2
    lost = changed = 0
    for path in files(args):
        with open(path, encoding="utf-8", errors="surrogateescape", newline="") as f:
            src = f.read()
        try:
            out = migrate(src, last_comma)
        except (Lost, RecursionError) as e:
            sys.stderr.write("%s: not migrated: %s\n" % (path, e))
            lost += 1
            continue
        if out != src:
            changed += 1
            print(path)
            if not check:
                with open(path, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
                    f.write(out)
    sys.stderr.write("%d file(s) %s, %d not migrated\n" % (changed, "would change" if check else "changed", lost))
    return 1 if lost else 0


if __name__ == "__main__":
    sys.setrecursionlimit(20000)
    sys.exit(main(sys.argv[1:]))
