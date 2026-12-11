#!/usr/bin/env python3
"""Tests of tools/derive: python3 tools/derive/test_derive.py

Each testdata/<stem>.bhop with a <stem>_derived.bhop beside it is
regenerated and compared with that golden file, and both are parsed with
the grammar of spec/A-grammar.md. Each testdata/errors/<name>.bhop must
be rejected with the line and message listed in ERRORS.
"""

import io
import os
import shutil
import sys
import tempfile
import unittest
from contextlib import redirect_stderr

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
DATA = os.path.join(HERE, "testdata")
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tools", "grammar"))

import derive  # noqa: E402

ERRORS = {
    "bad_bytes": (2, "@bytes applies to a List[u8] field"),
    "bad_key": (2, "@key takes one string literal"),
    "bad_skip": (2, "@skip takes no argument"),
    "dup_alias": (3, "encoded name 'b'"),
    "dup_key": (3, "encoded name 'x'"),
    "dup_tag": (2, "encoded name 'kind'"),
    "dup_variant": (3, "encoded variant name 'A'"),
    "hash_set": (2, "a Set has no hash"),
    "ord_map": (2, "a Map has no order"),
    "raw_pointer": (2, "has no Encode"),
    "shared_fn": (2, "has no Encode"),
    "skip_no_default": (2, "needs a default"),
    "task": (2, "no codec"),
    "union_field": (4, "no codec"),
}


def inputs():
    for n in sorted(os.listdir(DATA)):
        if n.endswith(".bhop") and not n.endswith("_derived.bhop"):
            p = os.path.join(DATA, n)
            if os.path.exists(derive.out_path(p)):
                yield p


_TABLE = None


def parse(text):
    global _TABLE
    import check
    import parse_files
    if _TABLE is None:
        _TABLE = parse_files.table()
    actions, prods, reserved = _TABLE
    check.parse(text, actions, prods, reserved)


class Golden(unittest.TestCase):
    def test_goldens(self):
        found = list(inputs())
        self.assertTrue(found)
        for p in found:
            with self.subTest(input=os.path.basename(p)):
                want = derive.read(derive.out_path(p))
                got = derive.generate(os.path.relpath(p, ROOT))
                self.assertEqual(got, want, "regenerate with derive.py and review the diff")
                parse(got)
                parse(derive.read(p))

    def test_check_mode(self):
        for p in inputs():
            with redirect_stderr(io.StringIO()):
                self.assertEqual(derive.main([p, "--check"]), 0)


