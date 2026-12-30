#!/usr/bin/env python3
"""Analyze agent conversation transcripts for BunnyHopper and C compile/runtime mistakes.

Designed to produce reproducible baseline and follow-up metrics (e.g. before/after
language, stdlib, and diagnostic improvements tracked in issues #238-#241).

Usage:
    python3 tools/analyze_transcript_errors.py --days 14
    python3 tools/analyze_transcript_errors.py --days 0          # all transcripts
    python3 tools/analyze_transcript_errors.py --since 2027-01-01 --json > after.json
"""

import argparse
import datetime
import glob
import json
import os
import re
import sys
import time
from collections import Counter, defaultdict

BHOP_ERR_RE = re.compile(r"([^\s:]+\.bhop):(\d+):(\d+):\s+error\[([a-z0-9-]+)\]:\s+(.+)")
C_ERR_RE = re.compile(r"([^\s:]+\.[ch]):(\d+):(\d+):\s+(error|warning):\s+(.+)")
C_ERR_NOCOL_RE = re.compile(r"([^\s:]+\.[ch]):(\d+):\s+(error|warning):\s+(.+)")
PANIC_RE = re.compile(r"panic\[([a-z0-9-]+)\]:\s+(.+)")
AT_RE = re.compile(r"^\s+at\s+([^\s:]+\.bhop):(\d+):(\d+)")
C_CRASH_RE = re.compile(
    r"(Segmentation fault|SIGSEGV|SIGABRT|SIGBUS|Abort trap|AddressSanitizer|"
    r"UndefinedBehaviorSanitizer|Assertion .* failed|double free|"
    r"heap-buffer-overflow|stack-buffer-overflow|use-after-free)",
    re.IGNORECASE,
)

KW_RE = re.compile(r"`([a-z_]+)` is a reserved keyword")
FOUND_RE = re.compile(r"expected ([^,]+), found `([^`]+)`")
NO_FIELD_RE = re.compile(r"`([^`]+)` has no (?:field or method|method|field|variant) `([^`]+)`")
NOT_DECL_RE = re.compile(r"`([^`]+)` is not declared")

EDIT_TOOLS = {
    "edit_file",
    "write_file",
    "replace_file_content",
    "multi_replace_file_content",
    "write_to_file",
}


def unquote(val):
    if isinstance(val, str) and len(val) >= 2 and val[0] == '"' and val[-1] == '"':
        try:
            return json.loads(val)
        except Exception:
            return val[1:-1]
    return val


def classify_path(path):
    if not path or not isinstance(path, str):
        return None
    p = path.replace("\\", "/")
    if (p.endswith(".c") or p.endswith(".h")) and (
        "bootstrap/" in p or "/runtime/" in p or p.startswith("src/") or p.startswith("runtime/")
    ):
        return "c_compiler"
    if p.endswith(".bhop") and "pkg/compiler/" in p:
        return "bhop_compiler"
    if p.endswith(".bhop") and "tests/conformance/" not in p and "negative.bhop" not in p:
        return "bhop_other"
    return None


def count_edit_lines(tool_name, args):
    if tool_name in ("write_file", "write_to_file"):
        c = unquote(args.get("Content") or args.get("CodeContent") or "")
        return max(len(c.splitlines()), 1) if isinstance(c, str) else 1
    if tool_name in ("edit_file", "replace_file_content", "multi_replace_file_content"):
        tot = 0
        edits = args.get("Edits") or args.get("ReplacementChunks")
        if isinstance(edits, str):
            try:
                edits = json.loads(edits)
            except Exception:
                edits = None
        if isinstance(edits, list):
            for e in edits:
                rep = unquote(e.get("Replacement") or e.get("ReplacementContent") or "")
                tot += len(rep.splitlines()) if isinstance(rep, str) else 1
        else:
            rep = unquote(args.get("Replacement") or args.get("ReplacementContent") or "")
            tot += len(rep.splitlines()) if isinstance(rep, str) else 1
        return max(tot, 1)
    return 0


def categorize_c_err(msg):
    m = msg.lower()
    if "undeclared" in m or "implicit declaration" in m or "unknown type name" in m:
        return "undefined-name"
    if "no member named" in m or "has no member" in m:
        return "unknown-member"
    if "incompatible" in m or "invalid operands" in m or ("passing" in m and "to parameter" in m):
        return "type-mismatch"
    if "too few arguments" in m or "too many arguments" in m:
        return "arity-mismatch"
    if "unused" in m:
        return "unused-werror"
    if "expected" in m or "stray" in m or "parse error" in m:
        return "syntax-error"
    if "sign" in m or "comparison of integers" in m or "conversion" in m or "format" in m:
        return "sign-conv-format-werror"
    if "uninitialized" in m:
        return "uninitialized-werror"
    if "redefinition" in m or "conflicting types" in m or "duplicate" in m:
        return "redefinition"
    if "control reaches end" in m or "non-void function" in m:
        return "missing-return-werror"
    if "discards" in m or "const" in m:
        return "const-qual"
    return "other"


