#!/usr/bin/env python3
"""Run all 7 BunnyHopper vs. Rust benchmark suites and emit a standardized Markdown report.

Measures for each suite:
  1. Runtime speed (geometric mean of relative speed: >1.0x means BunnyHopper is faster)
  2. Clean build time (wall-clock seconds for BunnyHopper --opt=3 --backend=native vs. Rust --release)
  3. Artifacts on disk (total MiB produced by a clean build)

Usage:
  python3 tools/bench/report.py
  python3 tools/bench/report.py --compiler ./build/bhopc --repeats 7
  python3 tools/bench/report.py --suites algorithms,bfs,digest --json build/bench-report.json
"""
import argparse
import json
import math
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

from backends import add_style_option, styled_source

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

ALL_SUITES = ("algorithms", "bfs", "digest", "graph", "json", "regex", "kv")

SUITE_META = {
    "algorithms": {
        "title": "Algorithms",
        "bhop_src": HERE / "algorithms/main.bhop",
        "rust_kind": "rustc",
        "rust_src": HERE / "algorithms/main.rs",
    },
    "bfs": {
        "title": "BFS maze",
        "bhop_src": HERE / "bfs/main.bhop",
        "rust_kind": "rustc",
        "rust_src": HERE / "bfs/main.rs",
    },
    "digest": {
        "title": "Digest (`pkg/digest` vs. RustCrypto/blake3)",
        "bhop_src": HERE / "digest_bench",
        "rust_kind": "cargo",
        "rust_manifest": HERE / "rust_digest_bench/Cargo.toml",
    },
    "graph": {
        "title": "Graph mutation",
        "bhop_src": HERE / "graph/main.bhop",
        "rust_kind": "rustc",
        "rust_src": HERE / "graph/main.rs",
    },
    "json": {
        "title": "JSON (`pkg/json` vs. `serde_json`)",
        "bhop_src": HERE / "json_codec",
        "rust_kind": "cargo",
        "rust_manifest": HERE / "serde_json_bench/Cargo.toml",
    },
    "regex": {
        "title": "Regex (`pkg/re` vs. `regex`)",
        "bhop_src": HERE / "re_bench",
        "rust_kind": "cargo",
        "rust_manifest": HERE / "rust_regex_bench/Cargo.toml",
    },
    "kv": {
        "title": "KV server (RESP2)",
        "bhop_src": HERE / "kv_server",
        "rust_kind": "cargo",
        "rust_manifest": HERE / "rust_kv_bench/Cargo.toml",
    },
}


def dir_size_bytes(path: Path) -> int:
    if not path.exists():
        return 0
    if path.is_file() or path.is_symlink():
        try:
            return path.stat().st_size
        except OSError:
            return 0
    total = 0
    for root, _, files in os.walk(path):
        for name in files:
            fp = Path(root) / name
            try:
                if not fp.is_symlink():
                    total += fp.stat().st_size
            except OSError:
                pass
    return total


def geomean(values):
    if not values:
        return 0.0
    return math.exp(sum(math.log(v) for v in values) / len(values))


