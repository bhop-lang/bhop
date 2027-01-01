#!/usr/bin/env python3
"""Tests of native bhopc derive: python3 tools/derive/test_derive.py

Each testdata/<stem>.bhop with a <stem>_derived.bhop beside it is
regenerated and compared with that golden file, and both are parsed with
the grammar of spec/A-grammar.md. Each testdata/errors/<name>.bhop must
be rejected with the line and message listed in ERRORS.
"""

import subprocess
from pathlib import Path
import os
import shutil
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
DATA = os.path.join(HERE, "testdata")
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tools", "grammar"))

COMPILER = Path(os.environ.get('BHOPC', Path(ROOT, 'build/bhopc'))).resolve()


def invoke(*args):
    return subprocess.run([COMPILER, 'derive', *args], env=dict(os.environ, PATH=''),
                          capture_output=True, text=True, timeout=30)


def generate(src):
    result = invoke(src, '--stdout')
    if result.returncode:
        raise AssertionError(result.stderr)
    return result.stdout or None


def out_path(src):
    return os.path.splitext(src)[0] + '_derived.bhop'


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
            if os.path.exists(out_path(p)):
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
                want = Path(out_path(p)).read_text()
                got = generate(os.path.relpath(p, ROOT))
                self.assertEqual(got, want, "regenerate with bhopc derive and review the diff")
                parse(got)
                parse(Path(p).read_text())

    def test_check_mode(self):
        for p in inputs():
            self.assertEqual(invoke(p, "--check").returncode, 0)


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
        self.assertEqual(invoke(p).returncode, 0)
        out = out_path(p)
        self.assertTrue(os.path.exists(out))
        self.assertEqual(invoke(p, "--check").returncode, 0)
        self.write("a.bhop", "struct A { x: i32; }\n")
        self.assertEqual(invoke(p, "--check").returncode, 1)
        self.assertEqual(invoke(p).returncode, 0)
        self.assertFalse(os.path.exists(out))

    def test_hand_written_methods_are_skipped(self):
        p = self.write("a.bhop", "struct A: Eq, Format { x: i32; }\n")
        self.write("b.bhop", "fn A.format(self, f: mut Formatter) { f.write(\"A\"); }\n")
        text = generate(p)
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
        text = generate(p)
        self.assertIn("writer.field_record[Child, derive_child_layout](DERIVE_CHILD, value.child)", text)
        self.assertIn("S.field[Child, encoding.EncodeField[Child]]", text)
        self.assertIn("writer.field_record[Wrap[T], derive_wrap_layout[T]]", text)
        self.assertIn("writer.field[Child, encoding.EncodeField[Child]](value.child)", text)
        for ty in ("Custom", "External", "T"):
            self.assertIn("writer.field[%s, encoding.EncodeField[%s]]" % (ty, ty), text)
        parse(text)

    def test_composite_list_clone_uses_pure_constructor(self):
        p = self.write("a.bhop", "struct A: Clone { values: List[(str, str)]; }\n")
        text = generate(p)
        self.assertIn("List[(str, str)].new()", text)
        self.assertNotIn("with_capacity", text)

    def test_codec_own_binders_avoid_prefix_capture(self):
        p = self.write("a.bhop", "struct Payload[E: Encode + Decode, D: Encode + Decode]: Encode, Decode { left: E; right: D; }\n")
        text = generate(p)
        self.assertIn(".encode[E1: encoding.Encoder](self, e: mut E1)", text)
        self.assertIn("S.field[E, encoding.EncodeField[E]](mut e, mut r, DERIVE_PAYLOAD_FIELD_0, value.left)", text)
        self.assertIn(".decode[D1: encoding.Decoder](d: mut D1)", text)
        self.assertIn("E.decode[D1](mut d)", text)
        self.assertIn("D.decode[D1](mut d)", text)
        parse(text)

    def test_hand_written_generic_codec_is_skipped(self):
        p = self.write("a.bhop", "struct A[T: Encode]: Encode { value: T; }\n")
        self.write("b.bhop", "fn A[T: Encode].encode[E: Encoder](self, e: mut E) void ! EncodeError { try self.value.encode[E](mut e); }\n")
        self.assertIsNone(generate(p))

    def test_std_module_names_unqualified(self):
        d = os.path.join(self.dir, "lib", "std", "math", "detail")
        os.makedirs(d)
        p = os.path.join(d, "v.bhop")
        with open(p, "w", encoding="utf-8") as f:
            f.write('import "std/math";\n\nstruct V: Hash, Encode { x: i32; }\n')
        text = generate(p)
        self.assertIn('import "std/hash";', text)
        self.assertIn('import "std/encoding";', text)
        self.assertNotIn('import "std/math";', text)
        e = os.path.join(self.dir, "lib", "std", "encoding")
        os.makedirs(e)
        q = os.path.join(e, "w.bhop")
        with open(q, "w", encoding="utf-8") as f:
            f.write("struct W: Encode { x: i32; }\n")
        text = generate(q)
        self.assertNotIn("import", text.split("\n", 1)[1])
        self.assertIn("encode[E: Encoder](self, e: mut E) void ! EncodeError", text)
        self.assertIn("once let DERIVE_W: Record = build_record(", text)