def parse_date(s):
    return datetime.datetime.strptime(s, "%Y-%m-%d").timestamp()


def analyze(brain_dir, since_ts=None, until_ts=None):
    all_paths = sorted(
        glob.glob(os.path.join(brain_dir, "*", ".system_generated", "logs", "transcript.jsonl"))
    )
    selected = []
    for p in all_paths:
        mt = os.stat(p).st_mtime
        if since_ts is not None and mt < since_ts:
            continue
        if until_ts is not None and mt > until_ts:
            continue
        selected.append((mt, p))

    cohorts = {
        "c_compiler": defaultdict(int),
        "bhop_compiler": defaultdict(int),
        "bhop_all": defaultdict(int),
    }
    bhop_slugs = Counter()
    bhop_comp_slugs = Counter()
    c_cats = Counter()
    syntax_msgs = Counter()
    syntax_kw = Counter()
    unknown_member_msgs = Counter()
    unknown_member_by_owner = defaultdict(Counter)
    undefined_ident = Counter()
    bhop_panics = Counter()
    bhop_comp_panics = Counter()
    c_crashes = Counter()

    for mt, p in selected:
        full_p = p.replace("transcript.jsonl", "transcript_full.jsonl")
        use_p = full_p if os.path.exists(full_p) else p

        seen_c = set()
        seen_bc = set()
        seen_ba = set()
        seen_bp = set()
        seen_bcp = set()
        seen_cc = set()
        last_cmd = ""
        touched_c = False
        touched_bc = False
        touched_ba = False

        with open(use_p, "r", errors="replace") as f:
            for line in f:
                if not line.strip():
                    continue
                try:
                    rec = json.loads(line)
                except Exception:
                    continue

                if rec.get("type") == "PLANNER_RESPONSE":
                    for tc in rec.get("tool_calls") or []:
                        name = tc.get("name")
                        args = tc.get("args") or tc.get("arguments") or {}
                        if isinstance(args, str):
                            try:
                                args = json.loads(args)
                            except Exception:
                                args = {}
                        if name in EDIT_TOOLS:
                            fp = unquote(args.get("Path") or args.get("TargetFile") or "")
                            cls = classify_path(fp)
                            nlines = count_edit_lines(name, args)
                            if cls == "c_compiler":
                                touched_c = True
                                cohorts["c_compiler"]["edits"] += 1
                                cohorts["c_compiler"]["lines"] += nlines
                            elif cls == "bhop_compiler":
                                touched_bc = True
                                touched_ba = True
                                cohorts["bhop_compiler"]["edits"] += 1
                                cohorts["bhop_compiler"]["lines"] += nlines
                                cohorts["bhop_all"]["edits"] += 1
                                cohorts["bhop_all"]["lines"] += nlines
                            elif cls == "bhop_other":
                                touched_ba = True
                                cohorts["bhop_all"]["edits"] += 1
                                cohorts["bhop_all"]["lines"] += nlines
                        elif name == "run_command":
                            cmd = unquote(args.get("CommandLine") or "")
                            last_cmd = cmd if isinstance(cmd, str) else ""
                    continue

                content = rec.get("content")
                if not isinstance(content, str):
                    continue

                ec = rec.get("exit_code")
                is_failed_cmd = ec is not None and ec != 0
                is_failed_text = (
                    "Command exited with code " in content
                    and "Command exited with code 0" not in content
                )
                is_old_build_err = (
                    ec is None
                    and rec.get("type") == "GENERIC"
                    and any(k in last_cmd for k in ("make", "cc ", "clang", "bhopc"))
                    and (": error:" in content or ": error[" in content)
                )
                if not (is_failed_cmd or is_failed_text or is_old_build_err):
                    continue
                if last_cmd.lstrip().startswith(("rg ", "grep ", "git ")):
                    continue

                lines = content.splitlines()
                had_c = False
                had_bc = False
                had_ba = False

                for idx, ln in enumerate(lines):
                    bm = BHOP_ERR_RE.search(ln)
                    if bm:
                        fpath, lno, col, slug, msg = bm.groups()
                        if "tests/conformance/" in fpath or "negative.bhop" in fpath:
                            continue
                        norm_fp = fpath.replace("\\", "/")
                        msg = msg.strip()
                        key = (os.path.basename(norm_fp), lno, slug, msg)
                        is_comp = "pkg/compiler/" in norm_fp

                        if is_comp:
                            had_bc = True
                            if key not in seen_bc:
                                seen_bc.add(key)
                                cohorts["bhop_compiler"]["errors"] += 1
                                bhop_comp_slugs[slug] += 1

                        had_ba = True
                        if key not in seen_ba:
                            seen_ba.add(key)
                            cohorts["bhop_all"]["errors"] += 1
                            bhop_slugs[slug] += 1

                            if slug == "syntax-error":
                                syntax_msgs[msg] += 1
                                km = KW_RE.search(msg)
                                if km:
                                    syntax_kw[km.group(1)] += 1
                                fm = FOUND_RE.search(msg)
                                if fm:
                                    exp, fnd = fm.groups()
                                    if fnd in ("{", "let", "where", "mut", "out", "scope", "edit", "asm", "volatile", "null"):
                                        syntax_kw[f"found `{fnd}` (exp {exp})"] += 1
                            elif slug == "unknown-member":
                                unknown_member_msgs[msg] += 1
                                nm = NO_FIELD_RE.search(msg)
                                if nm:
                                    unknown_member_by_owner[nm.group(1)][nm.group(2)] += 1
                            elif slug == "undefined-name":
                                dm = NOT_DECL_RE.search(msg)
                                if dm:
                                    undefined_ident[dm.group(1)] += 1
                        continue

                    cm = C_ERR_RE.search(ln)
                    if not cm:
                        cm2 = C_ERR_NOCOL_RE.search(ln)
                        if cm2:
                            fpath, lno, sev, msg = cm2.groups()
                            cm = (fpath, lno, "0", sev, msg)
                    else:
                        cm = cm.groups()
                    if cm:
                        fpath, lno, col, sev, msg = cm
                        norm_fp = fpath.replace("\\", "/")
                        if "/tmp/" in norm_fp or "build/cache" in norm_fp or "bhopc_c_" in norm_fp:
                            continue
                        if not ("src/" in norm_fp or "bootstrap/" in norm_fp or "runtime/" in norm_fp):
                            continue
                        if sev == "warning" and "[-Werror" not in msg and "error:" not in content:
                            continue
                        had_c = True
                        key = (os.path.basename(norm_fp), lno, sev, msg.strip())
                        if key not in seen_c:
                            seen_c.add(key)
                            cohorts["c_compiler"]["errors"] += 1
                            c_cats[categorize_c_err(msg)] += 1
                        continue

                    pm = PANIC_RE.search(ln)
                    if pm:
                        pkind, pmsg = pm.groups()
                        if idx + 1 < len(lines):
                            am = AT_RE.match(lines[idx + 1])
                            if am:
                                loc = f"{os.path.basename(am.group(1))}:{am.group(2)}"
                                pkey = (loc, pkind, pmsg.strip())
                                if pkey not in seen_bp:
                                    seen_bp.add(pkey)
                                    bhop_panics[pkind] += 1
                                if "pkg/compiler/" in lines[idx + 1] and pkey not in seen_bcp:
                                    seen_bcp.add(pkey)
                                    bhop_comp_panics[pkind] += 1
                        continue

                    if touched_c:
                        crm = C_CRASH_RE.search(ln)
                        if crm:
                            ck = crm.group(1).lower()
                            ckey = (ck, ln.strip()[:80])
                            if ckey not in seen_cc:
                                seen_cc.add(ckey)
                                c_crashes[ck] += 1

                if had_c:
                    cohorts["c_compiler"]["failed_builds"] += 1
                if had_bc:
                    cohorts["bhop_compiler"]["failed_builds"] += 1
                if had_ba:
                    cohorts["bhop_all"]["failed_builds"] += 1

        if touched_c:
            cohorts["c_compiler"]["convs"] += 1
        if touched_bc:
            cohorts["bhop_compiler"]["convs"] += 1
        if touched_ba:
            cohorts["bhop_all"]["convs"] += 1

    def rates(d):
        ed = d["edits"]
        ln = d["lines"]
        return {
            "convs": d["convs"],
            "edits": ed,
            "lines": ln,
            "failed_builds": d["failed_builds"],
            "errors": d["errors"],
            "errors_per_100_edits": round(d["errors"] * 100.0 / ed, 1) if ed else 0.0,
            "errors_per_1k_lines": round(d["errors"] * 1000.0 / ln, 1) if ln else 0.0,
            "failed_builds_per_100_edits": round(d["failed_builds"] * 100.0 / ed, 1) if ed else 0.0,
        }

    mtimes = [mt for mt, _ in selected]
    span = (
        [
            time.strftime("%Y-%m-%d", time.localtime(min(mtimes))),
            time.strftime("%Y-%m-%d", time.localtime(max(mtimes))),
        ]
        if mtimes
        else ["", ""]
    )

    return {
        "conversations_scanned": len(selected),
        "date_span": span,
        "cohorts": {k: rates(v) for k, v in cohorts.items()},
        "bhop_all_top_slugs": bhop_slugs.most_common(25),
        "bhop_compiler_top_slugs": bhop_comp_slugs.most_common(20),
        "c_compiler_categories": c_cats.most_common(15),
        "syntax_top_messages": syntax_msgs.most_common(20),
        "syntax_keywords": syntax_kw.most_common(20),
        "unknown_member_top_messages": unknown_member_msgs.most_common(25),
        "unknown_member_top_owners": [
            (owner, sum(ctr.values()), ctr.most_common(6))
            for owner, ctr in sorted(
                unknown_member_by_owner.items(), key=lambda x: -sum(x[1].values())
            )[:20]
        ],
        "undefined_top_identifiers": undefined_ident.most_common(25),
        "bhop_panics": bhop_panics.most_common(10),
        "bhop_compiler_panics": bhop_comp_panics.most_common(10),
        "c_crashes": c_crashes.most_common(10),
    }