def measure_clean_builds(suite: str, compiler: Path, backend: str, env: dict, style="baseline"):
    """Measure clean wall-clock build time and disk footprint for BunnyHopper and Rust."""
    meta = SUITE_META[suite]
    exe_suffix = ".exe" if os.name == "nt" else ""

    with TemporaryDirectory(prefix=f"bhop-report-build-{suite}-") as td:
        work = Path(td)
        bhop_dir = work / "bhop"
        bhop_dir.mkdir()
        bhop_exe = bhop_dir / ("bench" + exe_suffix)
        bhop_cmd = [
            str(compiler), "build", str(styled_source(suite, meta["bhop_src"], style)),
            "--opt=3", f"--backend={backend}", "-o", str(bhop_exe),
        ]
        if backend == "c":
            bhop_cmd.append(f"--cache={bhop_dir / 'cache'}")
        t0 = time.perf_counter()
        subprocess.run(bhop_cmd, env=env, cwd=ROOT, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        bhop_build_s = time.perf_counter() - t0
        bhop_bytes = dir_size_bytes(bhop_dir)

        rust_dir = work / "rust"
        rust_dir.mkdir()
        if meta["rust_kind"] == "rustc":
            rust_exe = rust_dir / ("bench" + exe_suffix)
            rust_cmd = ["rustc", "--edition=2021", "-C", "opt-level=3", str(meta["rust_src"]), "-o", str(rust_exe)]
            t0 = time.perf_counter()
            subprocess.run(rust_cmd, env=env, cwd=ROOT, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            rust_build_s = time.perf_counter() - t0
            rust_bytes = dir_size_bytes(rust_dir)
        else:
            manifest = meta["rust_manifest"]
            target_dir = rust_dir / "target"
            rust_env = dict(env)
            rust_env["CARGO_TARGET_DIR"] = str(target_dir)
            rust_cmd = ["cargo", "build", "--release", "--manifest-path", str(manifest)]
            if (manifest.parent / "Cargo.lock").exists():
                rust_cmd.insert(2, "--locked")
            t0 = time.perf_counter()
            subprocess.run(rust_cmd, env=rust_env, cwd=ROOT, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            rust_build_s = time.perf_counter() - t0
            rust_bytes = dir_size_bytes(target_dir)

    return {
        "bhop_build_s": bhop_build_s,
        "rust_build_s": rust_build_s,
        "bhop_bytes": bhop_bytes,
        "rust_bytes": rust_bytes,
    }


def run_suite_workloads(suite: str, compiler: Path, backend: str, repeats: int | None, env: dict, style="baseline"):
    """Run one comparison runner and return list of {name, bhop_val, rust_val, unit, speedup}."""
    bhop_key = "bhop" if backend == "c" else "bhop-native"
    base_cmd = [sys.executable]

    if suite == "algorithms":
        cmd = base_cmd + [str(HERE / "algorithm_compare.py"), "--compiler", str(compiler), f"--backend={backend}", f"--style={style}", "--json"]
        if repeats is not None:
            cmd += ["--repeats", str(repeats)]
        out = subprocess.check_output(cmd, env=env, cwd=ROOT, text=True)
        data = json.loads(out)
        rows = []
        for case, impls in data["samples_ns"].items():
            b_ms = statistics.median(impls[backend]) / 1e6
            r_ms = statistics.median(impls["rust"]) / 1e6
            rows.append({"name": case, "bhop": b_ms, "rust": r_ms, "unit": "ms", "speedup": r_ms / b_ms})
        return rows

    if suite == "bfs":
        cmd = base_cmd + [str(HERE / "bfs_compare.py"), "--compiler", str(compiler), f"--backend={backend}", f"--style={style}", "--json"]
        if repeats is not None:
            cmd += ["--repeats", str(repeats)]
        out = subprocess.check_output(cmd, env=env, cwd=ROOT, text=True)
        data = json.loads(out)
        b_ms = data["medians_ms"][bhop_key]
        r_ms = data["medians_ms"]["rust"]
        return [{"name": "maze-11x9", "bhop": b_ms, "rust": r_ms, "unit": "ms", "speedup": r_ms / b_ms}]

    if suite == "digest":
        cmd = base_cmd + [str(HERE / "digest_compare.py"), "--compiler", str(compiler), f"--backend={backend}", f"--style={style}"]
        if repeats is not None:
            cmd += ["--repeats", str(repeats)]
        out = subprocess.check_output(cmd, env=env, cwd=ROOT, text=True)
        rows = []
        header_cols = None
        for line in out.splitlines():
            parts = line.split()
            if not parts:
                continue
            if parts[0] == "workload":
                header_cols = parts
                continue
            if header_cols is not None and len(parts) >= 3:
                try:
                    r_idx = header_cols.index("rust")
                    b_idx = header_cols.index(bhop_key)
                    r_ms = float(parts[r_idx])
                    b_ms = float(parts[b_idx])
                    rows.append({"name": parts[0], "bhop": b_ms, "rust": r_ms, "unit": "ms", "speedup": r_ms / b_ms})
                except (ValueError, IndexError):
                    pass
        if not rows:
            raise RuntimeError(f"failed to parse digest_compare.py output:\n{out}")
        return rows

    if suite == "graph":
        cmd = base_cmd + [str(HERE / "graph_compare.py"), "--compiler", str(compiler), f"--backend={backend}", f"--style={style}"]
        if repeats is not None:
            cmd += ["--repeats", str(repeats)]
        out = subprocess.check_output(cmd, env=env, cwd=ROOT, text=True)
        by_case = {}
        for line in out.splitlines():
            parts = line.split()
            if len(parts) >= 3 and parts[0] in ("ring", "hub"):
                by_case.setdefault(parts[0], {})[parts[1]] = float(parts[2])
        rows = []
        for case, impls in by_case.items():
            b_ms = impls[bhop_key]
            r_ms = impls["rust"]
            rows.append({"name": case, "bhop": b_ms, "rust": r_ms, "unit": "ms", "speedup": r_ms / b_ms})
        if not rows:
            raise RuntimeError(f"failed to parse graph_compare.py output:\n{out}")
        return rows

    if suite == "json":
        cmd = base_cmd + [str(HERE / "json_compare.py"), "--compiler", str(compiler), f"--backend={backend}", f"--style={style}", "--json"]
        if repeats is not None:
            cmd += ["--repeats", str(repeats)]
        out = subprocess.check_output(cmd, env=env, cwd=ROOT, text=True)
        data = json.loads(out)
        grouped = {}
        for r in data["timings"]:
            key = f"{r['case']}/{r['representation']}/{r['mode']}"
            grouped.setdefault(key, {})[r["language"]] = r["median_ms"]
        rows = []
        for key, impls in grouped.items():
            b_ms = impls[bhop_key]
            r_ms = impls["serde_json"]
            rows.append({"name": key, "bhop": b_ms, "rust": r_ms, "unit": "ms", "speedup": r_ms / b_ms})
        return rows

    if suite == "regex":
        cmd = base_cmd + [str(HERE / "re_compare.py"), "--compiler", str(compiler), f"--backend={backend}", f"--style={style}"]
        if repeats is not None:
            cmd += ["--repeats", str(repeats)]
        out = subprocess.check_output(cmd, env=env, cwd=ROOT, text=True)
        rows = []
        for line in out.splitlines():
            parts = line.split()
            if len(parts) >= 6 and parts[0] == bhop_key:
                name = f"{parts[1]}/{parts[2]}"
                b_ms = float(parts[3])
                r_ms = float(parts[4])
                rows.append({"name": name, "bhop": b_ms, "rust": r_ms, "unit": "ms", "speedup": r_ms / b_ms})
        if not rows:
            raise RuntimeError(f"failed to parse re_compare.py output:\n{out}")
        return rows

    if suite == "kv":
        cmd = base_cmd + [str(HERE / "kv_compare.py"), "--compiler", str(compiler), f"--backend={backend}", f"--style={style}"]
        if repeats is not None:
            cmd += ["--repeats", str(repeats)]
        out = subprocess.check_output(cmd, env=env, cwd=ROOT, text=True)
        rows = []
        pat = re.compile(r"^\|\s*" + re.escape(bhop_key) + r"\s*\|\s*`([^`]+)`\s*\|\s*([0-9,]+)\s*\|\s*([0-9,]+)\s*\|")
        for line in out.splitlines():
            m = pat.match(line.strip())
            if m:
                name = m.group(1)
                b_ops = float(m.group(2).replace(",", ""))
                r_ops = float(m.group(3).replace(",", ""))
                rows.append({"name": name, "bhop": b_ops, "rust": r_ops, "unit": "ops/s", "speedup": b_ops / r_ops})
        if not rows:
            raise RuntimeError(f"failed to parse kv_compare.py output:\n{out}")
        return rows

    raise ValueError(f"unknown suite {suite!r}")


def format_markdown(report: dict) -> str:
    lines = []
    meta = report["meta"]
    lines.append(f"BunnyHopper style: `{meta['style']}`. Measured on {meta['host']} (`{meta['compiler_version']}`, `--opt=3 --backend={meta['backend']}`) vs. `{meta['rustc_version']}` (`-C opt-level=3` / `cargo build --release`) across all {len(report['suites'])} benchmark suites ({report['overall']['workloads']} workloads):")
    lines.append("")
    lines.append("| Suite | Workloads | Runtime speed (BunnyHopper vs. Rust)* | Clean build (BunnyHopper / Rust) | Artifacts on disk (BunnyHopper / Rust) |")
    lines.append("|---|---:|---:|---:|---:|")
    for s in report["suites"]:
        b_mib = s["build"]["bhop_bytes"] / (1024 * 1024)
        r_mib = s["build"]["rust_bytes"] / (1024 * 1024)
        lines.append(
            f"| {s['title']} | {len(s['workloads'])} | {s['geomean_speedup']:.2f}x "
            f"| {s['build']['bhop_build_s']:.2f} s / {s['build']['rust_build_s']:.2f} s "
            f"| {b_mib:.1f} MiB / {r_mib:.1f} MiB |"
        )
    ov = report["overall"]
    ob_mib = ov["bhop_bytes"] / (1024 * 1024)
    or_mib = ov["rust_bytes"] / (1024 * 1024)
    build_ratio = ov["rust_build_s"] / ov["bhop_build_s"] if ov["bhop_build_s"] > 0 else 0.0
    size_ratio = ov["rust_bytes"] / ov["bhop_bytes"] if ov["bhop_bytes"] > 0 else 0.0
    verdict = f"{ov['geomean_speedup']:.2f}x faster" if ov["geomean_speedup"] >= 1.0 else f"{ov['geomean_speedup']:.2f}x"
    lines.append(
        f"| **Overall** | **{ov['workloads']}** | **{verdict}** "
        f"| **{ov['bhop_build_s']:.2f} s / {ov['rust_build_s']:.2f} s ({build_ratio:.1f}x faster)** "
        f"| **{ob_mib:.1f} MiB / {or_mib:.1f} MiB ({size_ratio:.1f}x smaller)** |"
    )
    lines.append("")
    lines.append(
        f"Range across individual workloads: **{ov['min_speedup']:.2f}x** (`{ov['min_workload']}`) "
        f"to **{ov['max_speedup']:.2f}x** (`{ov['max_workload']}`)."
    )
    lines.append("")
    lines.append("### Per-workload breakdown")
    lines.append("")
    lines.append("| Suite | Workload | BunnyHopper | Rust | Speedup (BH vs. Rust) |")
    lines.append("|---|---|---:|---:|---:|")
    for s in report["suites"]:
        for w in s["workloads"]:
            if w["unit"] == "ops/s":
                b_str = f"{w['bhop']:,.0f} ops/s"
                r_str = f"{w['rust']:,.0f} ops/s"
            else:
                b_str = f"{w['bhop']:.3f} ms"
                r_str = f"{w['rust']:.3f} ms"
            lines.append(f"| {s['id']} | `{w['name']}` | {b_str} | {r_str} | {w['speedup']:.2f}x |")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--compiler", type=Path, default=ROOT / "build/bhopc",
                    help="path to bhopc compiler (default: build/bhopc)")
    add_style_option(ap)
    ap.add_argument("--backend", choices=("native", "c"), default="native",
                    help="BunnyHopper backend to benchmark (default: native)")
    ap.add_argument("--repeats", type=int, default=None,
                    help="override repeat count passed to every suite runner")
    ap.add_argument("--suites", default=",".join(ALL_SUITES),
                    help=f"comma-separated suites to run (default: {','.join(ALL_SUITES)})")
    ap.add_argument("--json", type=Path, default=None,
                    help="optional path to write raw JSON report")
    args = ap.parse_args()

    compiler = args.compiler.resolve()
    if not compiler.exists():
        ap.error(f"compiler not found: {compiler} (run `make -j4` first)")

    suites = [s.strip() for s in args.suites.split(",") if s.strip()]
    for s in suites:
        if s not in SUITE_META:
            ap.error(f"unknown suite {s!r}; choose from {', '.join(ALL_SUITES)}")

    env = dict(os.environ)
    env.setdefault("BHOPC_STD", str(ROOT / "lib/std"))
    env.setdefault("BHOPC_RUNTIME", str(ROOT / "runtime"))

    bhopc_ver = subprocess.check_output([str(compiler), "--version"], text=True, env=env).strip()
    rustc_ver = subprocess.check_output(["rustc", "--version"], text=True, env=env).strip()
    host = f"{platform.system()} {platform.machine()}"

    suite_results = []
    all_speedups = []
    min_pair = None
    max_pair = None

    for s in suites:
        print(f"[{s}] measuring clean build...", file=sys.stderr, flush=True)
        build_info = measure_clean_builds(s, compiler, args.backend, env, args.style)
        print(f"[{s}] running workloads...", file=sys.stderr, flush=True)
        workloads = run_suite_workloads(s, compiler, args.backend, args.repeats, env, args.style)
        sp = [w["speedup"] for w in workloads]
        gm = geomean(sp)
        for w in workloads:
            all_speedups.append(w["speedup"])
            label = f"{s}/{w['name']}"
            if min_pair is None or w["speedup"] < min_pair[0]:
                min_pair = (w["speedup"], label)
            if max_pair is None or w["speedup"] > max_pair[0]:
                max_pair = (w["speedup"], label)
        suite_results.append({
            "id": s,
            "title": SUITE_META[s]["title"],
            "build": build_info,
            "workloads": workloads,
            "geomean_speedup": gm,
        })
        print(f"[{s}] done: {len(workloads)} workloads, geomean {gm:.2f}x", file=sys.stderr, flush=True)

    overall = {
        "workloads": len(all_speedups),
        "geomean_speedup": geomean(all_speedups),
        "bhop_build_s": sum(s["build"]["bhop_build_s"] for s in suite_results),
        "rust_build_s": sum(s["build"]["rust_build_s"] for s in suite_results),
        "bhop_bytes": sum(s["build"]["bhop_bytes"] for s in suite_results),
        "rust_bytes": sum(s["build"]["rust_bytes"] for s in suite_results),
        "min_speedup": min_pair[0] if min_pair else 0.0,
        "min_workload": min_pair[1] if min_pair else "",
        "max_speedup": max_pair[0] if max_pair else 0.0,
        "max_workload": max_pair[1] if max_pair else "",
    }

    report = {
        "meta": {
            "host": host,
            "platform": platform.platform(),
            "compiler": str(compiler),
            "compiler_version": bhopc_ver,
            "rustc_version": rustc_ver,
            "backend": args.backend, "style": args.style,
            "repeats": args.repeats,
        },
        "suites": suite_results,
        "overall": overall,
    }

    if args.json is not None:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(format_markdown(report))


if __name__ == "__main__":
    main()
