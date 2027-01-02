#!/usr/bin/env python3
"""Driver regressions for self-hosted bhopc (#66, #67, #69, #70).

Covers:
  - #66: multi-bin manifest builds validate and honor build options identically
    to single-bin builds, without creating artifacts on invalid requests.
  - #67: `bhopc test` propagates missing/unreadable directories, depth limit
    overflow, and lexical/syntax errors instead of exiting 0 with 0 passed.
  - #69: `bhopc lsp` checks open documents in their module context with unsaved
    sibling buffer overlays and re-publishes on sibling edits/closes.
  - #70: `bhopc lsp` translates UTF-8 byte spans to/from negotiated position
    encodings (UTF-16 default, UTF-8 when negotiated), including emoji,
    surrogate-pair JSON escapes, accented/CJK/combining marks, and CRLF.
  - `parallel` statements call the runtime thread pool.
  - kernels compiled to OpenGL ES shaders agree with the CPU.
  - a constant whose value is not known at compile time is refused in another
    file, not read as zero.
"""
import argparse
import json
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import tempfile


def frame_msg(obj):
    body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
    return f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body


def frame_raw_json(raw_json_str):
    body = raw_json_str.encode("utf-8")
    return f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body


def parse_lsp_messages(data):
    msgs = []
    i = 0
    n = len(data)
    while i < n:
        sep = data.find(b"\r\n\r\n", i)
        if sep == -1:
            break
        header = data[i:sep].decode("ascii", errors="replace")
        length = None
        for line in header.split("\r\n"):
            if line.lower().startswith("content-length:"):
                length = int(line.split(":", 1)[1].strip())
        if length is None:
            break
        start = sep + 4
        end = start + length
        msgs.append(json.loads(data[start:end].decode("utf-8")))
        i = end
    return msgs


def run_lsp_session(compiler, payload_bytes, cwd):
    proc = subprocess.run(
        [str(compiler), "lsp"],
        input=payload_bytes,
        cwd=str(cwd),
        capture_output=True,
        timeout=30,
    )
    assert proc.returncode == 0, (proc.returncode, proc.stderr.decode("utf-8", errors="replace"))
    return parse_lsp_messages(proc.stdout)


def test_issue_66_multibin_options(compiler):
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "bhop.manifest").write_text(
            'name = "demo"\ntarget bin one one.bhop\ntarget bin two two.bhop\n',
            encoding="utf-8",
        )
        (d / "one.bhop").write_text('pub fn main() {}\n', encoding="utf-8")
        (d / "two.bhop").write_text('pub fn main() {}\n', encoding="utf-8")

        # 1. Invalid target in multi-bin build must fail with exit 2 and write no artifacts.
        r1 = subprocess.run([str(compiler), "build", "--target=invalid"], cwd=str(d), capture_output=True, text=True)
        assert r1.returncode == 2, (r1.returncode, r1.stdout, r1.stderr)
        assert not (d / "build").exists(), "build/ must not be created on invalid target"

        # 2. Same for single-bin selection.
        r2 = subprocess.run([str(compiler), "build", "--bin", "one", "--target=invalid"], cwd=str(d), capture_output=True, text=True)
        assert r2.returncode == 2, (r2.returncode, r2.stdout, r2.stderr)
        assert not (d / "build").exists(), "build/ must not be created on invalid single-bin target"

        # 3. Incompatible non-host freestanding executable request must fail without writing artifacts.
        r3 = subprocess.run([str(compiler), "build", "--target=x86_64-none"], cwd=str(d), capture_output=True, text=True)
        assert r3.returncode == 2, (r3.returncode, r3.stdout, r3.stderr)
        assert not (d / "build").exists(), "build/ must not be created on incompatible target"

        # 4. Valid multi-bin build succeeds and produces working binaries.
        r4 = subprocess.run([str(compiler), "build"], cwd=str(d), capture_output=True, text=True)
        assert r4.returncode == 0, (r4.returncode, r4.stdout, r4.stderr)
        assert (d / "build" / "one").is_file()
        assert (d / "build" / "two").is_file()
        assert subprocess.run([str(d / "build" / "one")]).returncode == 0
        assert subprocess.run([str(d / "build" / "two")]).returncode == 0


def test_issue_67_test_discovery(compiler):
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)

        # 1. Missing directory must fail nonzero.
        r_missing = subprocess.run([str(compiler), "test", str(d / "missing-directory")], capture_output=True, text=True)
        assert r_missing.returncode != 0, (r_missing.returncode, r_missing.stdout, r_missing.stderr)

        # 2. Malformed-only test file must fail nonzero with diagnostic.
        broken = d / "broken"
        broken.mkdir()
        (broken / "bad_test.bhop").write_text("/*\npub fn test_broken() {}\n", encoding="utf-8")
        r_broken = subprocess.run([str(compiler), "test", str(broken)], capture_output=True, text=True)
        assert r_broken.returncode != 0, (r_broken.returncode, r_broken.stdout, r_broken.stderr)
        assert "unterminated-comment" in r_broken.stderr, r_broken.stderr

        # 3. Mixed valid + invalid tree must fail nonzero.
        mixed = d / "mixed"
        (mixed / "good").mkdir(parents=True)
        (mixed / "bad").mkdir(parents=True)
        (mixed / "good" / "ok_test.bhop").write_text("pub fn test_ok() {}\n", encoding="utf-8")
        (mixed / "bad" / "bad_test.bhop").write_text("/*\npub fn test_bad() {}\n", encoding="utf-8")
        r_mixed = subprocess.run([str(compiler), "test", str(mixed)], capture_output=True, text=True)
        assert r_mixed.returncode != 0, (r_mixed.returncode, r_mixed.stdout, r_mixed.stderr)

        # 4. Valid empty directory exits 0 with 0 passed, 0 failed.
        empty = d / "empty"
        empty.mkdir()
        r_empty = subprocess.run([str(compiler), "test", str(empty)], capture_output=True, text=True)
        assert r_empty.returncode == 0, (r_empty.returncode, r_empty.stdout, r_empty.stderr)
        assert "0 passed, 0 failed" in r_empty.stdout, r_empty.stdout

        # 5. Unmatched filter on valid tree exits 0 with 0 passed, 0 failed.
        r_filt = subprocess.run([str(compiler), "test", str(mixed / "good"), "--filter", "nonexistent"], capture_output=True, text=True)
        assert r_filt.returncode == 0, (r_filt.returncode, r_filt.stdout, r_filt.stderr)
        assert "0 passed, 0 failed" in r_filt.stdout, r_filt.stdout

        # 6. Directory nested past depth limit 12 must fail nonzero.
        deep = d / "deep"
        cur = deep
        for i in range(14):
            cur = cur / f"d{i}"
        cur.mkdir(parents=True)
        r_deep = subprocess.run([str(compiler), "test", str(deep)], capture_output=True, text=True)
        assert r_deep.returncode != 0, (r_deep.returncode, r_deep.stdout, r_deep.stderr)
        assert "depth limit" in r_deep.stderr, r_deep.stderr

        # 7. Dangling symlink matching a test filename must fail nonzero rather than disappearing.
        dangling = d / "dangling"
        dangling.mkdir()
        (dangling / "broken_link_test.bhop").symlink_to(dangling / "does_not_exist.bhop")
        r_dang = subprocess.run([str(compiler), "test", str(dangling)], capture_output=True, text=True)
        assert r_dang.returncode != 0, (r_dang.returncode, r_dang.stdout, r_dang.stderr)
        assert "cannot stat entry" in r_dang.stderr, r_dang.stderr


def run_static_library(compiler, root, host):
    lib = root / 'libtest.a'
    (root / 'main.c').write_text(host, encoding='utf-8')
    for opt in ('1', '3'):
        subprocess.run([compiler, 'build', root / 'lib', '--emit-lib=static',
                        '--opt=' + opt, '-o', lib], check=True)
        exe = root / 'host'
        subprocess.run([os.environ.get('CC', 'cc'), root / 'main.c', lib, '-lm', '-pthread', '-o', exe], check=True)
        subprocess.run([exe], check=True)


