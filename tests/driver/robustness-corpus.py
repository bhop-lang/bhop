#!/usr/bin/env python3
"""Bounded malformed-input and LSP editor-recovery robustness harness (#79).

Exercises `bhopc check --diagnostics=json`, manifest loading, and framed
`bhopc lsp` open/change/recovery sessions against deterministic mutations
seeded from valid programs:
  - truncations, unmatched delimiters, unterminated comments & strings
  - Unicode (emoji, CJK, combining marks, CRLF)
  - deeply nested types and cyclic aliases
  - malformed `bhop.manifest` inputs
  - LSP recovery: malformed edits followed by a valid edit must return to 0 diagnostics

Distinguishes ordinary source errors (exit 1 with well-formed JSON diagnostics)
from internal compiler failures (panics / exit 101 / signals / timeouts / malformed ranges).
"""
import argparse
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

SEEDS = [
    'import "std/io";\nstruct Pair { a: i64; b: str; }\npub fn main() { let p = Pair{ a = 1, b = "ok" }; io.print("{}\\n", p.a); }\n',
    'enum E { A; B(i64); C{ x: u8; y: u8; } }\nfn f(e: E) i64 { match (e) { A => return 0, B(n) => return n, C(v) => return v.x as i64, } }\npub fn main() { let _ = f(.A); }\n',
    'type Boxed[T] = List[T];\nfn id[T](x: T) T { return x; }\npub fn main() { let _ = id[i64](7); }\n',
]

STATIC_MALFORMED = [
    ("unterminated-block-comment", "/* unterminated\npub fn main() {}\n"),
    ("unterminated-string", 'pub fn main() { let s = "unterminated\n}\n'),
    ("unmatched-delimiters", "pub fn main() { let x = (([{{ ; }\n"),
    ("deep-optional-type", "type Deep = " + ("?" * 80) + "i64;\npub fn main() {}\n"),
    ("deep-list-type", "type Deep = " + ("List[" * 70) + "i64" + ("]" * 70) + ";\npub fn main() {}\n"),
    ("cyclic-alias", "type A = B;\ntype B = C;\ntype C = A;\npub fn main() {}\n"),
    ("unicode-noise", 'pub fn main() { let s = "😄é中e\u0301"; let _ = s; \r\n ??? }\r\n'),
    ("empty-file", ""),
    ("only-symbols", "@@@ === >>> <<< ::: ;;;\n"),
]

MALFORMED_MANIFESTS = [
    ("bad-syntax", "name = \ntarget bin\n"),
    ("missing-target", 'name = "demo"\ntarget bin one missing_file.bhop\n'),
    ("unterminated-quote", 'name = "unterminated\n'),
]


def frame_msg(obj):
    body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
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


def mutate_seed(rng, text):
    choice = rng.randrange(5)
    if choice == 0:
        # Truncation at a random offset
        cut = rng.randrange(0, max(1, len(text)))
        return text[:cut]
    if choice == 1:
        # Delete a random slice
        a = rng.randrange(0, max(1, len(text)))
        b = min(len(text), a + rng.randrange(1, 20))
        return text[:a] + text[b:]
    if choice == 2:
        # Insert random delimiter/comment/unicode noise
        pos = rng.randrange(0, len(text) + 1)
        tok = rng.choice(["{", "}", "(", ")", "[", "]", "/*", "*/", '"', "😄", "é中", "@", "=>", "??"])
        return text[:pos] + tok + text[pos:]
    if choice == 3:
        # Duplicate a random slice
        a = rng.randrange(0, max(1, len(text)))
        b = min(len(text), a + rng.randrange(1, 25))
        return text[:b] + text[a:b] + text[b:]
    # Swap two lines
    lines = text.splitlines(keepends=True)
    if len(lines) >= 2:
        i, j = rng.sample(range(len(lines)), 2)
        lines[i], lines[j] = lines[j], lines[i]
    return "".join(lines)