def print_text(res):
    print(
        f"Scanned {res['conversations_scanned']} conversations "
        f"({res['date_span'][0]} .. {res['date_span'][1]})"
    )
    print()
    print(
        f"{'Cohort':<16} {'Convs':>5} {'Edits':>6} {'Lines':>8} {'FailBld':>7} "
        f"{'Errors':>7} {'Err/100Ed':>10} {'Err/1kLn':>9} {'Fail/100Ed':>10}"
    )
    for name in ("c_compiler", "bhop_compiler", "bhop_all"):
        c = res["cohorts"][name]
        print(
            f"{name:<16} {c['convs']:5d} {c['edits']:6d} {c['lines']:8d} {c['failed_builds']:7d} "
            f"{c['errors']:7d} {c['errors_per_100_edits']:10.1f} {c['errors_per_1k_lines']:9.1f} "
            f"{c['failed_builds_per_100_edits']:10.1f}"
        )

    print("\n=== Top BunnyHopper Error Slugs (all .bhop) ===")
    for slug, cnt in res["bhop_all_top_slugs"][:20]:
        print(f"  {cnt:4d}  {slug}")

    print("\n=== Top C Compiler Error Categories ===")
    for cat, cnt in res["c_compiler_categories"]:
        print(f"  {cnt:4d}  {cat}")

    print("\n=== Top Syntax Keyword / Token Collisions ===")
    for kw, cnt in res["syntax_keywords"][:15]:
        print(f"  {cnt:4d}  {kw}")

    print("\n=== Top unknown-member Owners ===")
    for owner, tot, top_m in res["unknown_member_top_owners"][:15]:
        mstr = ", ".join(f"{k}({v})" for k, v in top_m)
        print(f"  {tot:4d}  {owner}: {mstr}")

    print("\n=== Runtime Failures ===")
    print("  C crashes:", res["c_crashes"])
    print("  BunnyHopper panics (all):", res["bhop_panics"])
    print("  BunnyHopper panics (pkg/compiler):", res["bhop_compiler_panics"])


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--brain-dir",
        default=os.path.expanduser("~/.gemini/antigravity-cli/brain"),
        help="Path to Antigravity brain directory containing conversation transcripts.",
    )
    ap.add_argument(
        "--days",
        type=float,
        default=14.0,
        help="Only include transcripts modified within the last N days (0 = all time).",
    )
    ap.add_argument("--since", help="Only include transcripts on/after YYYY-MM-DD.")
    ap.add_argument("--until", help="Only include transcripts on/before YYYY-MM-DD.")
    ap.add_argument("--json", action="store_true", help="Emit machine-readable JSON.")
    args = ap.parse_args()

    since_ts = None
    if args.since:
        since_ts = parse_date(args.since)
    elif args.days > 0:
        since_ts = time.time() - args.days * 86400.0
    until_ts = parse_date(args.until) + 86399.0 if args.until else None

    res = analyze(args.brain_dir, since_ts=since_ts, until_ts=until_ts)
    if args.json:
        json.dump(res, sys.stdout, indent=2)
        print()
    else:
        print_text(res)


if __name__ == "__main__":
    main()
