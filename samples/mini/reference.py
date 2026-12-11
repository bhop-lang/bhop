#!/usr/bin/env python3
"""Reference for mini (samples/mini/BRIEF.md)."""
import sys

KEYWORDS = {"fn", "let", "print", "if", "then", "else", "and", "or", "not", "true", "false", "int", "bool"}
PUNCT2 = {"<=", ">=", "==", "!="}
PUNCT1 = set("(),:;=+-*/%<>")
MIN, MAX = -(1 << 63), (1 << 63) - 1


class Fail(Exception):
    def __init__(self, pos, msg):
        self.pos, self.msg = pos, msg


def lex(src):
    toks, i, line, col = [], 0, 1, 1
    while i < len(src):
        ch = src[i]
        if ch == "\n":
            i += 1; line += 1; col = 1; continue
        if ch in " \t\r":
            i += 1; col += len(ch.encode()); continue
        if ch == "#":
            while i < len(src) and src[i] != "\n":
                col += len(src[i].encode()); i += 1
            continue
        start = (line, col)
        if ch.isascii() and ch.isdigit():
            j = i
            while j < len(src) and src[j].isascii() and src[j].isdigit():
                j += 1
            text = src[i:j]
            if int(text) > MAX:
                raise Fail(start, "integer too large")
            toks.append(("int", text, start)); col += j - i; i = j; continue
        if ch.isascii() and (ch.isalpha() or ch == "_"):
            j = i
            while j < len(src) and src[j].isascii() and (src[j].isalnum() or src[j] == "_"):
                j += 1
            text = src[i:j]
            toks.append(("kw" if text in KEYWORDS else "name", text, start)); col += j - i; i = j; continue
        if src[i:i + 2] in PUNCT2:
            toks.append(("p", src[i:i + 2], start)); i += 2; col += 2; continue
        if ch in PUNCT1:
            toks.append(("p", ch, start)); i += 1; col += 1; continue
        raise Fail(start, f"unexpected character '{ch}'")
    toks.append(("eof", "", (line, col)))
    return toks


class Parser:
    def __init__(self, toks):
        self.t, self.i = toks, 0

    def peek(self):
        return self.t[self.i]

    def err(self):
        k, text, pos = self.peek()
        raise Fail(pos, "syntax error at end of input" if k == "eof" else f"syntax error at '{text}'")

    def at(self, text):
        k, t, _ = self.peek()
        return k in ("p", "kw") and t == text

    def eat(self, text):
        if not self.at(text):
            self.err()
        tok = self.peek(); self.i += 1; return tok

    def name(self):
        if self.peek()[0] != "name":
            self.err()
        tok = self.peek(); self.i += 1; return tok

    def program(self):
        items = []
        while self.peek()[0] != "eof":
            if self.at("fn"):
                self.i += 1
                n = self.name(); self.eat("(")
                params = []
                if not self.at(")"):
                    while True:
                        p = self.name(); self.eat(":"); params.append((p, self.type()))
                        if not self.at(","):
                            break
                        self.i += 1
                self.eat(")"); ret = self.type(); self.eat("=")
                body = self.expr(); self.eat(";")
                items.append(("fn", n, params, ret, body))
            elif self.at("let"):
                self.i += 1
                n = self.name(); self.eat("="); e = self.expr(); self.eat(";")
                items.append(("let", n, e))
            elif self.at("print"):
                self.i += 1
                e = self.expr(); self.eat(";")
                items.append(("print", e))
            else:
                self.err()
        return items

    def type(self):
        if self.at("int") or self.at("bool"):
            tok = self.peek(); self.i += 1; return tok[1]
        self.err()

    def expr(self):
        if self.at("if"):
            pos = self.peek()[2]; self.i += 1
            c = self.expr(); self.eat("then"); a = self.expr(); self.eat("else"); b = self.expr()
            return ("if", pos, c, a, b)
        return self.binary(0)

    LEVELS = [["or"], ["and"], ["<", "<=", ">", ">=", "==", "!="], ["+", "-"], ["*", "/", "%"]]

    def binary(self, lv):
        if lv == len(self.LEVELS):
            return self.unary()
        left = self.binary(lv + 1)
        while any(self.at(op) for op in self.LEVELS[lv]):
            op = self.peek(); self.i += 1
            right = self.binary(lv + 1)
            left = ("bin", left[1], op[1], op[2], left, right)
            if lv == 2:
                break
        return left

    def unary(self):
        if self.at("-") or self.at("not"):
            op = self.peek(); self.i += 1
            return ("un", op[2], op[1], self.unary())
        k, text, pos = self.peek()
        if k == "int":
            self.i += 1; return ("int", pos, int(text))
        if self.at("true") or self.at("false"):
            self.i += 1; return ("bool", pos, text == "true")
        if k == "name":
            self.i += 1
            if self.at("("):
                self.i += 1
                args = []
                if not self.at(")"):
                    while True:
                        args.append(self.expr())
                        if not self.at(","):
                            break
                        self.i += 1
                self.eat(")")
                return ("call", pos, text, args)
            return ("name", pos, text)
        if self.at("("):
            self.i += 1
            e = self.expr(); self.eat(")")
            return ("paren", pos, e)
        self.err()