class Command(unittest.TestCase):
    def test_errors(self):
        d = os.path.join(DATA, "errors")
        names = sorted(Path(n).stem for n in os.listdir(d) if n.endswith(".bhop"))
        self.assertEqual(names, sorted(ERRORS))
        for name in names:
            line, msg = ERRORS[name]
            with self.subTest(case=name):
                p = os.path.join(d, name + ".bhop")
                result = invoke(p, '--stdout')
                self.assertEqual(result.returncode, 1)
                self.assertFalse(result.stdout)
                self.assertTrue(result.stderr.startswith(f'{p}:{line}: '), result.stderr)
                self.assertIn(msg, result.stderr)

    def test_derived_program(self):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d, 'model.bhop')
            out = Path(d, 'model_derived.bhop')
            src.write_text('''import "pkg/json";
struct Item: Encode, Decode { id: u64; ids: List[u32]; name: ?str; }
struct Data: Encode, Decode { items: List[Item]; extra: ?u64 = 7; }
pub fn main() {
    let x = json.decode[Data](r#"{"items":[{"ids":[1,2],"id":18446744073709551615,"name":null}],"extra":null}"#, .{}) catch panic("decode");
    let y = json.encode[Data](x, .{ omit_null = true }) catch panic("encode");
    assert(y == r#"{"items":[{"id":18446744073709551615,"ids":[1,2]}]}"#);
}
''')
            text = generate(src)
            self.assertFalse(out.exists())
            self.assertIn('writer.field_uint(', text)
            self.assertIn('writer.field_records[', text)
            self.assertIn('writer.field_integers[', text)
            self.assertEqual(invoke(src, "--check").returncode, 1)
            self.assertEqual(invoke(src).returncode, 0)
            self.assertEqual(out.read_text(), text)
            self.assertEqual(invoke(src, out, "--check").returncode, 0)
            subprocess.run([COMPILER, 'run', d], check=True)
            src.write_text('struct Data {}\n')
            self.assertEqual(invoke(src, "--check").returncode, 1)
            self.assertEqual(invoke(src).returncode, 0)
            self.assertFalse(out.exists())

    def test_optional_variant(self):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d, 'model.bhop')
            src.write_text('''import "pkg/json";
import "std/fmt";
pub enum E: Eq, Ord, Hash, Clone, Format, Encode, Decode { A(?i64); B; }
fn check(x: E, text: str) {
    assert(x.eq(x.clone()));
    assert(x.cmp(x) == .Equal);
    let rendered = fmt.str("{}", x);
    assert(rendered == text);
    let encoded = json.encode[E](x, .{}) catch panic("encode");
    let y = json.decode[E](encoded, .{}) catch panic("decode");
    assert(x.eq(y));
}
pub fn main() {
    let a: E = .A(null);
    let b: E = .A(7);
    check(a, "A(null)");
    check(b, "A(7)");
    assert(!a.eq(b) && !b.eq(a) && !a.eq(.B));
    assert(a.cmp(b) == .Less && b.cmp(a) == .Greater && b.cmp(.B) == .Less);
}
''')
            for command in ([COMPILER, 'derive'], [sys.executable, Path(HERE, 'derive.py')]):
                with self.subTest(generator=command[0]):
                    subprocess.run([*command, src], check=True)
                    subprocess.run([COMPILER, 'run', d], check=True)
                    Path(d, 'model_derived.bhop').unlink()

    def test_decode_slots(self):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d, 'slots.bhop')
            src.write_text('''import "pkg/json";
struct Row: Decode {
    @key("key") @alias("old") id: u64;
    enabled: bool;
    text: str;
    items: ?List[u32];
    note: ?str = "default";
}
pub fn main() {
    let x = json.decode[Row](r#"{"key":0,"enabled":false,"text":"","items":[7]}"#, .{}) catch panic("ordered");
    assert(x.id == 0 && !x.enabled && x.text == "" && x.items![0] == 7 && x.note! == "default");
    let y = json.decode[Row](r#"{"note":null,"items":null,"text":"abc","old":7,"enabled":true}"#, .{}) catch panic("fallback");
    assert(y.id == 7 && y.enabled && y.items == null && y.note == null);
    _ = json.decode[Row](r#"{"items":[1,2],"text":"abc"}"#, .{}) catch (e) {
        assert(e.kind() == .MissingField && e.detail()! == "key");
        return;
    };
    panic("missing field accepted");
}
''')
            self.assertEqual(invoke(src).returncode, 0)
            subprocess.run([COMPILER, 'run', '--opt=3', d], check=True)
            text = Path(out_path(src)).read_text()
            self.assertNotIn('var fo_id: ?u64', text)
            self.assertNotIn('var f_t', text)

    def test_decode_mask_boundary(self):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d, 'wide.bhop')
            fields = ''.join(f'v{i}: u32;\n' for i in range(65))
            data = ','.join(f'"v{i}":{i}' for i in range(65))
            src.write_text('''import "pkg/json";
struct Wide: Decode {
    @skip cache: bool = false;
''' + fields + '''}
pub fn main() {
    let x = json.decode[Wide](r#"{''' + data + '''}"#, .{}) catch panic("wide");
    assert(!x.cache && x.v0 == 0 && x.v63 == 63 && x.v64 == 64);
    _ = json.decode[Wide](r#"{''' + data.rsplit(',', 1)[0] + '''}"#, .{}) catch (e) {
        assert(e.kind() == .MissingField && e.detail()! == "v64");
        return;
    };
    panic("aliased presence bit");
}
''')
            self.assertEqual(invoke(src).returncode, 0)
            subprocess.run([COMPILER, 'run', '--opt=3', d], check=True)

    def test_native_methods_and_options(self):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d, 'types.bhop')
            src.write_text('''import "pkg/json";
import "std/hash";
struct Point: Eq, Ord, Clone, Hash, Format, Encode, Decode { x: i32; y: i32; }
enum Shape: Eq, Ord, Clone, Hash, Format, Encode, Decode { Origin; Dot(Point); Rect { size: Point; } }
struct Data: Encode, Decode { note: ?str; points: List[Point]; scale: ?f32; }
pub fn main() {
    let x = Shape.Dot(Point{ x = 1, y = 2 });
    let y = x.clone();
    assert(y.eq(x) && y.cmp(x) == .Equal);
    var h = hash.Hasher.new();
    x.hash(mut h);
    let s = json.encode[Shape](x, .{}) catch panic("encode");
    let z = json.decode[Shape](s, .{}) catch panic("decode");
    assert(z.eq(y));
    let data = json.decode[Data](r#"{"scale":1.25,"points":[{"y":2,"x":1}]}"#, .{}) catch panic("data");
    let result = json.encode[Data](data, .{ omit_null = true, max_depth = 3 }) catch panic("depth");
    assert(result == r#"{"points":[{"x":1,"y":2}],"scale":1.25}"#);
    _ = json.encode[Data](data, .{ max_depth = 2 }) catch (err) { assert(err.kind() == .TooDeep); return; };
    panic("nested record did not count toward depth limit");
}
''')
            result = invoke(src)
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([COMPILER, 'run', '--opt=3', d], check=True)

    def test_refuses_unmarked_output(self):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d, 'model.bhop')
            src.write_text('struct A: Eq { x: i32; }')
            target = Path(out_path(src))
            target.write_text('// handwritten')
            self.assertEqual(invoke(src).returncode, 1)
            self.assertEqual(target.read_text(), '// handwritten')


if __name__ == "__main__":
    unittest.main()
