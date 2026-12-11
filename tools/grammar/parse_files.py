#!/usr/bin/env python3
"""Parse .bhop files with the grammar of spec/A-grammar.md.

Usage: python3 tools/grammar/parse_files.py <file-or-dir>...

Builds the LALR(1) table that check.py builds and parses each file as a
module. Prints `path OK` or `path: <error>`; exits 1 if any file fails.
This checks syntax only (Appendix A), not the rejections of A.7, so it
is useful while no compiler implements the current grammar.
"""

import os
import sys

sys.path.insert(0, os.path.dirname(__file__))
import check  # noqa: E402


def table():
    reserved, contextual = check.keywords()
    src = "\n".join(check.code_blocks(check.GRAMMAR, "ebnf"))
    reader = check.EbnfParser(check.tokenize_ebnf(src), as_ident=contextual)
    rules, order = reader.rules()
    g = check.Grammar(rules, order)
    t = check.Table(g, "module")
    actions, _ = t.actions()
    check.goto = [{s: d for s, d in t.trans[i].items() if s in t.nts}
                  for i in range(len(t.states))]
    return actions, t.prods, reserved


def files(args):
    for a in args:
        if os.path.isdir(a):
            for root, _, names in os.walk(a):
                for n in sorted(names):
                    if n.endswith(".bhop"):
                        yield os.path.join(root, n)
        else:
            yield a


def main():
    actions, prods, reserved = table()
    bad = 0
    for path in files(sys.argv[1:]):
        src = open(path, encoding="utf-8", errors="replace").read()
        try:
            check.parse(src, actions, prods, reserved)
            print(path, "OK")
        except Exception as e:  # the checker raises on a syntax error
            bad += 1
            print("%s: %s" % (path, e))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