def test_x64_block_copies(compiler):
    """Large structs are copied 64 bytes per round, and below two rounds without a loop."""
    source = (
        "struct Small { a: [15]i64; }\n"
        "struct Large { a: [100]i64; }\n"
        '@export("small") fn small(to: *Small, from: *Small) { unsafe { *to = *from; } }\n'
        '@export("large") fn large(to: *Large, from: *Large) { unsafe { *to = *from; } }\n'
    )
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "main.bhop").write_text(source, encoding="utf-8")
        obj = d / "out.o"
        r = subprocess.run([
            str(compiler), "build", "--target=x86_64-none", "--opt=2", "--allow-simd",
            "--emit-obj", str(obj), str(d / "main.bhop"),
        ], cwd=str(d), capture_output=True, text=True)
        assert r.returncode == 0, (r.stdout, r.stderr)
        code = b"".join(elf64_functions(obj.read_bytes()))
        # dec rcx ends a round: one loop, which adds 64 to the source (rdx)
        assert code.count(b"\x48\xff\xc9") == 1, "loops"
        assert re.search(rb"\x48(\x83\xc2\x40|\x81\xc2\x40\0\0\0)", code), "not 64 bytes per round"


def test_library_private_symbols(compiler):
    if platform.system() not in ('Linux', 'Darwin'):
        return
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        src = root / 'lib'
        (src / 'm').mkdir(parents=True)
        (src / 'main.bhop').write_text('''import "m";
@noinline fn getpid() i64 { return -7; }
var getppid: i64;
@export("lib_check")
pub fn check() i64 {
    unsafe { getppid += 1; }
    return if (getpid() == -7 && m.check()) 1 else 0;
}
''', encoding='utf-8')
        (src / 'm' / 'm.bhop').write_text('''extern fn getpid() c_int;
extern fn getppid() c_int;
pub fn check() bool { return unsafe { getpid() > 0 && getppid() >= 0 }; }
''', encoding='utf-8')
        run_static_library(compiler, root, '#include <stdint.h>\nint64_t lib_check(void);\n'
                           'int main(void) { return lib_check() != 1; }\n')


def test_library_linux_environment(compiler):
    if platform.system() != 'Linux':
        return
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / 'lib').mkdir()
        (root / 'lib' / 'a.bhop').write_text('''import "std/os";
@export("lib_env")
pub fn read_env() i64 {
    let name = "BHOP_C_HOST_TEST";
    let value = os.env(name) ?? "";
    let all = os.env_all();
    return if (all.contains_key(name)) value.byte_len() else 0;
}
''', encoding='utf-8')
        run_static_library(compiler, root, '''#include <stdint.h>
#include <stdlib.h>
int64_t lib_env(void);
int main(void) {
    if (clearenv() || lib_env() != 0) return 1;
    if (setenv("BHOP_C_HOST_TEST", "first", 1) || lib_env() != 5) return 2;
    if (setenv("BHOP_C_HOST_TEST", "next", 1) || lib_env() != 4) return 3;
    return 0;
}
''')


def test_derive_bare_filename(compiler):
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / 'd.bhop'
        src.write_text('pub enum E: Eq, Clone { A(i64); B; }\n', encoding='utf-8')
        subprocess.run([compiler, 'derive', src.name], cwd=td, check=True)
        derived = src.with_name('d_derived.bhop')
        first = derived.read_bytes()
        subprocess.run([compiler, 'derive', './d.bhop'], cwd=td, check=True)
        assert first == derived.read_bytes() and b'fn E.eq(' in first


def test_issue_277_test_signatures(compiler):
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / 'sig_test.bhop'
        src.write_text('enum E { A; }\npub fn test_plain() {}\n'
                       'pub fn test_fallible() void ! E { fail .A; }\n'
                       'pub fn test_arg(x: i64) { _ = x; }\n'
                       'pub fn test_ret() i64 { return 1; }\n'
                       'pub fn test_generic[T]() {}\n', encoding='utf-8')
        r = subprocess.run([compiler, 'test', td], capture_output=True, text=True)
        assert r.returncode != 0, r.stdout
        for line, name in enumerate(('fallible', 'arg', 'ret', 'generic'), 3):
            assert re.search(rf'sig_test.bhop:{line}:\d+: .*test_{name}', r.stderr), r.stderr
        subprocess.run([compiler, 'test', td, '--filter', 'plain'], check=True)


def test_issue_69_lsp_module_context(compiler):
    with tempfile.TemporaryDirectory() as td:
        d = Path(td).resolve()
        helper_p = d / "helper.bhop"
        main_p = d / "main.bhop"
        helper_p.write_text("fn helper() {}\n", encoding="utf-8")
        main_p.write_text("pub fn main() { helper(); }\n", encoding="utf-8")
        helper_uri = helper_p.as_uri()
        main_uri = main_p.as_uri()
        new_sibling_uri = (d / "new_sibling.bhop").as_uri()

        payload = b"".join([
            frame_msg({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}),
            # 1. Open main.bhop: sibling helper.bhop on disk satisfies helper() -> 0 diags.
            frame_msg({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": main_uri, "languageId": "bhop", "version": 1, "text": "pub fn main() { helper(); }\n"}
            }}),
            # 2. Open helper.bhop and remove helper() in unsaved buffer -> main.bhop gets undefined-name.
            frame_msg({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": helper_uri, "languageId": "bhop", "version": 1, "text": "fn other() {}\n"}
            }}),
            # 3. Close helper.bhop (reverts to disk) -> main.bhop diagnostics clear again.
            frame_msg({"jsonrpc": "2.0", "method": "textDocument/didClose", "params": {
                "textDocument": {"uri": helper_uri}
            }}),
            # 4. Introduce missing symbol in main.bhop -> undefined-name.
            frame_msg({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": main_uri, "version": 2},
                "contentChanges": [{"text": "pub fn main() { helper(); really_missing(); }\n"}]
            }}),
            # 5. Open a brand-new unsaved sibling file (absent from disk) defining really_missing() -> clears error.
            frame_msg({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": new_sibling_uri, "languageId": "bhop", "version": 1, "text": "fn really_missing() {}\n"}
            }}),
            frame_msg({"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None}),
            frame_msg({"jsonrpc": "2.0", "method": "exit", "params": None}),
        ])
        msgs = run_lsp_session(compiler, payload, d)
        main_diags = [
            m["params"]["diagnostics"]
            for m in msgs
            if m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == main_uri
        ]
        assert len(main_diags) == 5, main_diags
        assert main_diags[0] == [], ("saved sibling should satisfy helper()", main_diags[0])
        assert any(diag["code"] == "undefined-name" for diag in main_diags[1]), ("unsaved sibling removal should break main", main_diags[1])
        assert main_diags[2] == [], ("closing sibling should revert to disk and clear error", main_diags[2])
        assert any(diag["code"] == "undefined-name" for diag in main_diags[3]), ("genuine missing name should report error", main_diags[3])
        assert main_diags[4] == [], ("new unsaved sibling buffer should satisfy really_missing()", main_diags[4])