def check_source_safe(compiler, path, timeout_s):
    r = subprocess.run(
        [str(compiler), "check", "--diagnostics=json", str(path)],
        capture_output=True,
        text=True,
        timeout=timeout_s,
    )
    if r.returncode not in (0, 1):
        raise AssertionError(f"internal compiler failure rc={r.returncode} stderr={r.stderr!r}")
    if "panic[" in r.stderr:
        raise AssertionError(f"compiler panicked: {r.stderr!r}")
    for line in r.stderr.splitlines():
        if not line.strip():
            continue
        obj = json.loads(line)
        assert "severity" in obj and "slug" in obj, obj
        if "line" in obj and "col" in obj:
            assert obj["line"] >= 1 and obj["col"] >= 1, obj


def test_malformed_check_corpus(compiler, seed, mut_count, timeout_s):
    rng = random.Random(seed)
    cases = list(STATIC_MALFORMED)
    for i in range(mut_count):
        base = rng.choice(SEEDS)
        cases.append((f"mut_{i}", mutate_seed(rng, base)))

    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        for name, text in cases:
            p = d / f"{name}.bhop"
            p.write_text(text, encoding="utf-8")
            try:
                check_source_safe(compiler, p, timeout_s)
            except Exception as exc:
                raise AssertionError(f"robustness failure on case={name} seed={seed}:\n--- source ---\n{text}\n--- error ---\n{exc}") from exc

        for name, mtext in MALFORMED_MANIFESTS:
            md = d / f"manifest_{name}"
            md.mkdir()
            (md / "bhop.manifest").write_text(mtext, encoding="utf-8")
            r = subprocess.run([str(compiler), "check"], cwd=str(md), capture_output=True, text=True, timeout=timeout_s)
            assert r.returncode in (1, 2) and "panic[" not in r.stderr, (name, r.returncode, r.stderr)

    return len(cases) + len(MALFORMED_MANIFESTS)


def test_lsp_editor_recovery(compiler, seed, mut_count, timeout_s):
    rng = random.Random(seed + 1000)
    valid_text = 'fn helper(x: i64) i64 { return x + 1; }\npub fn main() { let _ = helper(41); }\n'
    with tempfile.TemporaryDirectory() as td:
        d = Path(td).resolve()
        p = d / "edit.bhop"
        p.write_text(valid_text, encoding="utf-8")
        uri = p.as_uri()

        frames = [
            frame_msg({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}),
            frame_msg({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": uri, "languageId": "bhop", "version": 1, "text": valid_text}
            }}),
        ]
        ver = 2
        for _, bad in STATIC_MALFORMED[:6]:
            frames.append(frame_msg({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": uri, "version": ver},
                "contentChanges": [{"text": bad}],
            }}))
            ver += 1
        for _ in range(min(mut_count, 10)):
            frames.append(frame_msg({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": uri, "version": ver},
                "contentChanges": [{"text": mutate_seed(rng, valid_text)}],
            }}))
            ver += 1
        # Final recovery edit back to valid source must produce empty diagnostics!
        frames.append(frame_msg({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": ver},
            "contentChanges": [{"text": valid_text}],
        }}))
        frames.append(frame_msg({"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None}))
        frames.append(frame_msg({"jsonrpc": "2.0", "method": "exit", "params": None}))

        proc = subprocess.run([str(compiler), "lsp"], input=b"".join(frames), cwd=str(d), capture_output=True, timeout=timeout_s * 3)
        assert proc.returncode == 0, (proc.returncode, proc.stderr.decode("utf-8", errors="replace"))
        msgs = parse_lsp_messages(proc.stdout)
        pub = [m["params"]["diagnostics"] for m in msgs if m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri]
        assert len(pub) >= 2, pub
        assert pub[0] == [], ("initial valid doc should have 0 diags", pub[0])
        assert pub[-1] == [], ("LSP must recover to 0 diags after valid edit", pub[-1])
        return len(pub)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--mutations", type=int, default=20)
    ap.add_argument("--timeout", type=float, default=10.0)
    args = ap.parse_args()
    compiler = Path(args.compiler).resolve()
    n_check = test_malformed_check_corpus(compiler, args.seed, args.mutations, args.timeout)
    n_lsp = test_lsp_editor_recovery(compiler, args.seed, args.mutations, args.timeout)
    print(f"robustness-corpus: all passed (seed={args.seed}, check_cases={n_check}, lsp_steps={n_lsp})")


if __name__ == "__main__":
    main()