class Files(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.dir)

    def write(self, name, text):
        p = os.path.join(self.dir, name)
        with open(p, "w", encoding="utf-8") as f:
            f.write(text)
        return p

    def test_writes_then_removes_stale(self):
        p = self.write("a.bhop", "struct A: Eq { x: i32; }\n")
        self.assertEqual(derive.main([p]), 0)
        out = derive.out_path(p)
        self.assertTrue(os.path.exists(out))
        with redirect_stderr(io.StringIO()):
            self.assertEqual(derive.main([p, "--check"]), 0)
        self.write("a.bhop", "struct A { x: i32; }\n")
        with redirect_stderr(io.StringIO()):
            self.assertEqual(derive.main([p, "--check"]), 1)
        self.assertEqual(derive.main([p]), 0)
        self.assertFalse(os.path.exists(out))

    def test_hand_written_methods_are_skipped(self):
        p = self.write("a.bhop", "struct A: Eq, Format { x: i32; }\n")
        self.write("b.bhop", "fn A.format(self, f: mut Formatter) { f.write(\"A\"); }\n")
        text = derive.generate(p)
        self.assertIn("fn A.eq(", text)
        self.assertNotIn("fn A.format(", text)

    def test_only_known_generated_nested_records_use_direct_writer(self):
        p = self.write("a.bhop", """
struct Outer[T: Encode]: Encode { child: Child; custom: Custom; external: External; param: T; generic: Wrap[T]; }
struct Child: Encode { x: i64; }
struct Wrap[T: Encode]: Encode { x: T; }
struct Shadow[Child: Encode]: Encode { child: Child; }
struct Custom: Encode {}
""")
        self.write("b.bhop", """
struct External: Encode { x: i64; }
fn Custom.encode[E: encoding.Encoder](self, e: mut E) void ! encoding.EncodeError { try e.none(); }
""")
        text = derive.generate(p)
        self.assertIn("writer.field_record[Child, derive_child_layout](DERIVE_CHILD, value.child)", text)
        self.assertIn("S.field[Child, encoding.EncodeField[Child]]", text)
        self.assertIn("writer.field_record[Wrap[T], derive_wrap_layout[T]]", text)
        self.assertIn("writer.field[Child, encoding.EncodeField[Child]](value.child)", text)
        for ty in ("Custom", "External", "T"):
            self.assertIn("writer.field[%s, encoding.EncodeField[%s]]" % (ty, ty), text)
        parse(text)

    def test_composite_list_clone_uses_pure_constructor(self):
        p = self.write("a.bhop", "struct A: Clone { values: List[(str, str)]; }\n")
        text = derive.generate(p)
        self.assertIn("List[(str, str)].new()", text)
        self.assertNotIn("with_capacity", text)

    def test_codec_own_binders_avoid_prefix_capture(self):
        p = self.write("a.bhop", "struct Payload[E: Encode + Decode, D: Encode + Decode]: Encode, Decode { left: E; right: D; }\n")
        text = derive.generate(p)
        self.assertIn(".encode[E1: encoding.Encoder](self, e: mut E1)", text)
        self.assertIn("S.field[E, encoding.EncodeField[E]](mut e, mut r, DERIVE_PAYLOAD_FIELD_0, value.left)", text)
        self.assertIn(".decode[D1: encoding.Decoder](d: mut D1)", text)
        self.assertIn("E.decode[D1](mut d)", text)
        self.assertIn("D.decode[D1](mut d)", text)
        parse(text)

    def test_hand_written_generic_codec_is_skipped(self):
        p = self.write("a.bhop", "struct A[T: Encode]: Encode { value: T; }\n")
        self.write("b.bhop", "fn A[T: Encode].encode[E: Encoder](self, e: mut E) void ! EncodeError { try self.value.encode[E](mut e); }\n")
        self.assertIsNone(derive.generate(p))

    def test_std_module_names_unqualified(self):
        d = os.path.join(self.dir, "lib", "std", "math", "detail")
        os.makedirs(d)
        p = os.path.join(d, "v.bhop")
        with open(p, "w", encoding="utf-8") as f:
            f.write('import "std/math";\n\nstruct V: Hash, Encode { x: i32; }\n')
        self.assertEqual(derive.module_path(p), "std/math/detail")
        text = derive.generate(p)
        self.assertIn('import "std/hash";', text)
        self.assertIn('import "std/encoding";', text)
        self.assertNotIn('import "std/math";', text)
        e = os.path.join(self.dir, "lib", "std", "encoding")
        os.makedirs(e)
        q = os.path.join(e, "w.bhop")
        with open(q, "w", encoding="utf-8") as f:
            f.write("struct W: Encode { x: i32; }\n")
        text = derive.generate(q)
        self.assertNotIn("import", text.split("\n", 1)[1])
        self.assertIn("encode[E: Encoder](self, e: mut E) void ! EncodeError", text)
        self.assertIn("once let DERIVE_W: Record = build_record(", text)


class Errors(unittest.TestCase):
    def test_errors(self):
        d = os.path.join(DATA, "errors")
        names = sorted(n[:-4] for n in os.listdir(d) if n.endswith(".bhop"))
        self.assertEqual(names, sorted(ERRORS))
        for name in names:
            line, msg = ERRORS[name]
            with self.subTest(case=name):
                p = os.path.join(d, name + ".bhop")
                with self.assertRaises(derive.DeriveError) as cm:
                    derive.generate(p)
                text = str(cm.exception)
                self.assertTrue(text.startswith("%s:%d: " % (p, line)), text)
                self.assertIn(msg, text)
                err = io.StringIO()
                with redirect_stderr(err):
                    self.assertEqual(derive.main([p, "--stdout"]), 1)
                self.assertIn("%s:%d: " % (p, line), err.getvalue())


if __name__ == "__main__":
    unittest.main()