def test_issue_70_lsp_positions(compiler):
    with tempfile.TemporaryDirectory() as td:
        d = Path(td).resolve()
        f1 = d / "emoji.bhop"
        f1_uri = f1.as_uri()
        line_emoji = 'pub fn main() { let x = "😄"; missing(); }\n'
        f1.write_text(line_emoji, encoding="utf-8")

        # 1. Default UTF-16 encoding: literal emoji, surrogate-pair escape, accented/CJK/combining/CRLF,
        #    and hover/definition/documentSymbol/completion after multibyte text.
        f2 = d / "multi.bhop"
        f2_uri = f2.as_uri()
        multi_text = (
            'fn greet() {}\r\n'
            'pub fn main() { let a = "é中e\u0301😄"; greet(); missing(); }\r\n'
        )
        # On line 1: 'pub fn main() { let a = "' (25) + 'é'(1) + '中'(1) + 'e'(1) + '\u0301'(1) + '😄'(2) + '"; '(3) = 34
        # 'greet' starts at UTF-16 col 34..39; 'missing' starts at UTF-16 col 43..50.
        payload_utf16 = b"".join([
            frame_msg({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}),
            frame_msg({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": f1_uri, "languageId": "bhop", "version": 1, "text": line_emoji}
            }}),
            # Same line sent with JSON surrogate-pair escape \uD83D\uDE04
            frame_raw_json(
                '{"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":"'
                + f1_uri
                + '","version":2},"contentChanges":[{"text":"pub fn main() { let x = \\"\\uD83D\\uDE04\\"; missing(); }\\n"}]}}'
            ),
            frame_msg({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": f2_uri, "languageId": "bhop", "version": 1, "text": multi_text}
            }}),
            frame_msg({"jsonrpc": "2.0", "id": 2, "method": "textDocument/definition", "params": {
                "textDocument": {"uri": f2_uri}, "position": {"line": 1, "character": 35}
            }}),
            frame_msg({"jsonrpc": "2.0", "id": 3, "method": "textDocument/hover", "params": {
                "textDocument": {"uri": f2_uri}, "position": {"line": 1, "character": 35}
            }}),
            frame_msg({"jsonrpc": "2.0", "id": 4, "method": "textDocument/completion", "params": {
                "textDocument": {"uri": f2_uri}, "position": {"line": 1, "character": 37}
            }}),
            frame_msg({"jsonrpc": "2.0", "id": 5, "method": "textDocument/documentSymbol", "params": {
                "textDocument": {"uri": f2_uri}
            }}),
            frame_msg({"jsonrpc": "2.0", "id": 6, "method": "shutdown", "params": None}),
            frame_msg({"jsonrpc": "2.0", "method": "exit", "params": None}),
        ])
        msgs = run_lsp_session(compiler, payload_utf16, d)
        init_res = [m for m in msgs if m.get("id") == 1][0]["result"]
        assert init_res["capabilities"]["positionEncoding"] == "utf-16", init_res

        f1_diags = [
            m["params"]["diagnostics"]
            for m in msgs
            if m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == f1_uri
        ]
        assert len(f1_diags) >= 2, f1_diags
        for diags in (f1_diags[0], f1_diags[1]):
            ud = [x for x in diags if x["code"] == "undefined-name"][0]
            assert ud["range"]["start"] == {"line": 0, "character": 30}, ud
            assert ud["range"]["end"] == {"line": 0, "character": 37}, ud

        f2_diags = [
            m["params"]["diagnostics"]
            for m in msgs
            if m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == f2_uri
        ][0]
        ud2 = [x for x in f2_diags if x["code"] == "undefined-name"][0]
        assert ud2["range"]["start"] == {"line": 1, "character": 43}, ud2
        assert ud2["range"]["end"] == {"line": 1, "character": 50}, ud2

        def_res = [m for m in msgs if m.get("id") == 2][0]["result"]
        assert def_res is not None and def_res["range"]["start"] == {"line": 0, "character": 3}, def_res
        hover_res = [m for m in msgs if m.get("id") == 3][0]["result"]
        assert hover_res is not None and "greet" in hover_res["contents"]["value"], hover_res
        comp_res = [m for m in msgs if m.get("id") == 4][0]["result"]
        assert any(item["label"] == "greet" for item in comp_res), comp_res
        sym_res = [m for m in msgs if m.get("id") == 5][0]["result"]
        assert any(s["name"] == "greet" and s["range"]["start"] == {"line": 0, "character": 3} for s in sym_res), sym_res

        # 2. Negotiated UTF-8 encoding reports UTF-8 byte offsets (32..39 for emoji line).
        payload_utf8 = b"".join([
            frame_msg({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
                "capabilities": {"general": {"positionEncodings": ["utf-8", "utf-16"]}}
            }}),
            frame_msg({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": f1_uri, "languageId": "bhop", "version": 1, "text": line_emoji}
            }}),
            frame_msg({"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None}),
            frame_msg({"jsonrpc": "2.0", "method": "exit", "params": None}),
        ])
        msgs_u8 = run_lsp_session(compiler, payload_utf8, d)
        init_u8 = [m for m in msgs_u8 if m.get("id") == 1][0]["result"]
        assert init_u8["capabilities"]["positionEncoding"] == "utf-8", init_u8
        u8_diags = [
            m["params"]["diagnostics"]
            for m in msgs_u8
            if m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == f1_uri
        ][0]
        ud_u8 = [x for x in u8_diags if x["code"] == "undefined-name"][0]
        assert ud_u8["range"]["start"] == {"line": 0, "character": 32}, ud_u8
        assert ud_u8["range"]["end"] == {"line": 0, "character": 39}, ud_u8


def test_issue_77_backend_selection(compiler):
    with tempfile.TemporaryDirectory() as td:
        d = Path(td).resolve()
        src = d / "ok.bhop"
        src.write_text('pub fn main() {}\n', encoding="utf-8")
        exe = d / "ok"

        # 1. Omitted backend succeeds and --verbose reports backend=native.
        r_def = subprocess.run([str(compiler), "build", "--verbose", str(src), "-o", str(exe)], capture_output=True, text=True)
        assert r_def.returncode == 0, (r_def.returncode, r_def.stderr)
        assert "backend=native" in r_def.stderr, r_def.stderr

        # 2. Explicit --backend=native succeeds on build, run, and test.
        r_nat = subprocess.run([str(compiler), "build", "--backend=native", str(src), "-o", str(exe)], capture_output=True, text=True)
        assert r_nat.returncode == 0, (r_nat.returncode, r_nat.stderr)
        r_run = subprocess.run([str(compiler), "run", "--backend=native", str(src)], capture_output=True, text=True)
        assert r_run.returncode == 0, (r_run.returncode, r_run.stderr)
        r_test = subprocess.run([str(compiler), "test", "--backend=native", str(d)], capture_output=True, text=True)
        assert r_test.returncode == 0, (r_test.returncode, r_test.stderr)

        # 3. --backend=c must be rejected explicitly (exit 2) on build, run, and test.
        for cmd in (
            [str(compiler), "build", "--backend=c", str(src), "-o", str(exe)],
            [str(compiler), "run", "--backend=c", str(src)],
            [str(compiler), "test", "--backend=c", str(d)],
        ):
            r = subprocess.run(cmd, capture_output=True, text=True)
            assert r.returncode == 2, (cmd, r.returncode, r.stdout, r.stderr)
            assert "bootstrap/build/bhopc" in r.stderr, (cmd, r.stderr)

        # 4. Invalid backend name must be rejected (exit 2) on build, run, and test.
        for cmd in (
            [str(compiler), "build", "--backend=bogus", str(src), "-o", str(exe)],
            [str(compiler), "run", "--backend=bogus", str(src)],
            [str(compiler), "test", "--backend=bogus", str(d)],
        ):
            r = subprocess.run(cmd, capture_output=True, text=True)
            assert r.returncode == 2, (cmd, r.returncode, r.stdout, r.stderr)
            assert "unsupported backend" in r.stderr, (cmd, r.stderr)


def test_x64_return_try_in_place(compiler):
    """`return try f();` lets `f` write the caller's result: no copy of it in the frame (#314)."""
    source = """
struct Big { a: [64]i64; }
enum Failure { Bad(i64); }
@noinline fn make(n: i64) Big ! Failure { if (n < 0) { fail .Bad(n); } var b = Big{ a = [64]i64{} }; b.a[n & 63] = n; return b; }
@noinline fn pass(n: i64) Big ! Failure { return try make(n); }
pub fn main() {
    for (n in 0..3) { let b = pass(n) catch return; if (b.a[1] == 7) { return; } }
}
"""
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "main.bhop").write_text(source, encoding="utf-8")
        for opt in (1, 2, 3):
            r = subprocess.run([
                str(compiler), "build", "--target=x86_64-linux", f"--opt={opt}", "--stats=json",
                "--emit-obj", str(d / "out.o"), str(d / "main.bhop"),
            ], cwd=str(d), capture_output=True, text=True)
            assert r.returncode == 0, (r.stdout, r.stderr)
            frames = {fn["name"]: fn["stack_bytes"] for fn in json.loads(r.stderr)["functions"]}
            frame = next(size for name, size in frames.items() if name.endswith("pass"))
            assert frame < 512, ("result copied through the frame", opt, frame)


