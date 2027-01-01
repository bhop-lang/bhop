#!/usr/bin/env python3
"""Write the methods of Eq, Ord, Hash, Clone, Format, Encode and Decode as
BunnyHopper source (spec 8.3, 8.8; docs/std.md 3, 5.1, 9.2).

Usage: python3 tools/derive/derive.py FILE.bhop [FILE.bhop ...] [--check] [--stdout]

For each input, the methods of every struct and enum whose conformance list
names one of those interfaces go to `<stem>_derived.bhop` beside the input,
in the same module. A method the module already declares by hand is left
out. See tools/derive/README.md.
"""

import os
import re
import sys

DERIVABLE = ("Eq", "Ord", "Hash", "Clone", "Format", "Encode", "Decode")
INTS = {"i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128",
        "isize", "usize"} | {"c_char", "c_schar", "c_uchar", "c_short", "c_ushort",
                             "c_int", "c_uint", "c_long", "c_ulong", "c_longlong",
                             "c_ulonglong", "c_size_t", "c_ssize_t"}
FLOATS = {"f16", "bf16", "f32", "f64", "c_float", "c_double"}
PRIMS = INTS | FLOATS | {"bool", "char", "str"}
COLLECTIONS = {"List", "Map", "Set", "Deque", "Box"}
NO_CODEC = {"Task", "cstr", "Scope", "Formatter"}
KNOWN_ATTRS = {"key", "alias", "skip", "positional", "tag", "bytes", "from",
               "deprecated", "align", "packed", "extensible", "export", "inline",
               "noinline"}


class DeriveError(Exception):
    pass


# ---------------------------------------------------------------- lexing

class Tok:
    __slots__ = ("kind", "text", "line", "start", "end")

    def __init__(self, kind, text, line, start, end):
        self.kind, self.text, self.line, self.start, self.end = kind, text, line, start, end

    def __repr__(self):
        return "%s:%r@%d" % (self.kind, self.text, self.line)


PUNCT = sorted("""
... ..= .. ?. ?? == != <= >= && || << >> += -= *= /= %= &= |= ^= +% -% *% => ::
{ } ( ) [ ] ; : , . ? ! = < > + - * / % & | ^ ~ @ #
""".split(), key=len, reverse=True)