class Checker:
    def __init__(self):
        self.errs, self.fns = [], {}

    def e(self, pos, msg):
        self.errs.append((pos, msg))

    def expect(self, node, want):
        got = self.ty(node)
        if got != "error" and got != want:
            self.e(node[1], f"expected {want}, found {got}")

    def ty(self, n):
        k = n[0]
        if k == "int":
            return "int"
        if k == "bool":
            return "bool"
        if k == "paren":
            return self.ty(n[2])
        if k == "name":
            name = n[2]
            if name in self.vals:
                return self.vals[name]
            if name in self.fns:
                self.e(n[1], f"'{name}' is a function, not a value"); return "error"
            self.e(n[1], f"unknown name '{name}'"); return "error"
        if k == "call":
            name, args = n[2], n[3]
            if name in self.vals:
                self.e(n[1], f"'{name}' is not a function")
                for a in args: self.ty(a)
                return "error"
            if name not in self.fns:
                self.e(n[1], f"unknown name '{name}'")
                for a in args: self.ty(a)
                return "error"
            params, ret = self.fns[name]
            if len(args) != len(params):
                self.e(n[1], f"wrong number of arguments to '{name}': expected {len(params)}, found {len(args)}")
                for a in args: self.ty(a)
            else:
                for a, p in zip(args, params): self.expect(a, p)
            return ret
        if k == "un":
            want = "int" if n[2] == "-" else "bool"
            self.expect(n[3], want); return want
        if k == "bin":
            op, l, r = n[2], n[4], n[5]
            if op in ("and", "or"):
                self.expect(l, "bool"); self.expect(r, "bool"); return "bool"
            if op in ("==", "!="):
                lt = self.ty(l)
                if lt == "error": self.ty(r)
                else: self.expect(r, lt)
                return "bool"
            self.expect(l, "int"); self.expect(r, "int")
            return "bool" if op in ("<", "<=", ">", ">=") else "int"
        if k == "if":
            self.expect(n[2], "bool")
            a = self.ty(n[3])
            if a == "error": return self.ty(n[4])
            self.expect(n[4], a); return a
        raise AssertionError(k)

    def check(self, items):
        lets = {}
        for it in items:
            if it[0] == "fn":
                name = it[1][1]
                if name in self.fns:
                    self.e(it[1][2], f"duplicate definition of '{name}'")
                else:
                    self.fns[name] = ([t for _, t in it[2]], it[3])
        for it in items:
            if it[0] == "fn":
                self.vals = {}
                for p, t in it[2]:
                    if p[1] in self.vals: self.e(p[2], f"duplicate definition of '{p[1]}'")
                    else: self.vals[p[1]] = t
                self.expect(it[4], it[3])
            elif it[0] == "let":
                self.vals = lets
                t = self.ty(it[2])
                name = it[1][1]
                if name in lets or name in self.fns:
                    self.e(it[1][2], f"duplicate definition of '{name}'")
                else:
                    lets[name] = t
            else:
                self.vals = lets; self.ty(it[1])
        return sorted(self.errs, key=lambda e: e[0])


def run(items, out):
    fns = {it[1][1]: it for it in items if it[0] == "fn"}

    def chk(v, pos):
        if v < MIN or v > MAX: raise Fail(pos, "integer overflow")
        return v

    def ev(n, env):
        k = n[0]
        if k in ("int", "bool"): return n[2]
        if k == "paren": return ev(n[2], env)
        if k == "name": return env[n[2]]
        if k == "call":
            f = fns[n[2]]
            vals = [ev(a, env) for a in n[3]]
            return ev(f[4], {p[1]: v for (p, _), v in zip(f[2], vals)})
        if k == "un":
            v = ev(n[3], env)
            return chk(-v, n[1]) if n[2] == "-" else not v
        if k == "bin":
            op = n[2]
            l = ev(n[4], env)
            if op == "and": return l and ev(n[5], env)
            if op == "or": return l or ev(n[5], env)
            r = ev(n[5], env)
            if op == "+": return chk(l + r, n[3])
            if op == "-": return chk(l - r, n[3])
            if op == "*": return chk(l * r, n[3])
            if op in ("/", "%"):
                if r == 0: raise Fail(n[3], "division by zero")
                q = abs(l) // abs(r) * (1 if (l < 0) == (r < 0) else -1)
                chk(q, n[3])
                return q if op == "/" else l - q * r
            return {"<": l < r, "<=": l <= r, ">": l > r, ">=": l >= r, "==": l == r, "!=": l != r}[op]
        if k == "if":
            return ev(n[3] if ev(n[2], env) else n[4], env)

    env = {}
    for it in items:
        if it[0] == "let": env[it[1][1]] = ev(it[2], env)
        elif it[0] == "print":
            v = ev(it[1], env)
            out.write(("true" if v else "false") if isinstance(v, bool) else str(v)); out.write("\n")


def main():
    sys.setrecursionlimit(100000)
    if len(sys.argv) != 2:
        print("usage: mini <file>", file=sys.stderr); sys.exit(2)
    path = sys.argv[1]
    src = open(path, encoding="utf-8").read()
    def report(pos, kind, msg):
        print(f"{path}:{pos[0]}:{pos[1]}: {kind}: {msg}", file=sys.stderr)
    try:
        items = Parser(lex(src)).program()
    except Fail as f:
        report(f.pos, "error", f.msg); sys.exit(1)
    errs = Checker().check(items)
    for pos, msg in errs:
        report(pos, "error", msg)
    if errs:
        sys.exit(1)
    try:
        run(items, sys.stdout)
    except Fail as f:
        sys.stdout.flush(); report(f.pos, "runtime error", f.msg); sys.exit(1)


main()