def test_native_package_root(compiler):
    # The C shim and the package intentionally define the same local API.
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        (d / 'bhop.manifest').write_text(
            'package demo 0.1.0\ntarget lib .\nmacos: src shim.c\nlinux: src shim.c\n'
            'windows: src missing.c\n', encoding='utf-8')
        (d / 'shim.c').write_text(
            'int answer(void) { return 42; }\nint call_c(void) { return answer(); }\n',
            encoding='utf-8')
        (d / 'demo_test.bhop').write_text(
            'extern fn call_c() i32;\npub fn answer() i32 { return 7; }\n'
            'pub fn test_shim() { let n = unsafe { call_c() }; '
            'if (n != 42 || answer() != 7) { panic("symbol collision"); } }\n', encoding='utf-8')
        r = subprocess.run([compiler, 'test', d], capture_output=True, text=True, timeout=60)
        assert r.returncode == 0 and '1 passed, 0 failed' in r.stdout, (r.stdout, r.stderr)


def test_bench_stats_and_profiler(compiler):
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        (d / "work.bhop").write_text(
            "@noinline\n"
            "pub fn busy_leaf(n: i64) i64 {\n"
            "    var s: i64 = 0;\n"
            "    for (i in 0..n) { s +%= i *% 3 +% 1; }\n"
            "    return s;\n"
            "}\n"
            "@noinline\n"
            "pub fn work_step(n: i64) i64 {\n"
            "    return busy_leaf(n) +% busy_leaf(n / 2);\n"
            "}\n",
            encoding="utf-8",
        )
        (d / "work_bench.bhop").write_text(
            "pub fn bench_work() {\n"
            "    let r = work_step(4000);\n"
            "    if (r == 0) { panic(\"zero\"); }\n"
            "}\n",
            encoding="utf-8",
        )

        # 1. Calibrated `bhopc bench --json --repeats 3`
        r = subprocess.run([str(compiler), "bench", str(d), "--repeats", "3", "--json"],
                           capture_output=True, text=True, timeout=60)
        assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
        rows = json.loads(r.stdout)
        assert len(rows) == 1 and rows[0]["name"] == "bench_work", rows
        assert rows[0]["repeats"] == 3 and rows[0]["iters"] >= 1, rows

        # 2. Static codegen stats (`--stats=json`) + flamegraph + Chrome/Perfetto trace
        fg = d / "out.folded"
        tr = d / "out.trace.json"
        r = subprocess.run([
            str(compiler), "bench", str(d), "--stats=json",
            f"--flamegraph={fg}", f"--trace={tr}",
        ], capture_output=True, text=True, timeout=60)
        assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
        stats = json.loads(r.stderr)
        assert stats["summary"]["functions"] >= 3, stats
        names = {fn["name"] for fn in stats["functions"]}
        assert any("work_step" in n for n in names), names

        folded_lines = [l for l in fg.read_text(encoding="utf-8").splitlines() if l.strip()]
        assert len(folded_lines) > 0, "empty folded flamegraph"
        assert any("work_step;busy_leaf " in l for l in folded_lines), folded_lines

        trace_doc = json.loads(tr.read_text(encoding="utf-8"))
        assert trace_doc.get("displayTimeUnit") == "ns", trace_doc
        events = trace_doc.get("traceEvents", [])
        assert len(events) >= 3, events
        ev_names = {e["name"] for e in events}
        assert "work_step" in ev_names and "busy_leaf" in ev_names, ev_names


def elf64_functions(obj):
    """The code of each function in an ELF64 object."""
    shoff, = struct.unpack_from("<Q", obj, 0x28)
    size, count = struct.unpack_from("<HH", obj, 0x3A)
    sections = [struct.unpack_from("<IIQQQQ", obj, shoff + i * size) for i in range(count)]
    for _, kind, _, _, table, length in sections:
        if kind != 2:                                       # SHT_SYMTAB
            continue
        for at in range(table, table + length, 24):
            _, info, _, section, value, n = struct.unpack_from("<IBBHQQ", obj, at)
            if info & 15 == 2 and 0 < section < count:      # STT_FUNC
                start = sections[section][4] + value
                yield obj[start:start + n]


def fp_simd_code(target, path):
    """Instructions of an object that touch an FP or SIMD register; None if nothing here can tell."""
    if target.startswith("aarch64"):
        # Data processing with op0 = x111, and loads and stores with the V bit. A function that can
        # panic has its messages behind the code; no code has eight letters in a row.
        code = [re.sub(rb"[ -~]{8,}", lambda m: bytes(len(m[0])), text) for text in elf64_functions(path.read_bytes())]
        words = [w for text in code for w, in struct.iter_unpack("<I", text)]
        assert words, "no code found"
        return [f"{w:08x}" for w in words if (w >> 25) & 7 == 7 or (w >> 25) & 5 == 4 and (w >> 26) & 1]
    objdump = shutil.which("objdump")
    if objdump is None:
        return None
    r = subprocess.run([objdump, "-d", "--no-show-raw-insn", str(path)], capture_output=True, text=True)
    if r.returncode != 0 or "<" not in r.stdout:            # an objdump for other processors only
        return None
    return [line.strip() for line in r.stdout.splitlines() if re.search(r"%?\b([xyz]?mm\d|st\(|fpu?\b)", line)]


