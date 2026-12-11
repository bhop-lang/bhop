#!/usr/bin/env python3
"""Run vendored rust-lang/regex TOML conformance tests against pkg/re."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
TESTDATA = ROOT / "tests/packages/re/testdata"


def unescape_rust(s: str) -> bytes:
    """Handle rust-lang/regex testdata unescape=true strings."""
    out = bytearray()
    i = 0
    n = len(s)
    while i < n:
        if s[i] == "\\" and i + 1 < n:
            c = s[i + 1]
            if c == "n":
                out.append(0x0A); i += 2
            elif c == "r":
                out.append(0x0D); i += 2
            elif c == "t":
                out.append(0x09); i += 2
            elif c == "\\":
                out.append(0x5C); i += 2
            elif c == "0":
                out.append(0x00); i += 2
            elif c == "x" and i + 3 < n:
                out.append(int(s[i + 2:i + 4], 16)); i += 4
            else:
                out.extend(s[i:i + 2].encode("utf-8")); i += 2
        else:
            out.extend(s[i].encode("utf-8")); i += 1
    return bytes(out)


def normalize_expected(matches):
    """Normalize TOML matches into (is_captures, normalized_list)."""
    if not matches:
        return False, []
    first = matches[0]
    if isinstance(first, dict) and "spans" in first:
        # Multi-pattern or explicit spans form: [{id=0, spans=[[s,e], ...]}]
        spans = []
        for m in matches:
            row = [None if sp == [] else sp for sp in m["spans"]]
            spans.append(row)
        return len(spans[0]) > 1, spans if len(spans[0]) > 1 else [r[0] for r in spans]
    if isinstance(first, list) and first and isinstance(first[0], list):
        # Captures form: [[[s0, e0], [s1, e1], []], ...]
        is_cap = any(len(m) > 1 for m in matches)
        if is_cap:
            return True, [[None if sp == [] else sp for sp in m] for m in matches]
        return False, [m[0] for m in matches]
    # Plain spans form: [[s, e], ...]
    return False, matches


def should_skip(test, include_extra_ucd: bool):
    if isinstance(test.get("regex"), list):
        return "multi-pattern"
    if test.get("utf8") is False:
        return "non-utf8"
    mk = test.get("match-kind", "leftmost-first")
    if mk != "leftmost-first":
        return f"match-kind={mk}"
    if test.get("search-kind", "leftmost") != "leftmost":
        return f"search-kind={test.get('search-kind')}"
    if test.get("line-terminator") is not None:
        return "custom-line-terminator"
    if not include_extra_ucd:
        # Skip UCD segmentation/Emoji properties outside General Categories
        pat_l = test.get("regex", "").lower()
        for prop in ("\\p{math}", "\\p{emoji}", "\\p{extendedpictographic}",
                     "\\p{grapheme_cluster_break=", "\\p{gcb=", "\\p{regionalindicator}",
                     "\\p{word_break=", "\\p{wb=", "\\p{sentence_break=", "\\p{sb="):
            if prop in pat_l:
                return "extra-ucd-property"
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", type=Path, default=ROOT / "bootstrap/build/bhopc")
    ap.add_argument("--files", nargs="*", help="relative paths under testdata/")
    ap.add_argument("--include-unicode", action="store_true")
    ap.add_argument("--max-failures", type=int, default=20)
    args = ap.parse_args()

    compiler = args.compiler.resolve()
    env = dict(os.environ)
    env.setdefault("BHOPC_STD", str(ROOT / "lib/std"))
    env.setdefault("BHOPC_RUNTIME", str(ROOT / "runtime"))

    if args.files:
        toml_files = [TESTDATA / f for f in args.files]
    else:
        # regex-lite.toml tests Rust's ASCII-only regex-lite crate (asserting no Unicode support).
        toml_files = [p for p in sorted(TESTDATA.rglob("*.toml")) if p.name != "regex-lite.toml"]

    with tempfile.TemporaryDirectory(prefix="bhop-re-suite-") as tmp:
        exe = Path(tmp) / "suite_runner"
        subprocess.run(
            [str(compiler), "build", str(ROOT / "tools/re/suite_runner.bhop"),
             "-o", str(exe), f"--cache={Path(tmp) / 'cache'}", "--opt=2"],
            env=env, check=True,
        )

        total_pass = total_fail = total_skip = 0
        failures = []

        for path in toml_files:
            rel = path.relative_to(TESTDATA)
            data = tomllib.loads(path.read_text("utf-8"))
            tests = data.get("test", [])
            cases = []
            meta = []
            file_skip = 0
            for t in tests:
                reason = should_skip(t, args.include_unicode)
                if reason:
                    file_skip += 1
                    continue
                pat = t["regex"]
                hay = t["haystack"]
                if t.get("unescape"):
                    try:
                        hay = unescape_rust(hay).decode("utf-8")
                    except UnicodeDecodeError:
                        file_skip += 1
                        continue
                # Respect case-insensitive / unicode=false / crlf top-level test flags
                if t.get("unicode") is False:
                    pat = f"(?-u){pat}"
                if t.get("case-insensitive"):
                    pat = f"(?i){pat}"
                if t.get("crlf"):
                    pat = f"(?R){pat}"
                compiles = t.get("compiles", True)
                is_cap, expected = normalize_expected(t.get("matches", [])) if compiles else (False, [])
                bounds = t.get("bounds")
                start = bounds[0] if bounds else 0
                end = bounds[1] if bounds else len(hay.encode("utf-8"))
                limit = t.get("match-limit", -1)
                cases.append({
                    "pattern": pat,
                    "haystack": hay,
                    "anchored": bool(t.get("anchored", False)),
                    "start": start,
                    "end": end,
                    "limit": limit,
                    "captures": is_cap,
                })
                meta.append((t["name"], compiles, expected, pat, hay))

            if not cases:
                print(f"{str(rel):28}  0 pass   0 fail  {file_skip:3} skip")
                total_skip += file_skip
                continue

            payload = "\n".join(json.dumps(c, ensure_ascii=False) for c in cases) + "\n"
            proc = subprocess.run(
                [str(exe)], input=payload.encode("utf-8"),
                capture_output=True, check=True, timeout=60,
            )
            lines = proc.stdout.decode("utf-8").splitlines()
            assert len(lines) == len(cases), f"{rel}: {len(lines)} != {len(cases)}"

            file_pass = file_fail = 0
            for (name, compiles, expected, pat, hay), raw in zip(meta, lines):
                got = json.loads(raw)
                ok = (got["compiled"] == compiles) and (not compiles or got["matches"] == expected)
                if ok:
                    file_pass += 1
                else:
                    file_fail += 1
                    if len(failures) < args.max_failures:
                        failures.append((f"{rel}::{name}", pat, hay, compiles, expected, got))
            print(f"{str(rel):28} {file_pass:3} pass {file_fail:3} fail {file_skip:3} skip")
            total_pass += file_pass
            total_fail += file_fail
            total_skip += file_skip

        print(f"\nTOTAL: {total_pass} pass, {total_fail} fail, {total_skip} skip")
        if failures:
            print("\nFirst failures:")
            for cid, pat, hay, compiles, exp, got in failures:
                print(f"  FAIL {cid}: pat={pat!r} hay={hay!r} compiles={compiles} exp={exp} got={got}")
        sys.exit(1 if total_fail else 0)


if __name__ == "__main__":
    main()
