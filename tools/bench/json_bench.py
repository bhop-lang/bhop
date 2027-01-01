#!/usr/bin/env python3
"""On-demand native pkg/json benchmark; not a test-suite entry point."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import random
import statistics
import subprocess
import sys
import tempfile

import json_documents as docs

ROOT = Path(__file__).resolve().parents[2]


def same_json(a, b):
    # In particular, True must not compare equal to 1.
    if type(a) is not type(b):
        return False
    if isinstance(a, list):
        return len(a) == len(b) and all(same_json(x, y) for x, y in zip(a, b))
    if isinstance(a, dict):
        return a.keys() == b.keys() and all(same_json(a[k], b[k]) for k in a)
    return a == b


def codec_case(case):
    # Both string datasets exercise the same typed and dynamic codec entry points.
    return "strings" if case == "long-strings" else case


def fixtures(n):
    long_text = "item λ café 東京 😀 no escapes " * 150
    return {
        "numbers": [i % 2001 - 1000 for i in range(n * 30)],
        "strings": [f'item-{i}: λ café 東京 😀 quote" slash\\ line\n tab\t'
                    for i in range(n * 4)],
        "long-strings": [long_text + str(i) for i in range(max(1, n * 256 // 4000))],
        "records": [{"id": i, "name": f"user-{i}", "active": i % 3 != 0,
                     "tags": ["alpha", "beta", f"g{i % 16}"],
                     "meta": {"score": i % 1000 - 500, "city": "Helsinki 東京"},
                     "body": 'λ café quote" backslash\\ newline\n'} for i in range(n)],
    }


def prepare_inputs(work, args):
    if args.real_world:
        documents = docs.documents(args.fixture_dir)
        values = {case: json.loads(raw) for case, raw in documents.items()}
    else:
        values = fixtures(args.elements)
    manifest = {}
    for case, value in values.items():
        if args.real_world:
            raw = documents[case]
            count = len(value[docs.ARRAY_KEYS[case]])
        else:
            raw = json.dumps(value, ensure_ascii=False, separators=(",", ":")).encode()
            count = len(value)
        (work / f"{case}.json").write_bytes(raw)
        manifest[case] = {"bytes": len(raw), "elements": count,
                          "sha256": hashlib.sha256(raw).hexdigest()}
    return values, manifest


def valid_output(case, representation, value, raw):
    result = json.loads(raw)
    if case in docs.HASHES:
        return docs.matches(value, result, representation == "typed")
    return same_json(result, value)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--compiler", type=Path, default=ROOT / "build/bhopc")
    ap.add_argument("--elements", type=int, default=4000,
                    help="record count; numbers 30x, strings 4x, long strings 256 at the default size")
    ap.add_argument("--repeats", type=int, default=5)
    ap.add_argument("--batch-ms", type=float, default=250)
    ap.add_argument("--cpu", type=int, help="optional Linux CPU affinity, inherited by children")
    ap.add_argument("--json", action="store_true", help="emit metadata and samples as JSON")
    docs.add_options(ap)
    args = ap.parse_args()
    args.real_world = args.real_world or args.fixture_dir is not None
    if args.elements < 1 or args.repeats < 1 or not math.isfinite(args.batch_ms) or args.batch_ms <= 0:
        ap.error("elements, repeats and batch-ms must be positive and finite")
    compiler = args.compiler.resolve()
    if not compiler.is_file() or not os.access(compiler, os.X_OK):
        ap.error(f"compiler is not executable: {compiler}; build it with make -C bootstrap")
    if args.cpu is not None:
        if not hasattr(os, "sched_setaffinity"):
            ap.error("--cpu requires Linux sched_setaffinity")
        os.sched_setaffinity(0, {args.cpu})
    env = dict(os.environ)
    env.setdefault("BHOPC_STD", str(ROOT / "lib/std"))
    env.setdefault("BHOPC_RUNTIME", str(ROOT / "runtime"))
    # Never put evidence or reusable work beneath bootstrap/build.
    with tempfile.TemporaryDirectory(prefix="bhop-json-") as directory:
        work = Path(directory)
        exe = work / "json-bench"
        source = docs.derive(compiler, work, env) if args.real_world else Path(__file__).with_name("json_codec")
        subprocess.run([str(compiler), "build", str(source), "-o", str(exe), f"--cache={work / 'cache'}"],
                       env=env, check=True, capture_output=True, timeout=300)
        values, manifest = prepare_inputs(work, args)
        output_bytes = {}

        def invoke(case, representation, mode, iterations):
            result = subprocess.run([str(exe), codec_case(case), representation, mode,
                                     str(work / f"{case}.json"), str(iterations)],
                                    env=env, check=True, capture_output=True, timeout=120)
            if mode == "emit":
                if not valid_output(case, representation, values[case], result.stdout):
                    raise ValueError(f"{case}/{representation}: round-trip type/value mismatch")
                output_bytes[case, representation] = len(result.stdout)
                return
            data = json.loads(result.stdout)
            units = manifest[case]["elements"] if mode == "decode" else output_bytes[case, representation]
            if (type(data.get("elapsed_ns")) is not int or data["elapsed_ns"] <= 0
                    or type(data.get("checksum")) is not int or data["checksum"] != units * iterations
                    or data.get("units_per_op") != units
                    or data.get("output_bytes") != (units if mode == "encode" else 0)):
                raise ValueError(f"{case}/{representation}/{mode}: invalid timing/checksum: {data}")
            return data

        cells = [(c, r, m) for c in values for r in ("typed", "dynamic") for m in ("decode", "encode")]
        for case in values:
            for representation in ("typed", "dynamic"):
                invoke(case, representation, "emit", 1)
        iterations = {}
        for cell in cells:
            probe = invoke(*cell, 1)
            iterations[cell] = max(1, round(min(100000, args.batch_ms * 1e6 / probe["elapsed_ns"])))
        samples = {cell: [] for cell in cells}
        rng = random.Random(1796)
        for _ in range(args.repeats):
            order = cells[:]
            rng.shuffle(order)
            for cell in order:
                samples[cell].append(invoke(*cell, iterations[cell]))
        rows = []
        for case, representation, mode in cells:
            cell = case, representation, mode
            ns = [d["elapsed_ns"] / iterations[cell] for d in samples[cell]]
            rows.append({"case": case, "representation": representation, "mode": mode,
                         "iterations": iterations[cell], "median_ms": statistics.median(ns) / 1e6,
                         "min_ms": min(ns) / 1e6, "max_ms": max(ns) / 1e6,
                         "checksum": samples[cell][0]["checksum"], "samples": samples[cell]})
        report = {"compiler": str(compiler), "compiler_sha256": hashlib.sha256(compiler.read_bytes()).hexdigest(),
                  "std": env["BHOPC_STD"], "runtime": env["BHOPC_RUNTIME"],
                  "cpu": args.cpu, "repeats": args.repeats, "batch_ms": args.batch_ms,
                  "datasets": manifest, "timings": rows}
        if args.json:
            print(json.dumps(report, indent=2))
        else:
            print("Milliseconds/document; allocation and destruction included, file I/O excluded.")
            for row in rows:
                print(f"{row['case']:12} {row['representation']:7} {row['mode']:6} "
                      f"{row['median_ms']:9.3f} ms  checksum={row['checksum']} n={row['iterations']}")


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as error:
        print(error.stderr.decode(errors="replace"), file=sys.stderr)
        raise SystemExit(f"benchmark command failed ({error.returncode}): {error.cmd}")
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        raise SystemExit(f"benchmark failed: {error}")