def test_no_simd_machine_code(compiler):
    """--no-simd holds for the code itself: an OS kernel must not change the FP state of a process."""
    integer = """
struct Page { bytes: [256]u8; }
struct Mid: Plain { a: u64; b: u64; c: u64; d: u64; e: u32; f: u16; g: u8; }
struct Reading: Plain { level: f32; n: u32; more: f64; }
@export("copy_page") fn copy_page(dst: *Page, src: *Page) { unsafe { *dst = *src; } }
@export("zero_page") fn zero_page(dst: *Page) { let z = Page{ bytes = [256]u8{} }; unsafe { *dst = z; } }
@export("copy_mid") fn copy_mid(dst: *Mid, src: *Mid) { unsafe { var t = *src; t.b +%= 1; *dst = t; } }
@export("equal") fn equal(p: *[4]u32, q: *[4]u32) bool {
    unsafe {
        let a = *p;
        let b = *q;
        for (i in (0 as i64)..4) { if (a[i] != b[i]) { return false; } }
    }
    return true;
}
@export("count") fn count(x: u64) u32 { return x.count_ones(); }
@export("lanes") fn lanes(p: *u32x8) u32 {
    unsafe {
        let v = *p +% 3;
        let w = v ^ (v >> 7);
        var sum: u32 = 0;
        for (k in (0 as i64)..8) { sum +%= w[k]; }
        return sum;
    }
}
@export("keep") fn keep(p: *Reading, q: *Reading) { unsafe { let r = *q; (*p).level = r.level; (*p).more = 1.5; } }
"""
    driver = r"""
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
struct mid { uint64_t a, b, c, d; uint32_t e; uint16_t f; uint8_t g; };
struct reading { float level; uint32_t n; double more; };
void copy_page(void *, const void *);
void zero_page(void *);
void copy_mid(struct mid *, const struct mid *);
_Bool equal(const uint32_t *, const uint32_t *);
uint32_t count(uint64_t), lanes(const uint32_t *);
void keep(struct reading *, const struct reading *);
void bhop_panic(void) { abort(); }
void bhop_panic_index(void) { abort(); }
#define CHECK(x) if (!(x)) return __LINE__
int main(void) {
    unsigned char a[256], b[256], z[256] = {0};
    for (int i = 0; i < 256; i++) a[i] = i * 7 + 1;
    copy_page(b, a);
    CHECK(memcmp(a, b, 256) == 0);
    zero_page(b);
    CHECK(memcmp(b, z, 256) == 0);
    struct mid m = {1, 2, 3, 4, 5, 6, 7}, n = {0};
    copy_mid(&n, &m);
    CHECK(n.a == 1 && n.b == 3 && n.c == 3 && n.d == 4 && n.e == 5 && n.f == 6 && n.g == 7);
    uint32_t p[8] = {1, 2, 3, 0x80000000, 5, 6, 0xffffffff, 8}, sum = 0;
    CHECK(equal(p, p) && !equal(p, p + 1));
    for (int i = 0; i < 8; i++) { uint32_t v = p[i] + 3; sum += v ^ (v >> 7); }
    CHECK(lanes(p) == sum);
    for (uint64_t x = 1, i = 0; i < 200; i++, x = x * 6364136223846793005u + 1442695040888963407u)
        CHECK(count(x) == (uint32_t)__builtin_popcountll(x));
    CHECK(count(0) == 0 && count(~0ull) == 64);
    struct reading r = {2.5f, 9, 4.0}, q = {0};
    keep(&q, &r);
    CHECK(q.level == 2.5f && q.n == 0 && q.more == 1.5);
    return 0;
}
"""
    # In an FP register by the C ABI, though nothing is computed.
    floats = {
        "result": '@export("f") fn f(p: *f64) f64 { return unsafe { *p }; }\n',
        "parameter": '@export("f") fn f(p: *f32, x: f32) { unsafe { *p = x; } }\n',
        "struct parameter": 'struct V: Plain { x: f64; y: f64; }\n@export("f") fn f(p: *f64, v: V) { unsafe { *p = v.y; } }\n',
        "argument": 'extern fn g(x: f64);\n@export("f") fn f(p: *f64) { unsafe { g(*p); } }\n',
        "call result": 'extern fn g() f32;\n@export("f") fn f(p: *f32) { unsafe { *p = g(); } }\n',
        "arithmetic": '@export("f") fn f(p: *f64) { unsafe { *p = *p * 2.0; } }\n',
    }
    with tempfile.TemporaryDirectory(prefix="bhop-no-simd-") as td:
        d = Path(td)
        obj = d / "out.o"

        def build(target, source, *options):
            obj.unlink(missing_ok=True)
            (d / "main.bhop").write_text(source, encoding="utf-8")
            return subprocess.run(
                [str(compiler), "build", f"--target={target}", "--emit-obj", str(obj), *options, str(d / "main.bhop")],
                cwd=str(d), capture_output=True, text=True, timeout=60)

        for target in ("x86_64-none", "aarch64-none"):
            native_linux = platform.system() == "Linux" and target.startswith(platform.machine())
            skipped = False

            def inspect_code():
                nonlocal skipped
                found = fp_simd_code(target, obj)
                if found is None:
                    msg = f"{target}: objdump unavailable or unable to disassemble the object"
                    if native_linux:
                        raise AssertionError(msg)
                    if not skipped:
                        print(f"SKIP machine-code inspection: {msg}")
                        skipped = True
                return found

            for opt in ("debug", "1", "3"):
                for model in ((), ("--code-model=kernel",)):
                    r = build(target, integer, f"--opt={opt}", *model)
                    assert r.returncode == 0, (target, opt, r.stderr)
                    found = inspect_code()
                    if found is not None:
                        assert not found, (target, opt, found[:5])
            if native_linux:
                (d / "main.c").write_text(driver, encoding="utf-8")
                exe = d / "run"
                for opt in ("debug", "3"):
                    r = build(target, integer, f"--opt={opt}")
                    assert r.returncode == 0, (target, opt, r.stderr)
                    subprocess.run([os.environ.get("CC", "cc"), "-no-pie", "-o", str(exe), str(d / "main.c"), str(obj)], check=True, timeout=60)
                    assert subprocess.run([str(exe)], timeout=20).returncode == 0, (target, opt, "wrong result; the status is the line in main.c")
            for what, source in floats.items():
                r = build(target, source)
                assert r.returncode != 0 and "freestanding-no-simd" in r.stderr, (target, what, r.returncode, r.stderr)
                r = build(target, source, "--allow-simd")
                assert r.returncode == 0, (target, what, r.stderr)
                found = inspect_code()
                if found is not None:
                    assert found, (target, what, "the check finds nothing")


def test_x64_packed_vectors(compiler):
    """x86-64 works on wide vectors in SSE registers, but never where SIMD is off."""
    source = (
        "@export(\"scramble\") fn scramble(v: *u32x8) {\n"
        "    unsafe {\n"
        "        let h = *v *% 0x9E3779B1;\n"
        "        *v = h ^ (h >> 15);\n"
        "    }\n"
        "}\n"
    )
    multiply, shift = b"\x0f\xf4", b"\x0f\x72"           # PMULUDQ; PSRLD by a constant (REX may precede)
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "main.bhop").write_text(source, encoding="utf-8")
        for option, packed in (("--allow-simd", True), ("--no-simd", False)):
            obj = d / f"out{option}.o"
            r = subprocess.run([
                str(compiler), "build", "--target=x86_64-none", "--opt=3", option,
                "--emit-obj", str(obj), str(d / "main.bhop"),
            ], cwd=str(d), capture_output=True, text=True)
            assert r.returncode == 0, (option, r.stdout, r.stderr)
            code = obj.read_bytes()
            for name, opcode in (("PMULUDQ", multiply), ("PSRLD", shift)):
                assert (opcode in code) == packed, (option, name, "expected" if packed else "unexpected")


def test_x64_values_stay_in_registers(compiler):
    """An optimized default build, which has debug information, must not keep locals in memory for the
    debugger, and operations on u32x8 must not go through stack slots."""
    source = (
        '@export("turned") fn turned(rounds: i64) f32 {\n'
        "    var sum: f32 = 0.0;\n"
        "    var px: f32 = 1.0;\n"
        "    var pz: f32 = 2.0;\n"
        "    for (_ in 0..rounds) {\n"
        "        let slope = px * 0.25 + pz;\n"
        "        sum += slope;\n"
        "        let nx = 1.6 * px + 1.2 * pz;\n"
        "        pz = 1.6 * pz - 1.2 * px;\n"
        "        px = nx;\n"
        "    }\n"
        "    return sum;\n"
        "}\n"
        '@export("mixed") fn mixed(v: *u32x8) {\n'
        "    unsafe {\n"
        "        let a = *v *% 0x85EBCA77;\n"
        "        let b = a +% (a ^ (a >> 15));\n"
        "        *v = ((b ^ (b >> 13)) -% a) | (b & a);\n"
        "    }\n"
        "}\n"
    )
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "main.bhop").write_text(source, encoding="utf-8")
        obj = d / "out.o"
        r = subprocess.run([
            str(compiler), "build", "--target=x86_64-none", "--opt=3", "--allow-simd", "--stats=json",
            "--emit-obj", str(obj), str(d / "main.bhop"),
        ], cwd=str(d), capture_output=True, text=True)
        assert r.returncode == 0, (r.stdout, r.stderr)
        # MOVQ r64, xmm (REX.W may have register bits): only the result may leave the SSE registers.
        moved = sum(len(re.findall(rb"\x66[\x48-\x4f]\x0f\x7e", code)) for code in elf64_functions(obj.read_bytes()))
        assert moved <= 1, ("f32 locals in general registers", moved)
        frames = {fn["name"]: fn["stack_bytes"] for fn in json.loads(r.stderr)["functions"]}
        frame = next(size for name, size in frames.items() if name.endswith("mixed"))
        assert frame <= 64, ("u32x8 in stack slots", frame)


def test_x64_projected_reads(compiler):
    """Borrow dereferenced aggregates in place and load dense match subjects once."""
    source = """
struct Big { k: i64; a: [512]i64; }
@noinline fn Big.get(self, i: i64) i64 { return self.a[i & 511] +% self.k; }
@noinline fn get(b: Big, i: i64) i64 { return b.a[i & 511]; }
@noinline fn borrow(b: mut Big, i: i64) i64 {
    let p = &b;
    return (*p).get(i) +% get(*p, i);
}
@export("entry") fn entry(p: *Big, i: i64) i64 {
    unsafe { return borrow(mut *p, i); }
}
enum Op { A; B; C; D; E; F; G; H; }
struct Step { op: Op; x: i64; }
@export("dispatch") fn dispatch(p: *Step, r: i64) i64 {
    unsafe {
        let x = (*p).x;
        return match ((*p).op) {
            .A => r +% x, .B => r ^ x, .C => r -% x, .D => r *% x,
            .E => r +% x *% 7, .F => r ^ (x +% 8), .G => r -% (x ^ 9), .H => r *% 10 +% x,
        };
    }
}
"""
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "main.bhop").write_text(source, encoding="utf-8")
        obj = d / "out.o"
        for opt in (1, 2):
            r = subprocess.run([
                str(compiler), "build", "--target=x86_64-none", f"--opt={opt}", "--stats=json",
                "--emit-obj", str(obj), str(d / "main.bhop"),
            ], cwd=str(d), capture_output=True, text=True)
            assert r.returncode == 0, (r.stdout, r.stderr)
            frames = {fn["name"]: fn["stack_bytes"] for fn in json.loads(r.stderr)["functions"]}
            frame = next(size for name, size in frames.items() if name.endswith("borrow"))
            assert frame < 4096, ("Big copied onto the stack", frame)
            assert any(b"\xff\xe0" in code for code in elf64_functions(obj.read_bytes())), "missing jump table (jmp rax)"