def lex(src):
    toks = []
    i, line, n = 0, 1, len(src)
    while i < n:
        c = src[i]
        if c == "\n":
            line += 1
            i += 1
            continue
        if c in " \t\r":
            i += 1
            continue
        if src.startswith("///", i) and not src.startswith("////", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            text = src[i + 3:j]
            if text.startswith(" "):
                text = text[1:]
            toks.append(Tok("doc", text, line, i, j))
            i = j
            continue
        if src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            m = re.match(r"//\s*derive:\s*(.*)$", src[i:j])
            if m:
                toks.append(Tok("marker", m.group(1).strip(), line, i, j))
            i = j
            continue
        if src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            line += src.count("\n", i, j)
            i = j
            continue
        m = re.match(r'(r)(#*)"', src[i:])
        if m:
            close = '"' + m.group(2)
            j = src.find(close, i + len(m.group(0)))
            j = n if j < 0 else j + len(close)
            toks.append(Tok("str", src[i:j], line, i, j))
            line += src.count("\n", i, j)
            i = j
            continue
        if c == '"' or (c in "bc" and i + 1 < n and src[i + 1] == '"'):
            j = i + (2 if c != '"' else 1)
            while j < n and src[j] != '"':
                j += 2 if src[j] == "\\" else 1
            j += 1
            toks.append(Tok("str", src[i:j], line, i, j))
            line += src.count("\n", i, j)
            i = j
            continue
        if c == "'" or (c == "b" and i + 1 < n and src[i + 1] == "'"):
            j = i + (2 if c == "b" else 1)
            while j < n and src[j] != "'":
                j += 2 if src[j] == "\\" else 1
            j += 1
            toks.append(Tok("char", src[i:j], line, i, j))
            i = j
            continue
        if c.isalpha() or c == "_":
            m = re.match(r"[A-Za-z_][A-Za-z0-9_]*", src[i:])
            toks.append(Tok("id", m.group(0), line, i, i + len(m.group(0))))
            i += len(m.group(0))
            continue
        if c.isdigit():
            m = re.match(r"0[xX][0-9a-fA-F_]+|0[oO][0-7_]+|0[bB][01_]+|"
                         r"[0-9][0-9_]*(\.[0-9][0-9_]*)?([eE][+-]?[0-9_]+)?", src[i:])
            toks.append(Tok("num", m.group(0), line, i, i + len(m.group(0))))
            i += len(m.group(0))
            continue
        for p in PUNCT:
            if src.startswith(p, i):
                toks.append(Tok("p", p, line, i, i + len(p)))
                i += len(p)
                break
        else:
            raise DeriveError("%d: unexpected character %r" % (line, c))
    toks.append(Tok("eof", "", line, n, n))
    return toks


# ---------------------------------------------------------------- types

class Type:
    """kind: named, opt, array, slice, shared, tuple, ptr, dyn, fn, err."""

    def __init__(self, kind, name=None, args=(), inner=None, elems=(), length=None, text=None):
        self.kind = kind
        self.name = name
        self.args = list(args)
        self.inner = inner
        self.elems = list(elems)
        self.length = length
        self.text = text

    def render(self):
        k = self.kind
        if k == "named":
            if not self.args:
                return self.name
            return "%s[%s]" % (self.name, ", ".join(
                a.render() if isinstance(a, Type) else a for a in self.args))
        if k == "opt":
            return "?" + self.inner.render()
        if k == "array":
            return "[%s]%s" % (self.length, self.inner.render())
        if k == "slice":
            return "[]" + self.inner.render()
        if k == "shared":
            return "shared " + self.inner.render()
        if k == "tuple":
            return "(%s)" % ", ".join(e.render() for e in self.elems)
        return self.text

    def base(self):
        return self.name if self.kind == "named" else None

    def coll(self):
        """The collection's name when this is an unqualified prelude collection."""
        if self.kind == "named" and self.name in COLLECTIONS:
            return self.name
        return None

    def targ(self, i):
        a = self.args[i]
        if not isinstance(a, Type):
            raise DeriveError("a constant where a type argument is expected: %s" % a)
        return a


class Field:
    def __init__(self, name, ty, default, attrs, doc, line):
        self.name, self.ty, self.default, self.attrs, self.doc, self.line = \
            name, ty, default, attrs, doc, line

    def key(self):
        return self.attrs["key"][0] if "key" in self.attrs else '"%s"' % self.name

    def aliases(self):
        return self.attrs.get("alias", [])


class Variant:
    def __init__(self, name, kind, fields, value, attrs, doc, line):
        self.name, self.kind, self.fields, self.value, self.attrs, self.doc, self.line = \
            name, kind, fields, value, attrs, doc, line

    def key(self):
        return self.attrs["key"][0] if "key" in self.attrs else '"%s"' % self.name


class Decl:
    def __init__(self, kind, name, params, ifaces, pub, attrs, doc, line):
        self.kind, self.name, self.params, self.ifaces = kind, name, params, ifaces
        self.pub, self.attrs, self.doc, self.line = pub, attrs, doc, line
        self.fields = []
        self.variants = []
        self.underlying = None      # C-style enums
        self.distinct = None        # distinct types (marker)

    def self_type(self):
        if not self.params:
            return self.name
        return "%s[%s]" % (self.name, ", ".join(p[0] for p in self.params))

    def prefix(self):
        """The method prefix: type parameters bare, constant ones with their type."""
        if not self.params:
            return self.name
        out = []
        for name, cons in self.params:
            if cons and cons.strip() in INTS:
                out.append("%s: %s" % (name, cons.strip()))
            else:
                out.append(name)
        return "%s[%s]" % (self.name, ", ".join(out))

    def generic_params(self):
        if not self.params:
            return ""
        return "[%s]" % ", ".join(n + (": " + c if c else "") for n, c in self.params)

    def unit_only(self):
        return self.kind == "enum" and all(v.kind == "unit" for v in self.variants)


# ---------------------------------------------------------------- parsing

class Parser:
    def __init__(self, src, path):
        self.src = src
        self.path = path
        self.toks = lex(src)
        self.i = 0
        self.unions = set()

    def peek(self, k=0):
        return self.toks[min(self.i + k, len(self.toks) - 1)]

    def next(self):
        t = self.toks[self.i]
        self.i += 1
        return t

    def at(self, text, k=0):
        t = self.peek(k)
        return t.kind in ("p", "id") and t.text == text

    def expect(self, text):
        t = self.next()
        if t.text != text:
            raise DeriveError("%s:%d: expected '%s', found '%s'" % (self.path, t.line, text, t.text))
        return t

    def ident(self):
        t = self.next()
        if t.kind != "id":
            raise DeriveError("%s:%d: expected a name, found '%s'" % (self.path, t.line, t.text))
        return t.text

    def skip_balanced(self):
        """Skips one bracketed group starting at an opening token."""
        pairs = {"(": ")", "[": "]", "{": "}"}
        depth = 0
        while True:
            t = self.next()
            if t.kind == "eof":
                return
            if t.kind == "p" and t.text in pairs:
                depth += 1
            elif t.kind == "p" and t.text in pairs.values():
                depth -= 1
                if depth == 0:
                    return

    def text_until(self, stops):
        """Source text up to (not including) a stop token at depth 0."""
        start = self.peek().start
        depth = 0
        while True:
            t = self.peek()
            if t.kind == "eof":
                break
            if depth == 0 and t.kind == "p" and t.text in stops:
                break
            if t.kind == "p" and t.text in "([{":
                depth += 1
            elif t.kind == "p" and t.text in ")]}":
                depth -= 1
            self.next()
        return self.src[start:self.peek().start].strip()

    def skip_decl(self):
        depth = 0
        while True:
            t = self.next()
            if t.kind == "eof":
                return
            if t.kind == "p" and t.text in "([{":
                depth += 1
            elif t.kind == "p" and t.text in ")]}":
                depth -= 1
                if depth == 0 and t.text == "}":
                    if self.at(";"):
                        self.next()
                    if not (self.at("else") or self.at("catch")):
                        return
            elif depth == 0 and t.kind == "p" and t.text == ";":
                return

    def attributes(self):
        attrs = {}
        while self.at("@"):
            line = self.next().line
            name = self.ident()
            while self.at("."):
                self.next()
                name += "." + self.ident()
            args = []
            if self.at("("):
                self.next()
                while not self.at(")"):
                    args.append(self.text_until((",", ")")))
                    if self.at(","):
                        self.next()
                self.expect(")")
            attrs[name] = args
            attrs.setdefault("@lines", {})[name] = line
        return attrs

    def docs(self):
        lines = []
        while self.peek().kind == "doc":
            lines.append(self.next().text)
        return "\n".join(lines) if lines else ""

    def type_args(self):
        args = []
        self.expect("[")
        while not self.at("]"):
            t = self.peek()
            if t.kind == "id" or (t.kind == "p" and t.text in ("?", "*", "[", "(")) \
                    or self.at("shared") or self.at("dyn") or self.at("fn"):
                if t.kind == "p" and t.text == "(" and not self.looks_tuple_type():
                    args.append(self.text_until((",", "]")))
                else:
                    args.append(self.type())
            else:
                args.append(self.text_until((",", "]")))
            if self.at(","):
                self.next()
        self.expect("]")
        return args

    def looks_tuple_type(self):
        return True

    def type(self):
        t = self.base_or_prefixed()
        if self.at("!"):
            self.next()
            err = self.type()
            return Type("err", text=t.render() + " ! " + err.render())
        return t

    def base_or_prefixed(self):
        if self.at("?"):
            self.next()
            return Type("opt", inner=self.base_or_prefixed())
        if self.at("*"):
            start = self.peek().start
            self.next()
            if self.at("const"):
                self.next()
            inner = self.base_or_prefixed()
            return Type("ptr", text=self.src[start:self.toks[self.i - 1].end], inner=inner)
        if self.at("shared"):
            self.next()
            inner = self.base_or_prefixed()
            return Type("shared", inner=inner)
        if self.at("dyn"):
            start = self.peek().start
            self.next()
            self.base_or_prefixed()
            return Type("dyn", text=self.src[start:self.toks[self.i - 1].end])
        if self.at("["):
            start = self.peek().start
            self.next()
            if self.at("]"):
                self.next()
                if self.at("mut"):
                    self.next()
                return Type("slice", inner=self.base_or_prefixed())
            if self.at(","):
                while not self.at("]"):
                    self.next()
                self.next()
                if self.at("mut"):
                    self.next()
                self.base_or_prefixed()
                return Type("dyn", text=self.src[start:self.toks[self.i - 1].end])
            length = self.text_until(("]",))
            self.expect("]")
            return Type("array", length=length, inner=self.base_or_prefixed())
        if self.at("(") :
            self.next()
            elems = [self.type()]
            while self.at(","):
                self.next()
                elems.append(self.type())
            self.expect(")")
            return Type("tuple", elems=elems)
        if self.at("fn") or self.at("extern") or self.at("pure") or self.at("hermetic") or self.at("do"):
            start = self.peek().start
            while not self.at("("):
                self.next()
            self.skip_balanced()
            if not (self.at(";") or self.at("=") or self.at(",") or self.at("]") or self.at(")")):
                self.type()
            return Type("fn", text=self.src[start:self.toks[self.i - 1].end])
        name = self.ident()
        args = []
        if self.at("["):
            args = self.type_args()
        while self.at(".") and self.peek(1).kind == "id":
            self.next()
            name += "." + self.ident()
            if self.at("["):
                args = self.type_args()
        return Type("named", name=name, args=args)

    def generic_params(self):
        params = []
        if not self.at("["):
            return params
        self.next()
        while not self.at("]"):
            name = self.ident()
            cons = None
            if self.at(":"):
                self.next()
                cons = self.text_until((",", "]"))
            params.append((name, cons))
            if self.at(","):
                self.next()
        self.expect("]")
        return params

    def fields(self):
        out = []
        self.expect("{")
        while not self.at("}"):
            doc = self.docs()
            attrs = self.attributes()
            doc = doc or self.docs()
            line = self.peek().line
            if self.at("pub"):
                self.next()
            name = self.ident()
            self.expect(":")
            ty = self.type()
            default = None
            if self.at("="):
                self.next()
                default = self.text_until((";",))
            self.expect(";")
            out.append(Field(name, ty, default, attrs, doc, line))
        self.expect("}")
        return out

    def parse(self):
        decls = []
        while self.peek().kind != "eof":
            if self.at("import"):
                self.skip_decl()
                continue
            marker = None
            if self.peek().kind == "marker":
                marker = self.next()
            doc = self.docs()
            attrs = self.attributes()
            doc = doc or self.docs()
            if self.peek().kind == "marker":
                marker = self.next()
            if self.peek().kind in ("doc", "marker"):
                continue
            pub = False
            if self.at("pub"):
                self.next()
                pub = True
            line = self.peek().line
            if self.at("struct") or self.at("enum"):
                kind = self.next().text
                name = self.ident()
                params = self.generic_params()
                ifaces = []
                if self.at(":"):
                    self.next()
                    ifaces.append(self.type())
                    while self.at(","):
                        self.next()
                        ifaces.append(self.type())
                d = Decl(kind, name, params, [], pub, attrs, doc, line)
                for t in ifaces:
                    if kind == "enum" and t.kind == "named" and t.name in INTS and d.underlying is None and not d.ifaces:
                        d.underlying = t.name
                    elif t.kind == "named":
                        d.ifaces.append(t.name)
                if kind == "struct":
                    d.fields = self.fields()
                else:
                    self.variants(d)
                decls.append(d)
            elif self.at("union"):
                self.next()
                self.unions.add(self.ident())
                self.skip_decl()
            elif self.at("type"):
                self.next()
                name = self.ident()
                params = self.generic_params()
                self.expect("=")
                if self.at("distinct") and marker is not None:
                    self.next()
                    under = self.type()
                    d = Decl("distinct", name, params, [], pub, attrs, doc, line)
                    d.distinct = under
                    d.ifaces = [s.strip() for s in marker.text.split(",") if s.strip()]
                    for s in d.ifaces:
                        if s not in DERIVABLE:
                            raise DeriveError("%s:%d: unknown interface '%s' in a derive marker" % (self.path, marker.line, s))
                    decls.append(d)
                self.skip_decl()
            else:
                self.skip_decl()
        return decls

    def variants(self, d):
        self.expect("{")
        while not self.at("}"):
            doc = self.docs()
            attrs = self.attributes()
            doc = doc or self.docs()
            line = self.peek().line
            name = self.ident()
            if self.at("{"):
                v = Variant(name, "payload", self.fields(), None, attrs, doc, line)
            elif self.at("("):
                self.next()
                ty = self.type()
                self.expect(")")
                self.expect(";")
                v = Variant(name, "value", [], ty, attrs, doc, line)
            else:
                if self.at("="):
                    self.next()
                    self.text_until((";",))
                self.expect(";")
                v = Variant(name, "unit", [], None, attrs, doc, line)
            d.variants.append(v)
        self.expect("}")


# ---------------------------------------------------------------- generation

def snake(name):
    s = re.sub(r"(?<=[a-z0-9])([A-Z])", r"_\1", name)
    return s.lower()


def quote(text):
    return '"%s"' % text.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n").replace("\t", "\\t")


def str_value(lit):
    """The value of a plain string literal, for comparing encoded names."""
    if lit.startswith('r'):
        return lit.strip("r#")[1:-1]
    body = lit[1:-1]
    return re.sub(r"\\(.)", r"\1", body)


class Gen:
    def __init__(self, path, module, imports, unions, source_names):
        self.path = path
        self.module = module          # e.g. "std/encoding", or None
        self.imports = imports        # [(binding, line)]
        self.unions = unions
        self.lines = []
        self.used = set()
        self.tmp = 0
        self.plain_params = set()     # type parameters constrained by Plain
        # Own codec binders must not capture a type, prefix binder or import
        # mentioned in the source, including names used only in field types.
        def codec_param(base):
            name, suffix = base, 0
            while name in source_names:
                suffix += 1
                name = base + str(suffix)
            return name
        self.encoder_param = codec_param("E")
        self.decoder_param = codec_param("D")
        self.record_sink_param = codec_param("S")
        self.record_state_param = codec_param("R")
        self.record_layouts = set()

    # names of std modules
    def q(self, mod, name):
        path = "std/" + mod
        if self.module == path:
            return name
        self.used.add(path)
        return "%s.%s" % (mod, name)

    def fresh(self, base="t"):
        self.tmp += 1
        return "f_%s%d" % (base, self.tmp)

    def err(self, line, msg):
        raise DeriveError("%s:%d: %s" % (self.path, line, msg))

    # ---- type classification

    def simple(self, t):
        """A type that has the interface's methods itself: a primitive, a
        type parameter or a declared type, not a collection, optional,
        tuple or array."""
        return t.kind == "named" and t.coll() is None

    def check_kind(self, t, line, what):
        if t.kind in ("ptr", "dyn", "fn", "err"):
            self.err(line, "%s: a field of type %s has no %s" % (what, t.render(), what))
        if t.kind == "slice":
            self.err(line, "a slice is not a field type")
        if t.kind == "shared" and t.inner.kind in ("fn", "dyn"):
            if what in ("Encode", "Decode", "Eq", "Ord", "Hash", "Format"):
                self.err(line, "%s: a field of type %s has no %s" % (what, t.render(), what))
        if t.kind == "named" and what in ("Encode", "Decode"):
            if t.name in NO_CODEC or t.name in self.unions:
                self.err(line, "a field of type %s has no codec" % t.render())

    # ---- Eq: statements that return false on a difference

    def eq_steps(self, t, a, b, line, ind):
        self.check_kind(t, line, "Eq")
        c = t.coll()
        p = " " * ind
        if t.kind == "named" and c is None:
            return [p + "if (!%s.eq(%s)) { return false; }" % (a, b)]
        if t.kind == "array" or c == "List":
            e = t.inner if t.kind == "array" else t.targ(0)
            if self.simple(e):
                return [p + "if (!%s(%s, %s)) { return false; }" % (self.q("seq", "eq[%s]" % e.render()), a, b)]
            i, x = self.fresh("i"), self.fresh("x")
            out = [p + "if (%s.len() != %s.len()) { return false; }" % (a, b),
                   p + "for (%s, %s in %s) {" % (i, x, a)]
            out += self.eq_steps(e, x, "%s[%s]" % (b, i), line, ind + 4)
            out.append(p + "}")
            return out
        if c == "Map":
            return [p + "if (!%s(%s, %s)) { return false; }" % (
                self.q("maps", "eq[%s, %s]" % (t.targ(0).render(), t.targ(1).render())), a, b)]
        if c == "Set":
            return [p + "if (!%s(%s, %s)) { return false; }" % (
                self.q("maps", "set_eq[%s]" % t.targ(0).render()), a, b)]
        if c == "Box" or t.kind == "shared":
            return self.eq_steps(t.targ(0) if c else t.inner, "(*%s)" % a, "(*%s)" % b, line, ind)
        if t.kind == "opt":
            out = [p + "if (%s == null) {" % a,
                   p + "    if (%s != null) { return false; }" % b,
                   p + "} else if (%s == null) {" % b,
                   p + "    return false;",
                   p + "} else {"]
            out += self.eq_steps(t.inner, a + "!", b + "!", line, ind + 4)
            out.append(p + "}")
            return out
        if t.kind == "tuple":
            out = []
            for i, e in enumerate(t.elems):
                out += self.eq_steps(e, "%s.%d" % (a, i), "%s.%d" % (b, i), line, ind)
            return out
        self.err(line, "Eq: no eq for %s" % t.render())

    # ---- Ord: statements that return on a difference

    def cmp_steps(self, t, a, b, line, ind):
        self.check_kind(t, line, "Ord")
        c = t.coll()
        p = " " * ind
        v = self.fresh("c")
        if t.kind == "named" and c is None:
            return [p + "let %s = %s.cmp(%s);" % (v, a, b),
                    p + "if (%s != .Equal) { return %s; }" % (v, v)]
        if t.kind == "array" or c == "List":
            e = t.inner if t.kind == "array" else t.targ(0)
            if self.simple(e):
                return [p + "let %s = %s(%s, %s);" % (v, self.q("seq", "cmp[%s]" % e.render()), a, b),
                        p + "if (%s != .Equal) { return %s; }" % (v, v)]
            i, x = self.fresh("i"), self.fresh("x")
            out = [p + "for (%s, %s in %s) {" % (i, x, a),
                   p + "    if (%s >= %s.len()) { return .Greater; }" % (i, b)]
            out += self.cmp_steps(e, x, "%s[%s]" % (b, i), line, ind + 4)
            out += [p + "}",
                    p + "if (%s.len() < %s.len()) { return .Less; }" % (a, b)]
            return out
        if c in ("Map", "Set", "Deque"):
            self.err(line, "Ord: a %s has no order; write cmp by hand" % c)
        if c == "Box" or t.kind == "shared":
            return self.cmp_steps(t.targ(0) if c else t.inner, "(*%s)" % a, "(*%s)" % b, line, ind)
        if t.kind == "opt":
            out = [p + "if (%s == null) {" % a,
                   p + "    if (%s != null) { return .Less; }" % b,
                   p + "} else if (%s == null) {" % b,
                   p + "    return .Greater;",
                   p + "} else {"]
            out += self.cmp_steps(t.inner, a + "!", b + "!", line, ind + 4)
            out.append(p + "}")
            return out
        if t.kind == "tuple":
            out = []
            for i, e in enumerate(t.elems):
                out += self.cmp_steps(e, "%s.%d" % (a, i), "%s.%d" % (b, i), line, ind)
            return out
        self.err(line, "Ord: no cmp for %s" % t.render())

    # ---- Hash

    def hash_steps(self, t, a, line, ind):
        self.check_kind(t, line, "Hash")
        c = t.coll()
        p = " " * ind
        if t.kind == "named" and c is None:
            if t.name in FLOATS:
                # Floats are not Hash (spec 8.5); their eq is the total order,
                # equality of bits, so the bits are hashed.
                return [p + "h.write(%s.to_le_bytes());" % a]
            return [p + "%s.hash(mut h);" % a]
        if t.kind == "array" or c == "List":
            e = t.inner if t.kind == "array" else t.targ(0)
            if self.simple(e) and e.name not in FLOATS:
                return [p + "%s(%s, mut h);" % (self.q("seq", "hash[%s]" % e.render()), a)]
            x = self.fresh("x")
            out = [p + "h.write_u64(%s.len() as u64);" % a, p + "for (%s in %s) {" % (x, a)]
            out += self.hash_steps(e, x, line, ind + 4)
            out.append(p + "}")
            return out
        if c in ("Map", "Set", "Deque"):
            self.err(line, "Hash: a %s has no hash; write hash by hand" % c)
        if c == "Box" or t.kind == "shared":
            return self.hash_steps(t.targ(0) if c else t.inner, "(*%s)" % a, line, ind)
        if t.kind == "opt":
            out = [p + "if (%s == null) {" % a, p + "    h.write_u64(0);", p + "} else {",
                   p + "    h.write_u64(1);"]
            out += self.hash_steps(t.inner, a + "!", line, ind + 4)
            out.append(p + "}")
            return out
        if t.kind == "tuple":
            out = []
            for i, e in enumerate(t.elems):
                out += self.hash_steps(e, "%s.%d" % (a, i), line, ind)
            return out
        self.err(line, "Hash: no hash for %s" % t.render())

    # ---- Clone: (statements, expression)

    def copied(self, t):
        """A type known to be copied implicitly: a primitive, a type
        parameter constrained by Plain, a counted handle, or an array or
        tuple of such."""
        if t.kind == "named":
            return t.name in PRIMS or t.name in self.plain_params
        if t.kind == "shared":
            return True
        if t.kind == "array":
            return self.copied(t.inner)
        if t.kind == "tuple":
            return all(self.copied(e) for e in t.elems)
        if t.kind == "opt":
            return self.copied(t.inner)
        return False

    def clone_of(self, t, a, line, ind):
        self.check_kind(t, line, "Clone")
        c = t.coll()
        p = " " * ind
        if t.kind == "named" and c is None:
            if self.copied(t):
                return [], a
            return [], "%s.clone()" % a
        if t.kind == "shared":
            return [], a
        if t.kind == "array":
            # An array has no clone of its own (spec 8.5): one of copied
            # elements is copied, and one of a written length is cloned
            # element by element.
            if self.copied(t.inner):
                return [], a
            if not re.fullmatch(r"[0-9]+", t.length) or int(t.length) > 64:
                self.err(line, "Clone: the elements of %s are not known to be copied; "
                         "constrain them by Plain or write clone by hand" % t.render())
            out, parts = [], []
            for i in range(int(t.length)):
                s, ex = self.clone_of(t.inner, "%s[%d]" % (a, i), line, ind)
                out += s
                parts.append(ex)
            return out, "[_]%s{ %s }" % (t.inner.render(), ", ".join(parts)) if parts \
                else "[0]%s{}" % t.inner.render()
        if c == "List":
            e = t.targ(0)
            if self.simple(e) or e.kind == "shared":
                return [], "%s(%s)" % (self.q("seq", "from[%s]" % e.render()), a)
            out_v, x = self.fresh("t"), self.fresh("x")
            # Clone methods are pure; List.with_capacity is not. Starting
            # empty and using hermetic push keeps generated code ordinary.
            out = [p + "var %s = List[%s].new();" % (out_v, e.render()),
                   p + "for (%s in %s) {" % (x, a)]
            s, ex = self.clone_of(e, x, line, ind + 4)
            out += s + [p + "    %s.push(%s);" % (out_v, ex), p + "}"]
            return out, out_v
        if c == "Map":
            k, v = t.targ(0), t.targ(1)
            return [], "%s(%s)" % (self.q("maps", "clone[%s, %s]" % (k.render(), v.render())), a)
        if c == "Set":
            return [], "%s(%s)" % (self.q("maps", "clone_set[%s]" % t.targ(0).render()), a)
        if c == "Deque":
            self.err(line, "Clone: a Deque has no clone; write clone by hand")
        if c == "Box":
            s, ex = self.clone_of(t.targ(0), "(*%s)" % a, line, ind)
            return s, "Box[%s].new(%s)" % (t.targ(0).render(), ex)
        if t.kind == "opt":
            v = self.fresh("t")
            if self.copied(t.inner):
                return [], a
            s, ex = self.clone_of(t.inner, a + "!", line, ind + 4)
            if not s:
                return [p + "let %s: %s = if (%s == null) null else %s;" % (v, t.render(), a, ex)], v
            out = [p + "var %s: %s = null;" % (v, t.render()), p + "if (%s != null) {" % a]
            out += s + [p + "    %s = %s;" % (v, ex), p + "}"]
            return out, v
        if t.kind == "tuple":
            out, parts = [], []
            for i, e in enumerate(t.elems):
                s, ex = self.clone_of(e, "%s.%d" % (a, i), line, ind)
                out += s
                parts.append(ex)
            return out, "(%s)" % ", ".join(parts)
        self.err(line, "Clone: no clone for %s" % t.render())

    # ---- Format

    def fmt_steps(self, t, a, line, ind):
        self.check_kind(t, line, "Format")
        c = t.coll()
        p = " " * ind
        if t.kind == "named" and c is None:
            return [p + "%s.format(mut f);" % a]
        if t.kind == "array" or c == "List":
            e = t.inner if t.kind == "array" else t.targ(0)
            if self.simple(e):
                return [p + "%s(mut f, %s);" % (self.q("fmt", "write_seq[%s]" % e.render()), a)]
            i, x = self.fresh("i"), self.fresh("x")
            out = [p + 'f.write("[");', p + "for (%s, %s in %s) {" % (i, x, a),
                   p + '    if (%s > 0) { f.write(", "); }' % i]
            out += self.fmt_steps(e, x, line, ind + 4)
            out += [p + "}", p + 'f.write("]");']
            return out
        if c == "Map":
            k, v = t.targ(0), t.targ(1)
            if not (self.simple(k) and self.simple(v)):
                self.err(line, "Format: write format by hand for %s" % t.render())
            return [p + "%s(mut f, %s);" % (self.q("fmt", "write_map[%s, %s]" % (k.render(), v.render())), a)]
        if c == "Set":
            return [p + "%s(mut f, %s);" % (self.q("fmt", "write_set[%s]" % t.targ(0).render()), a)]
        if c == "Deque":
            return [p + "%s(mut f, %s);" % (self.q("fmt", "write_deque[%s]" % t.targ(0).render()), a)]
        if c == "Box" or t.kind == "shared":
            return self.fmt_steps(t.targ(0) if c else t.inner, "(*%s)" % a, line, ind)
        if t.kind == "opt":
            out = [p + "if (%s == null) {" % a, p + '    f.write("null");', p + "} else {"]
            out += self.fmt_steps(t.inner, a + "!", line, ind + 4)
            out.append(p + "}")
            return out
        if t.kind == "tuple":
            out = [p + 'f.write("(");']
            for i, e in enumerate(t.elems):
                if i:
                    out.append(p + 'f.write(", ");')
                out += self.fmt_steps(e, "%s.%d" % (a, i), line, ind)
            out.append(p + 'f.write(")");')
            return out
        self.err(line, "Format: no format for %s" % t.render())

    def fmt_fields(self, name, fields, base, ind):
        p = " " * ind
        if not fields:
            return [p + "f.write(%s);" % quote(name + "{}")]
        out = []
        for i, fl in enumerate(fields):
            lead = (name + "{ " if i == 0 else ", ") + fl.name + " = "
            out.append(p + "f.write(%s);" % quote(lead))
            out += self.fmt_steps(fl.ty, "%s.%s" % (base, fl.name), fl.line, ind)
        out.append(p + 'f.write(" }");')
        return out

    # ---- Encode

    def enc_steps(self, t, a, line, ind, as_bytes=False):
        self.check_kind(t, line, "Encode")
        c = t.coll()
        p = " " * ind
        if as_bytes:
            return [p + "try e.bytes(%s);" % a]
        if t.kind == "named" and c is None:
            return [p + "try %s.encode[%s](mut e);" % (a, self.encoder_param)]
        if t.kind == "array" or c == "List":
            e = t.inner if t.kind == "array" else t.targ(0)
            if self.simple(e):
                return [p + "try %s(%s, mut e);" % (self.q("encoding", "encode_seq[%s, %s]" % (e.render(), self.encoder_param)), a)]
            x = self.fresh("x")
            out = [p + "try e.begin_seq(%s.len());" % a, p + "for (%s in %s) {" % (x, a)]
            out += self.enc_steps(e, x, line, ind + 4)
            out += [p + "}", p + "try e.end_seq();"]
            return out
        if c == "Map":
            k, v = t.targ(0), t.targ(1)
            if not (self.simple(k) and self.simple(v)):
                self.err(line, "Encode: write encode by hand for %s" % t.render())
            return [p + "try %s(%s, mut e);" % (self.q("encoding", "encode_map[%s, %s, %s]" % (k.render(), v.render(), self.encoder_param)), a)]
        if c == "Set":
            if not self.simple(t.targ(0)):
                self.err(line, "Encode: write encode by hand for %s" % t.render())
            return [p + "try %s(%s, mut e);" % (self.q("encoding", "encode_set[%s, %s]" % (t.targ(0).render(), self.encoder_param)), a)]
        if c == "Deque":
            self.err(line, "Encode: a Deque has no codec; write encode by hand")
        if c == "Box" or t.kind == "shared":
            return self.enc_steps(t.targ(0) if c else t.inner, "(*%s)" % a, line, ind)
        if t.kind == "opt":
            out = [p + "if (%s == null) {" % a, p + "    try e.none();", p + "} else {"]
            out += self.enc_steps(t.inner, a + "!", line, ind + 4)
            out.append(p + "}")
            return out
        if t.kind == "tuple":
            # A tuple is a sequence (spec 8.8).
            out = [p + "try e.begin_seq(%d);" % len(t.elems)]
            for i, el in enumerate(t.elems):
                out += self.enc_steps(el, "%s.%d" % (a, i), line, ind)
            out.append(p + "try e.end_seq();")
            return out
        self.err(line, "Encode: no codec for %s" % t.render())

    # ---- Decode: (statements, expression naming a local)

    def dec(self, t, line, ind, as_bytes=False):
        self.check_kind(t, line, "Decode")
        c = t.coll()
        p = " " * ind
        v = self.fresh("t")
        if as_bytes:
            return [p + "var %s = List[u8].new();" % v, p + "try d.bytes(mut %s);" % v], v
        if t.kind == "named" and c is None:
            return [p + "let %s = try %s.decode[%s](mut d);" % (v, t.render(), self.decoder_param)], v
        if c == "List":
            e = t.targ(0)
            if self.simple(e):
                return [p + "let %s = try %s(mut d);" % (v, self.q("encoding", "decode_list[%s, %s]" % (e.render(), self.decoder_param)))], v
            out = [p + "var %s = List[%s].new();" % (v, e.render()),
                   p + "try d.begin_seq();",
                   p + "while (try d.next_element()) {"]
            s, ex = self.dec(e, line, ind + 4)
            out += s + [p + "    %s.push(%s);" % (v, ex), p + "}"]
            return out, v
        if t.kind == "array":
            e = t.inner
            if re.fullmatch(r"[0-9]+", t.length) and int(t.length) <= 64 and not self.copied(e):
                # Elements with no zero value: a sequence of exactly N.
                out = [p + "try d.begin_seq();"]
                parts = []
                for _ in range(int(t.length)):
                    out.append(p + "if (!(try d.next_element())) { fail d.error(.OutOfRange, null); }")
                    s, ex = self.dec(e, line, ind)
                    out += s
                    parts.append(ex)
                out.append(p + "if (try d.next_element()) { fail d.error(.OutOfRange, null); }")
                out.append(p + "let %s = [_]%s{ %s };" % (v, e.render(), ", ".join(parts)) if parts
                           else p + "let %s = [0]%s{};" % (v, e.render()))
                return out, v
            if not self.simple(e):
                self.err(line, "Decode: write decode by hand for %s" % t.render())
            # decode_into fills a zeroed array, so T needs a zero value (spec 5.10).
            return [p + "var %s: %s = [%s]{};" % (v, t.render(), t.length),
                    p + "try %s(mut d, mut %s);" % (self.q("encoding", "decode_into[%s, %s]" % (e.render(), self.decoder_param)), v)], v
        if c == "Map":
            k, val = t.targ(0), t.targ(1)
            if not (self.simple(k) and self.simple(val)):
                self.err(line, "Decode: write decode by hand for %s" % t.render())
            return [p + "let %s = try %s(mut d);" % (v, self.q("encoding", "decode_map[%s, %s, %s]" % (k.render(), val.render(), self.decoder_param)))], v
        if c == "Set":
            if not self.simple(t.targ(0)):
                self.err(line, "Decode: write decode by hand for %s" % t.render())
            return [p + "let %s = try %s(mut d);" % (v, self.q("encoding", "decode_set[%s, %s]" % (t.targ(0).render(), self.decoder_param)))], v
        if c == "Deque":
            self.err(line, "Decode: a Deque has no codec; write decode by hand")
        if c == "Box":
            s, ex = self.dec(t.targ(0), line, ind)
            return s + [p + "let %s = Box[%s].new(%s);" % (v, t.targ(0).render(), ex)], v
        if t.kind == "shared":
            s, ex = self.dec(t.inner, line, ind)
            return s + [p + "let %s = share(%s);" % (v, ex)], v
        if t.kind == "opt":
            n = self.fresh("null")
            out = [p + "var %s: %s = null;" % (v, t.render()),
                   p + "let %s = try d.try_none();" % n,
                   p + "if (!%s) {" % n]
            s, ex = self.dec(t.inner, line, ind + 4)
            out += s + [p + "    %s = %s;" % (v, ex), p + "}"]
            return out, v
        if t.kind == "tuple":
            out = [p + "try d.begin_seq();"]
            parts = []
            for el in t.elems:
                out.append(p + "if (!(try d.next_element())) { fail d.error(.OutOfRange, null); }")
                s, ex = self.dec(el, line, ind)
                out += s
                parts.append(ex)
            out.append(p + "if (try d.next_element()) { fail d.error(.OutOfRange, null); }")
            out.append(p + "let %s = (%s);" % (v, ", ".join(parts)))
            return out, v
        self.err(line, "Decode: no codec for %s" % t.render())


# ---------------------------------------------------------------- attributes

def check_attrs(path, owner, attrs, allowed, line):
    lines = attrs.get("@lines", {})
    for name, args in attrs.items():
        if name == "@lines":
            continue
        l = lines.get(name, line)
        if name not in KNOWN_ATTRS:
            continue
        if name in ("key", "tag"):
            if len(args) != 1 or not args[0].startswith('"'):
                raise DeriveError("%s:%d: @%s takes one string literal" % (path, l, name))
        elif name == "alias":
            if not args or not all(a.startswith('"') for a in args):
                raise DeriveError("%s:%d: @alias takes string literals" % (path, l))
        elif name in ("skip", "positional", "bytes"):
            if args:
                raise DeriveError("%s:%d: @%s takes no argument" % (path, l, name))
        if name in ("key", "alias", "skip", "positional", "bytes", "tag") and name not in allowed:
            raise DeriveError("%s:%d: @%s does not apply to %s" % (path, l, name, owner))


def encoded_fields(path, fields, extra_names=(), owner=""):
    seen = {}
    for nm in extra_names:
        seen[nm] = "the @tag name"
    for fl in fields:
        check_attrs(path, "a field", fl.attrs, {"key", "alias", "skip", "positional", "bytes"}, fl.line)
        if "skip" in fl.attrs:
            if fl.default is None:
                raise DeriveError("%s:%d: @skip field '%s' needs a default" % (path, fl.line, fl.name))
            continue
        if "bytes" in fl.attrs:
            t = fl.ty
            if not (t.coll() == "List" and t.targ(0).kind == "named" and t.targ(0).name == "u8"):
                raise DeriveError("%s:%d: @bytes applies to a List[u8] field" % (path, fl.line))
        for nm in [str_value(fl.key())] + [str_value(a) for a in fl.aliases()]:
            if nm in seen:
                raise DeriveError("%s:%d: encoded name '%s' of %s is used twice%s" % (path, fl.line, nm, owner, ""))
            seen[nm] = fl.name
    return [fl for fl in fields if "skip" not in fl.attrs]


# ---------------------------------------------------------------- per declaration

class DeclGen:
    def __init__(self, g, d, skip):
        self.g, self.d, self.skip = g, d, skip
        self.out = []

    def emit(self, lines):
        self.out.extend(lines)
        self.out.append("")

    def pub(self):
        return "pub " if self.d.pub else ""

    def head(self, mods, name, params, result):
        return "%s%sfn %s.%s(%s)%s {" % (self.pub(), mods, self.d.prefix(), name, params,
                                         " " + result if result else "")

    def codec_head(self, name, result):
        encode = name == "encode"
        param = self.g.encoder_param if encode else self.g.decoder_param
        bound = self.g.q("encoding", "Encoder" if encode else "Decoder")
        args = "self, e: mut " + param if encode else "d: mut " + param
        return self.head("", "%s[%s: %s]" % (name, param, bound), args, result)

    def upper(self):
        return "DERIVE_" + snake(self.d.name).upper()

    def run(self):
        d = self.d
        self.g.plain_params = {n for n, c in d.params
                               if c and "Plain" in re.split(r"[\s+]+", c)}
        meth = {"Eq": "eq", "Ord": "cmp", "Hash": "hash", "Clone": "clone",
                "Format": "format", "Encode": "encode", "Decode": "decode"}
        want = [i for i in DERIVABLE if i in d.ifaces and meth[i] not in self.skip]
        if d.kind == "distinct":
            for i in want:
                getattr(self, "distinct_" + i.lower())()
            return
        if ("Encode" in want or "Decode" in want):
            self.schemas()
        for i in want:
            self.g.tmp = 0
            getattr(self, ("struct_" if d.kind == "struct" else "enum_") + i.lower())()

    # ---- distinct types

    def under(self):
        u = self.d.distinct
        if u.kind != "named":
            self.g.err(self.d.line, "a distinct type is derived only over a named type, not %s" % u.render())
        return u.render()

    def distinct_eq(self):
        u = self.under()
        self.emit([self.head("pure ", "eq", "self, other: %s" % self.d.self_type(), "bool"),
                   "    return (self as %s).eq(other as %s);" % (u, u), "}"])

    def distinct_ord(self):
        u = self.under()
        self.emit([self.head("pure ", "cmp", "self, other: %s" % self.d.self_type(), "Ordering"),
                   "    return (self as %s).cmp(other as %s);" % (u, u), "}"])

    def distinct_hash(self):
        u = self.under()
        body = ("    h.write((self as %s).to_le_bytes());" % u) if u in FLOATS else \
               ("    (self as %s).hash(mut h);" % u)
        self.emit([self.head("hermetic ", "hash", "self, h: mut %s" % self.g.q("hash", "Hasher"), ""),
                   body, "}"])

    def distinct_clone(self):
        u = self.under()
        self.emit([self.head("pure ", "clone", "self", self.d.self_type()),
                   "    return (self as %s).clone() as %s;" % (u, self.d.self_type()), "}"])

    def distinct_format(self):
        u = self.under()
        self.emit([self.head("", "format", "self, f: mut Formatter", ""),
                   "    (self as %s).format(mut f);" % u, "}"])

    def distinct_encode(self):
        u = self.under()
        g = self.g
        self.emit([self.codec_head("encode",
                             "void ! %s" % g.q("encoding", "EncodeError")),
                   "    try (self as %s).encode[%s](mut e);" % (u, g.encoder_param), "}"])

    def distinct_decode(self):
        u = self.under()
        g = self.g
        self.emit([self.codec_head("decode",
                             "%s ! %s" % (self.d.self_type(), g.q("encoding", "DecodeError"))),
                   "    let f_v = try %s.decode[%s](mut d);" % (u, g.decoder_param),
                   "    return f_v as %s;" % self.d.self_type(), "}"])

    # ---- schemas

    def record_expr(self, name_lit, doc, fields, fn_name):
        g = self.g
        plain = not doc and all(not fl.doc and not fl.aliases() and "positional" not in fl.attrs
                                and fl.default is None and fl.ty.kind != "opt" for fl in fields)
        if plain:
            names = ", ".join(fl.key() for fl in fields)
            arr = "[_]str{ %s }" % names if fields else "[_]str{}"
            return "%s(%s, %s)" % (g.q("encoding", "build_record"), name_lit, arr)
        fi = g.q("encoding", "FieldInfo")
        lines = ["fn %s() List[%s] {" % (fn_name, fi),
                 "    var out = List[%s].new();" % fi]
        for fl in fields:
            if fl.aliases():
                al = "%s([_]str{ %s })" % (g.q("seq", "from[str]"), ", ".join(fl.aliases()))
            else:
                al = "List[str].new()"
            lines.append("    out.push(%s{ name = %s, aliases = %s, doc = %s, optional = %s, "
                         "has_default = %s, positional = %s });" % (
                             fi, fl.key(), al, quote(fl.doc), "true" if fl.ty.kind == "opt" else "false",
                             "true" if fl.default is not None else "false",
                             "true" if "positional" in fl.attrs else "false"))
        lines += ["    return out;", "}"]
        self.emit(lines)
        return "%s(%s, %s, %s())" % (g.q("encoding", "build_record_with"), name_lit, quote(doc), fn_name)

    def schemas(self):
        d, g = self.d, self.g
        p = g.path
        check_attrs(p, "a type", d.attrs, {"tag"}, d.line)
        rec = g.q("encoding", "Record")
        if d.kind == "struct":
            if "tag" in d.attrs:
                g.err(d.line, "@tag applies to enums")
            self.efields = encoded_fields(p, d.fields, owner=d.name)
            expr = self.record_expr(quote(d.name), d.doc, self.efields, "derive_%s_fields" % snake(d.name))
            self.emit(["once let %s: %s = %s;" % (self.upper(), rec, expr)])
            return
        tag = [str_value(d.attrs["tag"][0])] if "tag" in d.attrs else []
        seen = {}
        self.vfields = {}
        for v in d.variants:
            check_attrs(p, "a variant", v.attrs, {"key", "alias"}, v.line)
            for nm in [str_value(v.key())] + [str_value(a) for a in v.attrs.get("alias", [])]:
                if nm in seen:
                    g.err(v.line, "encoded variant name '%s' is used twice" % nm)
                seen[nm] = v.name
            if v.kind == "payload":
                ef = encoded_fields(p, v.fields, tag, "%s.%s" % (d.name, v.name))
                self.vfields[v.name] = ef
                expr = self.record_expr(quote(v.name), v.doc, ef,
                                        "derive_%s_%s_fields" % (snake(d.name), snake(v.name)))
                self.emit(["once let %s_%s: %s = %s;" % (self.upper(), snake(v.name).upper(), rec, expr)])
        vi = g.q("encoding", "VariantInfo")
        fn_name = "derive_%s_variants" % snake(d.name)
        lines = ["fn %s() List[%s] {" % (fn_name, vi), "    var out = List[%s].new();" % vi]
        for v in d.variants:
            al = v.attrs.get("alias", [])
            als = "%s([_]str{ %s })" % (g.q("seq", "from[str]"), ", ".join(al)) if al else "List[str].new()"
            payload = "%s_%s" % (self.upper(), snake(v.name).upper()) if v.kind == "payload" else "null"
            lines.append("    out.push(%s{ name = %s, aliases = %s, doc = %s, payload = %s, value = %s });" % (
                vi, v.key(), als, quote(v.doc), payload, "true" if v.kind == "value" else "false"))
        lines += ["    return move out;", "}"]
        self.emit(lines)
        tag_lit = d.attrs["tag"][0] if "tag" in d.attrs else "null"
        self.emit(["once let %s: %s = %s(%s, %s, %s, %s());" % (
            self.upper(), g.q("encoding", "Variants"), g.q("encoding", "build_variants"),
            quote(d.name), quote(d.doc), tag_lit, fn_name)])

    # ---- structs

    def struct_eq(self):
        lines = [self.head("pure ", "eq", "self, other: %s" % self.d.self_type(), "bool")]
        for fl in self.d.fields:
            lines += self.g.eq_steps(fl.ty, "self." + fl.name, "other." + fl.name, fl.line, 4)
        lines += ["    return true;", "}"]
        self.emit(lines)

    def struct_ord(self):
        lines = [self.head("pure ", "cmp", "self, other: %s" % self.d.self_type(), "Ordering")]
        for fl in self.d.fields:
            lines += self.g.cmp_steps(fl.ty, "self." + fl.name, "other." + fl.name, fl.line, 4)
        lines += ["    return .Equal;", "}"]
        self.emit(lines)

    def struct_hash(self):
        lines = [self.head("hermetic ", "hash", "self, h: mut %s" % self.g.q("hash", "Hasher"), "")]
        for fl in self.d.fields:
            lines += self.g.hash_steps(fl.ty, "self." + fl.name, fl.line, 4)
        lines.append("}")
        self.emit(lines)

    def clone_literal(self, fields, base, ind):
        out, inits = [], []
        for fl in fields:
            s, ex = self.g.clone_of(fl.ty, "%s.%s" % (base, fl.name), fl.line, ind)
            out += s
            inits.append("%s = %s" % (fl.name, ex))
        return out, inits

    def struct_clone(self):
        lines = [self.head("pure ", "clone", "self", self.d.self_type())]
        s, inits = self.clone_literal(self.d.fields, "self", 4)
        lines += s
        lines.append("    return %s{ %s };" % (self.d.self_type(), ", ".join(inits)) if inits
                     else "    return %s{};" % self.d.self_type())
        lines.append("}")
        self.emit(lines)

    def struct_format(self):
        lines = [self.head("", "format", "self, f: mut Formatter", "")]
        lines += self.g.fmt_fields(self.d.name, self.d.fields, "self", 4)
        lines.append("}")
        self.emit(lines)

    def enc_record(self, schema, fields, base, ind, sink=None, writer_body=None):
        p = " " * ind
        out = [p + "try e.begin_record(%s);" % schema] if sink is None else []
        g = self.g
        field_type = g.q("encoding", "RecordField")
        field_at = g.q("encoding", "record_field_at")
        error = g.q("encoding", "EncodeError")
        for i, fl in enumerate(fields):
            key = "%s_FIELD_%d" % (schema, i)
            self.emit(["once let %s: %s = %s(%s, %d);" % (key, field_type, field_at, schema, i)])
            ty = fl.ty.render()
            as_bytes = "bytes" in fl.attrs
            scalar = {"i64": "int", "bool": "bool", "str": "string"}
            field_op = scalar.get(ty) if fl.ty.kind == "named" else None
            if fl.ty.coll() == "List" and fl.ty.targ(0).render() == "str":
                field_op = "strings"
            if sink and field_op and not as_bytes:
                out.append(p + "try %s.field_%s(mut e, mut r, %s, %s.%s);" % (sink, field_op, key, base, fl.name))
                if writer_body is not None:
                    writer_body.append(p + "try writer.field_%s(%s.%s);" % (field_op, base, fl.name))
                continue
            if g.simple(fl.ty) and not as_bytes:
                g.check_kind(fl.ty, fl.line, "Encode")
                writer = g.q("encoding", "EncodeField[%s]" % ty)
            else:
                name = "%s_writer" % key.lower()
                d = self.d
                self.emit(["struct %s%s {}" % (name, d.generic_params())])
                writer = name + d.self_type()[len(d.name):]
                prefix = name + d.prefix()[len(d.name):]
                self.emit(["fn %s.write_field[%s: %s](value: %s, e: mut %s) void ! %s {" % (
                    prefix, g.encoder_param, g.q("encoding", "Encoder"), ty, g.encoder_param, error),
                    *g.enc_steps(fl.ty, "value", fl.line, 4, as_bytes), "}"])
            if sink:
                out.append(p + "try %s.field[%s, %s](mut e, mut r, %s, %s.%s);" % (sink, ty, writer, key, base, fl.name))
                if writer_body is not None:
                    t = fl.ty
                    if (not as_bytes and g.simple(t) and t.name in g.record_layouts
                            and all(t.name != n for n, _ in self.d.params)):
                        child = "DERIVE_" + snake(t.name).upper()
                        layout = child.lower() + "_layout" + ty[len(t.name):]
                        writer_body.append(p + "try writer.field_record[%s, %s](%s, %s.%s);" % (
                            ty, layout, child, base, fl.name))
                    else:
                        writer_body.append(p + "try writer.field[%s, %s](%s.%s);" % (ty, writer, base, fl.name))
            else:
                out.append(p + "try e.record_field[%s, %s](%s, %s.%s);" % (ty, writer, key, base, fl.name))
        if sink is None:
            out.append(p + "try e.end_record();")
        return out

    def struct_encode(self):
        d = self.d
        g = self.g
        lines = [self.codec_head("encode",
                           "void ! %s" % g.q("encoding", "EncodeError"))]
        name = self.upper().lower() + "_layout"
        args = d.self_type()[len(d.name):]
        declaration = name + d.generic_params()
        prefix = name + d.prefix()[len(d.name):]
        layout = g.q("encoding", "RecordLayout")
        sink = g.q("encoding", "RecordSink")
        record_writer = g.q("encoding", "RecordWriter")
        error = g.q("encoding", "EncodeError")
        ctx = g.encoder_param
        state = g.record_state_param
        writer = g.record_sink_param
        writer_body = []
        fields = self.enc_record(self.upper(), self.efields, "value", 4, sink=writer, writer_body=writer_body)
        # The event visitor keeps the general field codec; the writer may use a known child layout.
        self.emit(["struct %s: %s[%s] {}" % (declaration, layout, d.self_type()),
                   "fn %s.visit_writer[scoped %s: %s](value: %s, writer: mut %s) void ! %s {" % (
                       prefix, writer, record_writer, d.self_type(), writer, error),
                   *writer_body, "}", "",
                   "fn %s.visit_fields[%s, %s, %s: %s[%s, %s]](value: %s, e: mut %s, r: mut %s) void ! %s {" % (
                       prefix, ctx, state, writer, sink, ctx, state, d.self_type(), ctx, state, error),
                   *fields, "}"])
        lines += ["    try e.record_layout[%s, %s](%s, self);" % (d.self_type(), name + args, self.upper())]
        lines.append("}")
        self.emit(lines)

    def dec_record(self, schema, all_fields, efields, ind):
        """Statements reading a record; returns (statements, initializers)."""
        g = self.g
        p = " " * ind
        out = []
        for fl in efields:
            ty = fl.ty.inner if fl.ty.kind == "opt" else fl.ty
            out.append(p + "var fo_%s: ?%s = null;" % (fl.name, ty.render()))
            if fl.ty.kind == "opt" and fl.default is not None:
                out.append(p + "var fs_%s = false;" % fl.name)
        out.append(p + "try d.begin_record(%s);" % schema)
        out.append(p + "while (true) {")
        out.append(p + "    let f_next = try d.next_field();")
        if efields:
            out.append(p + "    match (f_next ?? break) {")
            for i, fl in enumerate(efields):
                out.append(p + "        %d => {" % i)
                steps, expr = g.dec(fl.ty, fl.line, ind + 12, "bytes" in fl.attrs)
                out += steps
                out.append(p + "            fo_%s = %s;" % (fl.name, expr))
                if fl.ty.kind == "opt" and fl.default is not None:
                    out.append(p + "            fs_%s = true;" % fl.name)
                out.append(p + "        },")
            out += [p + "        _ => try d.skip(),", p + "    }"]
        else:
            out += [p + "    if (f_next == null) { break; }", p + "    try d.skip();"]
        out.append(p + "}")
        inits = []
        for fl in all_fields:
            if "skip" in fl.attrs:
                inits.append("%s = %s" % (fl.name, fl.default))
                continue
            v = "fv_" + fl.name
            if fl.ty.kind == "opt":
                if fl.default is not None:
                    out.append(p + "let %s: %s = if (fs_%s) fo_%s else %s;" % (
                        v, fl.ty.render(), fl.name, fl.name, fl.default))
                else:
                    v = "fo_" + fl.name
            elif fl.default is not None:
                out.append(p + "let %s: %s = fo_%s ?? %s;" % (v, fl.ty.render(), fl.name, fl.default))
            else:
                out.append(p + "let %s = fo_%s ?? fail d.error(.MissingField, %s);" % (v, fl.name, fl.key()))
            inits.append("%s = %s" % (fl.name, v))
        return out, inits

    def struct_decode(self):
        g = self.g
        lines = [self.codec_head("decode",
                           "%s ! %s" % (self.d.self_type(), g.q("encoding", "DecodeError")))]
        s, inits = self.dec_record(self.upper(), self.d.fields, self.efields, 4)
        lines += s
        lines.append("    return %s{ %s };" % (self.d.self_type(), ", ".join(inits)) if inits
                     else "    return %s{};" % self.d.self_type())
        lines.append("}")
        self.emit(lines)

    # ---- enums

    def pat(self, v, bind):
        if v.kind == "unit":
            return v.name
        if v.kind == "payload" and bind != "_" and not v.fields:
            return "%s(_)" % v.name
        return "%s(%s)" % (v.name, bind)

    def optional_arm(self, lines, v, op, index=None):
        # A(name) unwraps one optional layer; it never matches A(null).
        if v.kind != "value" or v.value.kind != "opt":
            return False
        empty = self.pat(v, "null")
        lines.append(f"        {empty} => {{")
        if op in ("Eq", "Ord"):
            same, other = ("true", "false") if op == "Eq" else (".Equal", ".Less")
            lines += [f"            if let ({empty} = other) {{ return {same}; }}",
                      f"            return {other};"]
        elif op == "Hash":
            lines += [f"            h.write_u64({index});", "            h.write_u64(0);"]
        elif op == "Clone":
            lines.append(f"            return .{empty};")
        elif op == "Format":
            lines.append(f"            f.write({quote(empty)});")
        elif op == "Encode":
            lines += [f"            try e.variant({self.upper()}, {index});", "            try e.none();"]
        lines.append("        },")
        return True

    def enum_eq(self):
        d = self.d
        lines = [self.head("pure ", "eq", "self, other: %s" % d.self_type(), "bool")]
        if d.unit_only():
            lines += ["    return self == other;", "}"]
            self.emit(lines)
            return
        lines.append("    match (self) {")
        for v in d.variants:
            optional = self.optional_arm(lines, v, "Eq")
            if v.kind == "unit":
                lines.append("        %s => return other is .%s," % (v.name, v.name))
                continue
            used = v.kind == "value" or bool(v.fields)
            lines.append("        %s => {" % self.pat(v, "f_a" if used else "_"))
            lines.append("            if let (%s = other) {" % self.pat(v, "f_b" if used else "_"))
            if v.kind == "value":
                lines += self.g.eq_steps(v.value.inner if optional else v.value, "f_a", "f_b", v.line, 16)
            else:
                for fl in v.fields:
                    lines += self.g.eq_steps(fl.ty, "f_a." + fl.name, "f_b." + fl.name, fl.line, 16)
            lines += ["                return true;", "            }", "            return false;", "        },"]
        lines += ["    }", "}"]
        self.emit(lines)

    def enum_ord(self):
        d = self.d
        if d.underlying:
            # A C-style enum orders by its values, as its integers do.
            self.emit([self.head("pure ", "cmp", "self, other: %s" % d.self_type(), "Ordering"),
                       "    return (self as %s).cmp(other as %s);" % (d.underlying, d.underlying), "}"])
            return
        idx = "derive_%s_index" % snake(d.name)
        targs = "[%s]" % ", ".join(n for n, _ in d.params) if d.params else ""
        ilines = ["pure fn %s%s(v: %s) usize {" % (idx, d.generic_params(), d.self_type()),
                  "    return match (v) {"]
        for i, v in enumerate(d.variants):
            ilines.append("        %s => %d," % (self.pat(v, "_"), i))
        ilines += ["    };", "}"]
        self.emit(ilines)
        lines = [self.head("pure ", "cmp", "self, other: %s" % d.self_type(), "Ordering"),
                 "    let f_ia = %s%s(self);" % (idx, targs),
                 "    let f_ib = %s%s(other);" % (idx, targs),
                 "    if (f_ia != f_ib) { return f_ia.cmp(f_ib); }"]
        if not all(v.kind == "unit" or (v.kind == "payload" and not v.fields) for v in d.variants):
            lines.append("    match (self) {")
            for v in d.variants:
                optional = self.optional_arm(lines, v, "Ord")
                if v.kind == "unit" or (v.kind == "payload" and not v.fields):
                    lines.append("        %s => return .Equal," % self.pat(v, "_"))
                    continue
                lines.append("        %s => {" % self.pat(v, "f_a"))
                lines.append("            if let (%s = other) {" % self.pat(v, "f_b"))
                if v.kind == "value":
                    lines += self.g.cmp_steps(v.value.inner if optional else v.value, "f_a", "f_b", v.line, 16)
                else:
                    for fl in v.fields:
                        lines += self.g.cmp_steps(fl.ty, "f_a." + fl.name, "f_b." + fl.name, fl.line, 16)
                if optional:
                    lines.append("                return .Equal;")
                lines += ["            }", "            return .Greater;" if optional else "            return .Equal;", "        },"]
            lines.append("    }")
        else:
            lines.append("    return .Equal;")
        lines.append("}")
        self.emit(lines)

    def enum_hash(self):
        d = self.d
        if d.underlying:
            self.emit([self.head("hermetic ", "hash", "self, h: mut %s" % self.g.q("hash", "Hasher"), ""),
                       "    (self as %s).hash(mut h);" % d.underlying, "}"])
            return
        lines = [self.head("hermetic ", "hash", "self, h: mut %s" % self.g.q("hash", "Hasher"), ""),
                 "    match (self) {"]
        for i, v in enumerate(d.variants):
            optional = self.optional_arm(lines, v, "Hash", i)
            if v.kind == "unit" or (v.kind == "payload" and not v.fields):
                lines.append("        %s => h.write_u64(%d)," % (self.pat(v, "_"), i))
                continue
            lines += ["        %s => {" % self.pat(v, "f_a"), "            h.write_u64(%d);" % i]
            if optional:
                lines.append("            h.write_u64(1);")
            if v.kind == "value":
                lines += self.g.hash_steps(v.value.inner if optional else v.value, "f_a", v.line, 12)
            else:
                for fl in v.fields:
                    lines += self.g.hash_steps(fl.ty, "f_a." + fl.name, fl.line, 12)
            lines.append("        },")
        lines += ["    }", "}"]
        self.emit(lines)

    def enum_clone(self):
        d = self.d
        lines = [self.head("pure ", "clone", "self", d.self_type())]
        if d.unit_only():
            lines += ["    return self;", "}"]
            self.emit(lines)
            return
        lines.append("    match (self) {")
        for v in d.variants:
            optional = self.optional_arm(lines, v, "Clone")
            if v.kind == "unit":
                lines.append("        %s => return .%s," % (v.name, v.name))
            elif v.kind == "payload" and not v.fields:
                lines.append("        %s => return .%s{}," % (self.pat(v, "_"), v.name))
            elif v.kind == "value":
                s, ex = self.g.clone_of(v.value.inner if optional else v.value, "f_a", v.line, 12)
                lines += ["        %s => {" % self.pat(v, "f_a")] + s + \
                         ["            return .%s(%s);" % (v.name, ex), "        },"]
            else:
                s, inits = self.clone_literal(v.fields, "f_a", 12)
                lines += ["        %s => {" % self.pat(v, "f_a")] + s + \
                         ["            return .%s{ %s };" % (v.name, ", ".join(inits)), "        },"]
        lines += ["    }", "}"]
        self.emit(lines)

    def enum_format(self):
        d = self.d
        lines = [self.head("", "format", "self, f: mut Formatter", ""), "    match (self) {"]
        for v in d.variants:
            optional = self.optional_arm(lines, v, "Format")
            if v.kind == "unit":
                lines.append("        %s => f.write(%s)," % (v.name, quote(v.name)))
            elif v.kind == "payload" and not v.fields:
                lines.append("        %s => f.write(%s)," % (self.pat(v, "_"), quote(v.name + "{}")))
            elif v.kind == "value":
                lines += ["        %s => {" % self.pat(v, "f_a"),
                          "            f.write(%s);" % quote(v.name + "(")]
                lines += self.g.fmt_steps(v.value.inner if optional else v.value, "f_a", v.line, 12)
                lines += ['            f.write(")");', "        },"]
            else:
                lines.append("        %s => {" % self.pat(v, "f_a"))
                lines += self.g.fmt_fields(v.name, v.fields, "f_a", 12)
                lines.append("        },")
        lines += ["    }", "}"]
        self.emit(lines)

    def enum_encode(self):
        d, g = self.d, self.g
        lines = [self.codec_head("encode",
                           "void ! %s" % g.q("encoding", "EncodeError")),
                 "    match (self) {"]
        for i, v in enumerate(d.variants):
            optional = self.optional_arm(lines, v, "Encode", i)
            if v.kind == "unit":
                lines.append("        %s => try e.variant(%s, %d)," % (v.name, self.upper(), i))
                continue
            ef = self.vfields.get(v.name, [])
            used = v.kind == "value" or bool(ef)
            lines += ["        %s => {" % self.pat(v, "f_a" if used else "_"),
                      "            try e.variant(%s, %d);" % (self.upper(), i)]
            if v.kind == "value":
                lines += g.enc_steps(v.value.inner if optional else v.value, "f_a", v.line, 12)
            else:
                lines += self.enc_record("%s_%s" % (self.upper(), snake(v.name).upper()), ef, "f_a", 12)
            lines.append("        },")
        lines += ["    }", "    try e.end_variant();", "}"]
        self.emit(lines)

    def enum_decode(self):
        d, g = self.d, self.g
        lines = [self.codec_head("decode",
                           "%s ! %s" % (d.self_type(), g.q("encoding", "DecodeError"))),
                 "    let f_index = try d.variant(%s);" % self.upper()]
        for i, v in enumerate(d.variants):
            lines.append("    if (f_index == %d) {" % i)
            if v.kind == "unit":
                lines += ["        try d.end_variant();", "        return .%s;" % v.name]
            elif v.kind == "value":
                s, ex = g.dec(v.value, v.line, 8)
                lines += s + ["        try d.end_variant();", "        return .%s(%s);" % (v.name, ex)]
            else:
                s, inits = self.dec_record("%s_%s" % (self.upper(), snake(v.name).upper()),
                                           v.fields, self.vfields[v.name], 8)
                lines += s + ["        try d.end_variant();",
                              "        return .%s{ %s };" % (v.name, ", ".join(inits)) if inits
                              else "        return .%s{};" % v.name]
            lines.append("    }")
        lines += ["    fail d.error(.UnknownVariant, null);", "}"]
        self.emit(lines)


# ---------------------------------------------------------------- files

def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def module_path(path):
    parts = os.path.abspath(path).split(os.sep)
    if "lib" in parts:
        i = len(parts) - 1 - parts[::-1].index("lib")
        rest = parts[i + 1:-1]
        if rest and rest[0] == "std":
            return "/".join(rest)
    return None


def after_type_args(src, j):
    """Skip one optional balanced type-argument list and surrounding space."""
    while j < len(src) and src[j].isspace():
        j += 1
    if j < len(src) and src[j] == "[":
        depth = 1
        j += 1
        while j < len(src) and depth:
            depth += (src[j] == "[") - (src[j] == "]")
            j += 1
    while j < len(src) and src[j].isspace():
        j += 1
    return j


def hand_written(directory, exclude):
    """(type, method) pairs declared in the module's other files."""
    found = set()
    for n in sorted(os.listdir(directory)):
        if not n.endswith(".bhop") or n.endswith("_derived.bhop"):
            continue
        src = read(os.path.join(directory, n))
        for m in re.finditer(r"\bfn\s+([A-Za-z_][A-Za-z0-9_]*)", src):
            name = m.group(1)
            j = after_type_args(src, m.end())
            mm = re.match(r"\.\s*([A-Za-z_][A-Za-z0-9_]*)", src[j:])
            if mm:
                end = after_type_args(src, j + mm.end())
                if end < len(src) and src[end] == "(":
                    found.add((name, mm.group(1)))
    return found


def parse_imports(src):
    out = []
    for m in re.finditer(r'^\s*import\s+"([^"]+)"\s*(?:as\s+([A-Za-z_][A-Za-z0-9_]*))?\s*;', src, re.M):
        path, alias = m.group(1), m.group(2)
        out.append((alias or path.rsplit("/", 1)[-1], m.group(0).strip(), path))
    return out


def generate(path):
    src = read(path)
    p = Parser(src, path)
    decls = p.parse()
    directory = os.path.dirname(os.path.abspath(path))
    hand = hand_written(directory, path)
    imports = parse_imports(src)
    g = Gen(path, module_path(path), imports, p.unions, set(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", src)))
    # Use only layouts emitted in this generation pass. A type from another
    # source file or a struct with a handwritten encode has no such guarantee.
    g.record_layouts = {d.name for d in decls if d.kind == "struct" and "Encode" in d.ifaces
                        and (d.name, "encode") not in hand}
    body = []
    meth = {"Eq": "eq", "Ord": "cmp", "Hash": "hash", "Clone": "clone",
            "Format": "format", "Encode": "encode", "Decode": "decode"}
    for d in decls:
        if not any(i in DERIVABLE for i in d.ifaces):
            continue
        skip = {m for (t, m) in hand if t == d.name}
        dg = DeclGen(g, d, skip)
        dg.run()
        body += dg.out
    if not body:
        return None
    text = "\n".join(body).rstrip() + "\n"
    imp = []
    std_order = ["std/encoding", "std/fmt", "std/hash", "std/maps", "std/seq"]
    for s in std_order:
        if s in g.used:
            imp.append('import "%s";' % s)
    for bind, line, ipath in imports:
        if ipath in std_order:
            continue
        if re.search(r"\b%s\." % re.escape(bind), text):
            imp.append(line)
    rel = os.path.relpath(os.path.abspath(path), repo_root()).replace(os.sep, "/")
    stem = os.path.splitext(os.path.basename(path))[0]
    head = ("// Generated by tools/derive from %s.bhop. Do not edit: run python3 "
            "tools/derive/derive.py %s to regenerate.\n" % (stem, rel))
    return head + ("\n" + "\n".join(imp) + "\n" if imp else "") + "\n" + text


def repo_root():
    return os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def out_path(path):
    stem = os.path.splitext(os.path.basename(path))[0]
    return os.path.join(os.path.dirname(path), stem + "_derived.bhop")


def main(argv):
    check = "--check" in argv
    to_stdout = "--stdout" in argv
    files = [a for a in argv if not a.startswith("--")]
    if not files:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    status = 0
    for f in files:
        if f.endswith("_derived.bhop"):
            continue
        try:
            text = generate(f)
        except DeriveError as e:
            print(e, file=sys.stderr)
            status = 1
            continue
        o = out_path(f)
        if to_stdout:
            sys.stdout.write(text or "")
            continue
        old = read(o) if os.path.exists(o) else None
        if check:
            if old != text:
                print("derive: %s is out of date" % o, file=sys.stderr)
                status = 1
            continue
        if text is None:
            if old is not None:
                os.remove(o)
        elif old != text:
            with open(o, "w", encoding="utf-8") as fh:
                fh.write(text)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