def test_aligned_locals_in_debugger(compiler):
    """A debugger finds the variables of a frame that holds one aligned to more than the stack."""
    if platform.system() != "Linux" or platform.machine() != "x86_64" or not shutil.which("gdb"):
        return
    from run import build, gdb, section
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / "wide.bhop").write_text(
            "@align(256) struct Wide { a: i64; b: i64; }\n"
            "@noinline fn total(w: Wide, k: i64) i64 { return w.a + w.b + k; }\n"
            "@noinline fn work(first: i64, second: i64) i64 {\n"
            "    var near: i64 = first * 2;\n"
            "    var wide = Wide{ a = first, b = second };\n"
            "    near += 1;\n"
            "    return total(wide, near);\n"
            "}\n"
            "pub fn main() { if (work(20, 30) != 91) { panic(\"wrong\"); } }\n", encoding="utf-8")
        exe = build([str(compiler)], tmp, "wide.bhop", "wide", ["--opt=debug"])
        out = gdb(exe, ["tbreak wide.bhop:7", "run", "echo @@in\\n", "info args", "info locals",
                        "echo @@up\\n", "tbreak wide.bhop:2", "continue", "up", "info locals", "print wide.b", "echo @@end\\n"], tmp)
        for at in (section(out, "@@in\n", "@@up\n"), section(out, "@@up\n", "@@end\n")):
            assert re.search(r"near = 41\b", at) and re.search(r"wide = \{a = 20, b = 30\}", at), out
        assert re.search(r"first = 20\b", out) and re.search(r"second = 30\b", out) and "= 30\n" in out, out


def test_aarch64_realigns_only_wide_frames(compiler):
    """A frame with a slot that needs more alignment than SP has rounds SP down, and gives it back
    from X29. Other frames do neither."""
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        (d / "main.bhop").write_text(
            "@align(64) struct Wide { v: [8]i64; }\n"
            "struct Plain { v: [8]i64; }\n"
            "extern fn seen(p: *i64);\n"
            '@export("wide") fn wide(n: i64) i64 { unsafe { var w = Wide{ v = [8]i64{} }; w.v[1] = n; seen(ptr_of(mut w.v[0])); return w.v[1] + n; } }\n'
            '@export("plain") fn plain(n: i64) i64 { unsafe { var w = Plain{ v = [8]i64{} }; w.v[1] = n; seen(ptr_of(mut w.v[0])); return w.v[1] + n; } }\n',
            encoding="utf-8")
        for opt in ("debug", 1, 2, 3):
            r = subprocess.run([
                str(compiler), "build", "--target=aarch64-none", f"--opt={opt}", "--emit-obj", str(d / "out.o"), str(d / "main.bhop"),
            ], cwd=tmp, capture_output=True, text=True)
            assert r.returncode == 0, (r.stdout, r.stderr)
            codes = [[w for w, in struct.iter_unpack("<I", code)] for code in elf64_functions((d / "out.o").read_bytes()) if code]
            codes = [words for words in codes if len(words) > 4]
            # and sp, xn, #-64  and  mov sp, x29
            rounds = [sum(w & 0xfffffc1f == 0x927ae41f for w in words) for words in codes]
            returns = [words.count(0x910003bf) for words in codes]
            assert sorted(rounds) == [0, 1], ("SP rounded", opt, rounds)
            assert all((a > 0) == (b > 0) for a, b in zip(rounds, returns)), ("SP given back", opt, rounds, returns)


def test_parallel_uses_thread_pool(compiler):
    """Spec 11.6: a hosted `parallel` statement runs on the runtime thread pool.

    A program cannot tell from its own results, so look for the call in the object.
    """
    with tempfile.TemporaryDirectory(prefix="bhop-par-pool-") as td:
        d = Path(td)
        (d / "main.bhop").write_text(
            "pub fn main() {\n"
            "    var xs = [8]i64{};\n"
            "    parallel (k, mut one in xs.chunks(1)) { one[0] = k as i64; }\n"
            "    assert(xs[7] == 7);\n"
            "}\n",
            encoding="utf-8",
        )
        for opt in ("debug", "3"):
            obj = d / f"main-{opt}.o"
            r = subprocess.run(
                [str(compiler), "build", str(d), f"--opt={opt}", "--emit-obj", str(obj)],
                capture_output=True, text=True, timeout=60)
            assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
            assert b"bhop_par_for" in obj.read_bytes(), f"--opt={opt}: `parallel` does not call the pool"


def test_package_defines(compiler):
    with tempfile.TemporaryDirectory(prefix="bhop-defines-") as td:
        root = Path(td)

        def invoke(*args, error=None):
            r = subprocess.run([compiler, *args], cwd=root, capture_output=True,
                               text=True, timeout=60)
            if error is not None:
                assert r.returncode != 0 and error in r.stderr, (args, r)
            else:
                assert r.returncode == 0, (args, r)
            return r.stdout

        src = root / 'src'
        dep = root / 'dep'
        src.mkdir()
        dep.mkdir()
        manifest = root / 'bhop.manifest'
        manifest.write_text('package app 1.0\ntarget bin app src\ndep util path dep\n'
                            'define CHANNEL dev\ndefine PACKAGE_NAME demo\n')
        (dep / 'bhop.manifest').write_text('package util 2.0\ntarget lib .\ndefine CHANNEL stable\n')
        (dep / 'lib.bhop').write_text('pub const VERSION = @define("PACKAGE_VERSION");\n'
                                      'pub const CHANNEL = @define("CHANNEL");\n')
        (src / 'main.bhop').write_text('''import "std/io";
import "util";
const NAME = @define("PACKAGE_NAME");
const VERSION = @define("PACKAGE_VERSION");
const CHANNEL = @define("CHANNEL", "unused");
const HASH = @define("HASH", "unknown");
@when(false) const SKIP = @define("INACTIVE");
pub fn main() {
    io.print("{} {} {} {} {} {}", NAME, VERSION, CHANNEL, HASH, util.VERSION, util.CHANNEL);
}
''')
        invoke('check', '-DHASH=')
        assert invoke('run', '--', '-DCHANNEL=ignored') == 'demo 1.0 dev unknown 2.0 stable'
        for value in ['a=b', 'α "quoted" \\n', '']:
            invoke('build', '-o', 'app-exe', '--cache=auto', '--define=PACKAGE_VERSION=3',
                   '-DCHANNEL=release', '-DHASH=' + value)
            assert subprocess.check_output([root / 'app-exe'], text=True) == f'demo 3 release {value} 2.0 stable'
        for mode in ('test', 'bench'):
            (src / f'case_{mode}.bhop').write_text('const ID = @define("ID");\n'
                f'@when(@defined("ID")) pub fn {mode}_id() {{ assert(ID == "ok"); }}\n'
                f'@when(@version("PACKAGE_VERSION") > "1.0") pub fn {mode}_inactive() {{}}\n')
            output = invoke(mode, '-DID=ok')
            assert f'{mode}_id' in output and f'{mode}_inactive' not in output, output
        # The root library alias still denotes the root package, even when
        # PACKAGE_NAME is overridden. Both binary targets get the same inputs.
        lib = root / 'lib'
        lib.mkdir()
        (lib / 'lib.bhop').write_text('pub const NAME = @define("PACKAGE_NAME");\n')
        manifest.write_text(manifest.read_text() + 'target lib lib\ntarget bin second second.bhop\n')
        (root / 'second.bhop').write_text('import "app";\npub fn main() { assert(app.NAME == "ci"); }\n')
        invoke('build', '-DPACKAGE_NAME=ci')
        subprocess.run([root / 'build' / 'second'], check=True, timeout=10)
        assert subprocess.check_output([root / 'build' / 'app'], text=True).startswith('ci ')
        invoke('check', '-DK=a', '--define=K=b', error='duplicate')
        invoke('check', '-D1K=a', error='invalid')
        invoke('check', '-DK')
        invoke('check', '-D', error='invalid')
        invoke('check', '--define=K', error='expected')
        conditions = root / 'conditions.bhop'
        conditions.write_text('''@when(!@defined("FLAG") || @version("PACKAGE_VERSION") < "1.9.0")
import "nonexistent";
@when(@defined("EMPTY") && !@defined("ABSENT") && @define("FLAG") == "1")
const OK = @define("FLAG");
@when(@define("N") >= 10 && @define("N") < "2" && 11 > @define("N"))
pure fn selected() str { return OK; }
@when(@define("N") != 10) fn selected() str { return invalid; }
@when(@version("PACKAGE_VERSION") >= "1.10.0" && target.POINTER_BITS == 64)
pub fn main() { assert(selected() == "1"); }
''')
        invoke('run', conditions, '-DFLAG', '-DEMPTY=', '-DN=10', '-DPACKAGE_VERSION=1.10.0')
        for expr in ['@version("V") > "1.9.99"', '"1.10.0" <= @version("V")',
                     '@version("V") == "1.10.0+build.2"', '@version("V") != "1.10.0-rc.1"',
                     '@version("M", "1.2.3-rc.10") > "1.2.3-rc.2"',
                     '@version("M", "1.2.3-alpha.1") < "1.2.3-alpha.beta"',
                     '@version("M", "1.2.3-alpha") < "1.2.3-alpha.1"',
                     '@define("M", "-12") <= -2', '@define("M", "a") < "b"']:
            conditions.write_text(f'@when(!({expr})) import "nonexistent";\npub fn main() {{}}\n')
            invoke('check', conditions, '-DV=1.10+build.1')
        for expr in ['@version("V") > "1.2.03"', '@version("V") == "1.0.0-01"',
                     '@version("V") == "1.0.0+"', '@version("V") > 2',
                     '@define("V") < 2', '@define("V")', '@defined("V", "x")']:
            conditions.write_text(f'@when(false && ({expr})) fn ignored() {{}}\npub fn main() {{}}\n')
            invoke('check', conditions, '-DV=1.10', error='invalid-attribute-argument')
        conditions.write_text('@when(@version("MISSING") > "1.0.0") import "nonexistent";\n')
        invoke('check', conditions, error='missing-define')
        manifest.write_text(manifest.read_text() + 'define CHANNEL other\n')
        invoke('check', error='duplicate')
        single = root / 'single.bhop'
        single.write_text('const X = @define("MISSING");\npub fn main() {}\n')
        invoke('check', single, error='missing-define')
        invoke('check', single, '-DMISSING=ok')
        for expr in ['@define()', '@define("X", 42)', '@define("bad-key")', '@define("X", "a", "b")']:
            single.write_text(f'const X = {expr};\npub fn main() {{}}\n')
            invoke('check', single, error='invalid-define')
        single.write_text('pub fn main() { let x = @define("X", "a"); }\n')
        invoke('check', single, error='invalid-define')


def test_gles_kernels(compiler):
    def build(source, out, *flags):
        return subprocess.run([str(compiler), "build", str(source), "-o", str(out), *flags],
                              capture_output=True, text=True, timeout=300)

    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        exe = d / "a.out"
        # Emission depends on the kernel and the requested target alone, not on the host.
        source = d / "main.bhop"
        source.write_text("kernel fn halve(src: []u32, dst: []mut u32, i: i64) { dst[i] = src[i] / 2; }\n"
                          "pub fn main() { var x = [1]u32{}; halve([_]u32{ 9 }[..], mut x[..], 0); assert(x[0] == 4); }\n")
        proc = build(source, exe, "--kernel-target=gles")
        assert proc.returncode == 0, proc.stderr
        image = exe.read_bytes()
        assert b"#version 310 es\n" in image and b"buffer B1 { uint b1[]; }" in image
        subprocess.run([str(exe)], check=True, timeout=30)

        # A kernel asked for by name must compile, and the error says what stands in the way.
        (d / "bad").mkdir()
        (d / "bad" / "bhop.manifest").write_text("kernel gles wide\n")
        for body, reason in (
            ("dst[i] = (dst[i] as f64 * 2.0) as u32;", "cannot use f64: only f32"),
            ("dst[i] = subgroup.size();", "workgroup and subgroup operations"),
            ("let m = mat[f64, 2, 2]{}; dst[i] = m[0][0] as u32;", "matrices other than 2x2 to 4x4 of f32"),
        ):
            (d / "bad" / "main.bhop").write_text(
                "kernel fn wide(dst: []mut u32, i: i64) { %s }\npub fn main() {}\n" % body)
            proc = build(d / "bad", exe)
            assert proc.returncode != 0 and reason in proc.stderr, (body, proc.stderr)

        # Fragment-only builtins and reserved GLSL names are rejected in shaders.
        (d / "bad_stage").mkdir()
        (d / "bad_stage" / "bhop.manifest").write_text("kernel gles bad_vert\n")
        (d / "bad_stage" / "main.bhop").write_text(
            'import "pkg/gles";\n'
            'struct Out { at: f32x4; v: f32; }\n'
            'kernel fn bad_vert(id: u32) Out { return Out{ at = f32x4{ 0.0, 0.0, 0.0, 1.0 }, v = gles.change_x(id as f32) }; }\n'
            'pub fn main() {}\n')
        proc = build(d / "bad_stage", exe)
        assert proc.returncode != 0 and "outside of a fragment shader" in proc.stderr, proc.stderr

        (d / "bad_stage" / "main.bhop").write_text(
            'struct Out { at: f32x4; v: f32; }\n'
            'kernel fn bad_vert(id: u32, _unused: f32) Out { return Out{ at = f32x4{ _unused, 0.0, 0.0, 1.0 }, v = id as f32 }; }\n'
            'pub fn main() {}\n')
        proc = build(d / "bad_stage", exe)
        assert proc.returncode != 0 and "starting with '_'" in proc.stderr, proc.stderr

        # Positive shader & kernel checks: pow(x, 3.0f) uses sign*pow(abs), vertex traps zero varyings,
        # optional and zero-vector consts emit valid GLSL, and u32x4 bitwise/wrapping ops compile.
        (d / "good_stage").mkdir()
        (d / "good_stage" / "bhop.manifest").write_text("kernel gles vert\nkernel gles frag\nkernel gles vec4u\n")
        (d / "good_stage" / "main.bhop").write_text(
            'import "std/math";\n'
            'const ZERO3: f32x3 = f32x3{};\n'
            'const NONE_F: ?f32 = null;\n'
            'struct VOut { at: f32x4; uv: f32x2; }\n'
            'kernel fn vert(id: u32) VOut {\n'
            '    return VOut{ at = f32x4{ ZERO3.x, ZERO3.y, ZERO3.z, 1.0 }, uv = f32x2{ id as f32, 0.0 } };\n'
            '}\n'
            'kernel fn frag(at: f32x4, given: VOut) f32x4 {\n'
            '    let a = math.pow(given.uv.x - 1.0, 3.0);\n'
            '    let b = NONE_F ?? a;\n'
            '    return f32x4{ b, at.y, 0.0, 1.0 };\n'
            '}\n'
            'kernel fn vec4u(dst: []mut u32, i: i64) {\n'
            '    let a = u32x4{ 1, 2, 3, 4 };\n'
            '    let b = u32x4{ 5, 6, 7, 8 };\n'
            '    let c = ((a +% b) ^ a) << 1;\n'
            '    dst[i] = c.x;\n'
            '}\n'
            'pub fn main() {}\n')
        proc = build(d / "good_stage", exe)
        assert proc.returncode == 0, proc.stderr
        shader_img = exe.read_bytes()
        assert b"sign(" in shader_img and b"pow(abs(" in shader_img, "pow(x, 3.0f) must emit sign*pow(abs)"
        assert b"v_uv = failed ? vec2(0.0, 0.0) : r.f1;" in shader_img, "vertex trap must zero varyings"
        assert b"T0();" not in shader_img, "optional const must not emit empty T0()"

        # Whether a call failed is asked only where it can have: after `picked`, whose index is checked, and
        # after `through`, which calls it, but not after `twice`, nor after `apart`, which only calls that.
        (d / "failing").mkdir()
        (d / "failing" / "bhop.manifest").write_text("kernel gles frag\n")
        (d / "failing" / "main.bhop").write_text(
            'const ODDS: [4]f32 = [4]f32{ 1.0, 3.0, 5.0, 7.0 };\n'
            'struct VOut { at: f32x4; uv: f32x2; }\n'
            'kernel fn twice(x: f32) f32 { return x * 2.0; }\n'
            'kernel fn apart(x: f32) f32 { return twice(x) + 0.125; }\n'
            'kernel fn picked(x: f32) f32 { return ODDS[(x as i32) as i64]; }\n'
            'kernel fn through(x: f32) f32 { return picked(x) + 0.25; }\n'
            'kernel fn frag(at: f32x4, given: VOut) f32x4 {\n'
            '    return f32x4{ through(given.uv.x), apart(given.uv.y), twice(at.y), 1.0 };\n'
            '}\n'
            'pub fn main() {}\n')
        proc = build(d / "failing", exe)
        assert proc.returncode == 0, proc.stderr
        image = exe.read_bytes()
        shader = image[image.index(b"#version 310 es"):].split(b"\0", 1)[0].decode()
        lines = shader.splitlines()
        bodies, name = {}, ""
        for line in lines:
            head = re.match(r"\w+ (k\d+)\(.*\{$", line)
            name = head[1] if head else name
            bodies.setdefault(name, []).append(line)
        def made_of(mark):
            return next(k for k, body in bodies.items() if k and any(mark in line for line in body))
        # The constants, as the bits they are written by.
        apart, through = made_of(str(0x3E000000)), made_of(str(0x3E800000))
        failing = {k for k, body in bodies.items() if k and any("trap(" in line for line in body)}
        assert failing and not failing & {apart, through}, shader
        asked = {}
        for line, after in zip(lines, lines[1:]):
            call = re.search(r"= (k\d+)\(", line)
            if call:
                asked.setdefault(call[1], set()).add(after.startswith("if (failed) return"))
        assert asked[through] == {True} and asked[apart] == {False}, shader
        assert all(asked[k] == {True} for k in failing), shader
        assert {k for k, v in asked.items() if True in v} == failing | {through}, shader

    if platform.system() != "Linux":
        return
    fixture = Path(__file__).resolve().parents[1] / "packages" / "gpu" / "gles"
    with tempfile.TemporaryDirectory() as td:
        exe = Path(td) / "gles"
        proc = build(fixture, exe)
        assert proc.returncode == 0, proc.stderr
        # Loops are written as loops, not as a table of jumps, which GPUs run many times slower.
        assert b"switch (block)" not in exe.read_bytes()
        proc = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
        if proc.returncode == 77 and os.environ.get("BHOP_REQUIRE_KERNEL_DEVICE") != "gles":
            print("gles kernels compiled, device unavailable")
            return
        assert proc.returncode == 0 and proc.stdout == "GLES kernels agree with the CPU\n", (proc.stdout, proc.stderr)


def test_x64_inlined_read_operands(compiler):
    """Inlining a function that reads a large struct does not copy it, whatever else it writes or calls."""
    source = """
struct Big { k: i64; a: [512]i64; }
@noinline fn note(n: mut i64) { n +%= 1; }
fn Big.add(self, n: mut i64) i64 { n +%= self.a[3]; return n +% self.k; }
fn Big.count(self, n: mut i64) i64 { note(mut n); return self.k; }
@noinline fn adds(b: mut Big, n: mut i64) i64 { b.k +%= 1; let r = b.add(mut n); b.a[3] = r; return r; }
@noinline fn counts(b: mut Big, n: mut i64) i64 { b.k +%= 1; let r = b.count(mut n); b.a[3] = r; return r; }
@export("entry") fn entry(p: *Big, n: *i64) i64 {
    unsafe { return adds(mut *p, mut *n) +% counts(mut *p, mut *n); }
}
"""
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "main.bhop").write_text(source, encoding="utf-8")
        for opt in (1, 2, 3):
            r = subprocess.run([
                str(compiler), "build", "--target=x86_64-none", f"--opt={opt}", "--stats=json",
                "--emit-obj", str(d / "out.o"), str(d / "main.bhop"),
            ], cwd=str(d), capture_output=True, text=True)
            assert r.returncode == 0, (r.stdout, r.stderr)
            frames = {fn["name"]: fn["stack_bytes"] for fn in json.loads(r.stderr)["functions"]}
            large = {name: size for name, size in frames.items() if size >= 4096}
            assert not large, ("Big copied onto the stack", opt, large)


def test_unevaluated_constant(compiler):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "values").mkdir()
        (root / "values" / "values.bhop").write_text("pub const CHOSEN: f32 = if (1 < 2) 1.5 else 2.5;\n")
        (root / "main.bhop").write_text(
            'import "std/fmt";\nimport "std/io";\nimport "values";\n\n'
            'pub fn main() {\n    io.print(fmt.str("{}\\n", values.CHOSEN));\n}\n'
        )
        exe = root / "main"
        proc = subprocess.run(
            [str(compiler), "build", "-o", str(exe), str(root)],
            capture_output=True, text=True, timeout=60,
        )
        assert proc.returncode != 0 and not exe.exists(), (proc.returncode, proc.stdout, proc.stderr)
        assert "main.bhop:6:30: error[unsupported-lowering]: this constant's initializer" in proc.stderr, proc.stderr


def test_native_debug_scopes(compiler):
    """Native DWARF must hide uninitialized, expired and sibling bindings."""
    if not shutil.which("gdb"):
        return
    from run import build, copy_source, gdb, marker_line, section
    for fixture, stops in [
        ("locals.bhop", [("inner", "shadow", ["late"]), ("after-late", "late", ["k", "val"])]),
        ("locals-names.bhop", [("linked", "node", ["text"]), ("label", "text", ["node", "hits"])]),
    ]:
        with tempfile.TemporaryDirectory() as tmp:
            name = copy_source(fixture, tmp)
            exe = build([str(compiler)], tmp, name, "locals", ["--opt=debug"])
            commands = []
            for i, (marker, _, _) in enumerate(stops):
                commands += [f"tbreak {name}:{marker_line(Path(tmp) / name, marker)}",
                             "continue" if i else "run", f"echo @@{marker}\\n",
                             "info locals", f"echo @@end-{marker}\\n"]
            out = gdb(exe, commands, tmp)
            for marker, present, absent in stops:
                listing = section(out, f"@@{marker}\n", f"@@end-{marker}\n")
                names = set(re.findall(r"^(\w+) = ", listing, re.M))
                assert present in names and names.isdisjoint(absent), (marker, listing)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    args = parser.parse_args()
    compiler = Path(args.compiler).resolve()
    test_native_debug_scopes(compiler)
    test_package_defines(compiler)
    test_issue_66_multibin_options(compiler)
    test_issue_67_test_discovery(compiler)
    test_issue_277_test_signatures(compiler)
    test_derive_bare_filename(compiler)
    test_x64_block_copies(compiler)
    test_library_private_symbols(compiler)
    test_library_linux_environment(compiler)
    test_x64_return_try_in_place(compiler)
    test_native_package_root(compiler)
    test_issue_69_lsp_module_context(compiler)
    test_issue_70_lsp_positions(compiler)
    test_issue_77_backend_selection(compiler)
    test_bench_stats_and_profiler(compiler)
    test_no_simd_machine_code(compiler)
    test_x64_packed_vectors(compiler)
    test_x64_values_stay_in_registers(compiler)
    test_x64_projected_reads(compiler)
    test_aligned_locals_in_debugger(compiler)
    test_aarch64_realigns_only_wide_frames(compiler)
    test_parallel_uses_thread_pool(compiler)
    test_gles_kernels(compiler)
    test_x64_inlined_read_operands(compiler)
    test_unevaluated_constant(compiler)
    print("bhopc-ng-regressions: all passed")


if __name__ == "__main__":
    main()
