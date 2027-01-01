#!/usr/bin/env python3
"""Matched owned JSON codec comparison; developer tool, not a test suite."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import random
import shutil
import statistics
import subprocess
import sys
import time

from backends import styled_source, add_build_options, benchmark_directory, bhop_commands, selected_backends

import json_documents as docs
from json_bench import ROOT, codec_case, prepare_inputs, valid_output


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def command_text(command, cwd=ROOT):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True, timeout=30)
    if result.returncode:
        return {"command": command, "exit_code": result.returncode,
                "stdout": result.stdout, "stderr": result.stderr}
    return result.stdout.strip()


def tree_hash(path):
    """Hash source paths and contents; does not include build artifacts."""
    root = Path(path)
    digest = hashlib.sha256()
    for file in sorted(root.rglob("*")):
        if file.is_file() and file.suffix in (".bhop", ".c", ".h"):
            digest.update(str(file.relative_to(root)).encode() + b"\0")
            digest.update(file.read_bytes() + b"\0")
    return digest.hexdigest()


def machine_state():
    return {"utc": datetime.now(timezone.utc).isoformat(),
            "load_average": os.getloadavg() if hasattr(os, "getloadavg") else None,
            "thermal": command_text(["pmset", "-g", "therm"]) if sys.platform == "darwin" else None,
            "power": command_text(["pmset", "-g", "batt"]) if sys.platform == "darwin" else None}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    windows = os.name == "nt"
    exe = "bhopc.exe" if windows else "bhopc"
    parser.add_argument("--compiler", type=Path, default=ROOT / "build" / exe)
    parser.add_argument("--bhop-opt", choices=("1", "2", "3"), default="3")
    parser.add_argument("--cc", default="clang" if windows else "cc", help="C compiler from PATH")
    parser.add_argument("--elements", type=int, default=4000,
                        help="record count; numbers 30x, strings 4x, long strings 256 at the default size")
    parser.add_argument("--repeats", type=int, default=7)
    parser.add_argument("--batch-ms", type=float, default=500)
    parser.add_argument("--seed", type=int, default=1796)
    parser.add_argument("--json", action="store_true")
    add_build_options(parser, default="native")
    docs.add_options(parser)
    args = parser.parse_args()
    args.real_world = args.real_world or args.fixture_dir is not None
    if args.real_world and args.style != "baseline":
        parser.error("--real-world supports only --style=baseline")
    backends = selected_backends(parser, args.backend)
    if args.elements < 1 or args.repeats < 1 or not math.isfinite(args.batch_ms) or args.batch_ms <= 0:
        parser.error("elements, repeats and batch-ms must be positive and finite")
    compiler = args.compiler.resolve()
    if not compiler.is_file() or not os.access(compiler, os.X_OK):
        parser.error(f"compiler is not executable: {compiler}")
    cc = shutil.which(args.cc)
    if cc is None:
        parser.error(f"C backend not found: {args.cc}")
    env = dict(os.environ)
    env.setdefault("BHOPC_STD", str(ROOT / "lib/std"))
    env.setdefault("BHOPC_RUNTIME", str(ROOT / "runtime"))
    env["CC"] = args.cc
    # Compare normal optimized profiles, not inherited per-machine tuning.
    cleared = {key: env.pop(key) for key in list(env)
               if key.startswith("CARGO_PROFILE_") or key in
               ("RUSTFLAGS", "CARGO_ENCODED_RUSTFLAGS", "RUSTC_WRAPPER", "RUSTC_WORKSPACE_WRAPPER")}
    env["CARGO_ENCODED_RUSTFLAGS"] = ""
    env["CARGO_BUILD_JOBS"] = "4"
    compiler_hash = sha256(compiler)
    source = Path(__file__).with_name("json_codec")
    selected = styled_source("json", source, args.style)
    inputs = sorted(selected.glob("*.bhop")) if selected.is_dir() else [selected, *sorted((selected.parent / "model").glob("*.bhop"))]
    rust_root = Path(__file__).with_name("serde_json_bench")
    if args.real_world:
        inputs = [*docs.SOURCES, rust_root / "src/documents.rs"]
    inputs.append(Path(__file__).with_name("json_documents.py"))
    std_hash, runtime_hash = tree_hash(env["BHOPC_STD"]), tree_hash(env["BHOPC_RUNTIME"])
    packages_root = (Path(env["BHOPC_STD"]) / "../../pkg").resolve()
    packages_hash = tree_hash(packages_root)
    metadata = {
        "started": machine_state(), "checkout": command_text(["git", "rev-parse", "HEAD"]),
        "git_status": command_text(["git", "status", "--short"]),
        "platform": platform.platform(), "machine": platform.machine(),
        "cpu": command_text(["sysctl", "-n", "machdep.cpu.brand_string"]) if sys.platform == "darwin" else platform.processor(),
        "memory_bytes": command_text(["sysctl", "-n", "hw.memsize"]) if sys.platform == "darwin" else None,
        "rustc": command_text(["rustc", "-vV"]), "cargo": command_text(["cargo", "--version"]),
        "cc": cc, "cc_version": command_text([cc, "--version"]),
        "compiler": str(compiler), "compiler_sha256": compiler_hash,
        "std": env["BHOPC_STD"], "std_sha256": std_hash,
        "bundled_packages": str(packages_root), "bundled_packages_sha256": packages_hash,
        "runtime": env["BHOPC_RUNTIME"], "runtime_sha256": runtime_hash,
        "style": args.style, "bhop_opt": args.bhop_opt, "rust_profile": "release (opt-level=3, default features)",
        "cargo_lock_sha256": sha256(rust_root / "Cargo.lock"),
        "source_sha256": {str(p.relative_to(ROOT)): sha256(p) for p in
                          (Path(__file__), *inputs, Path(__file__).with_name("json_bench.py"),
                           rust_root / "Cargo.toml", rust_root / "src/main.rs")},
        "cleared_rust_environment": cleared,
        "allocator_environment": {key: value for key, value in env.items() if key.startswith("Malloc")},
        "repeats": args.repeats, "batch_ms": args.batch_ms, "seed": args.seed,
    }
    suffix = ".exe" if windows else ""
    with benchmark_directory("json", args.build_only) as work:
        env["CARGO_TARGET_DIR"] = str(work / "rust-target")
        if args.real_world:
            selected = docs.derive(compiler, work, env)
            metadata["derived_sha256"] = sha256(selected / "json_models_derived.bhop")
        bhop_builds = bhop_commands(compiler, selected, work, backends, args.bhop_opt)
        build_commands = {
            **bhop_builds,
            "serde_json": ["cargo", "build", "--offline", "--locked", "--release",
                           "--manifest-path", str(rust_root / "Cargo.toml")],
        }
        if args.real_world:
            build_commands["serde_json"].extend(["--features", "documents"])
            metadata["fixture_revision"] = docs.REV
        # Compile serially, outside all codec timers.
        for name, command in build_commands.items():
            print(f"Building {name}...", file=sys.stderr, flush=True)
            start = time.monotonic()
            result = subprocess.run(command, env=env, check=True, capture_output=True, timeout=600)
            metadata.setdefault("builds", {})[name] = {
                "command": command, "wall_seconds": time.monotonic() - start,
                "stdout": result.stdout.decode(errors="replace"),
                "stderr": result.stderr.decode(errors="replace")}
        if args.build_only is not None:
            return

        executables = {name: work / (name + suffix) for name in bhop_builds}
        executables["serde_json"] = work / ("rust-target/release/serde-json-bench" + suffix)
        metadata["executable_sha256"] = {name: sha256(exe) for name, exe in executables.items()}
        values, manifest = prepare_inputs(work, args)
        output_bytes = {}

        def invoke(language, case, representation, mode, iterations, *, probe=False):
            result = subprocess.run([str(executables[language]), codec_case(case), representation, mode,
                                     str(work / f"{case}.json"), str(iterations)],
                                    env=env, check=True, capture_output=True, timeout=180)
            if mode == "emit":
                if not valid_output(case, representation, values[case], result.stdout):
                    raise ValueError(f"{language}/{case}/{representation}: round-trip type/value mismatch")
                output_bytes[language, case, representation] = len(result.stdout)
                return
            data = json.loads(result.stdout)
            units = (manifest[case]["elements"] if mode == "decode" else
                     output_bytes[language, case, representation])
            if (type(data.get("elapsed_ns")) is not int or data["elapsed_ns"] < 0
                    or (data["elapsed_ns"] == 0 and not probe)
                    or type(data.get("checksum")) is not int or data["checksum"] != units * iterations
                    or data.get("units_per_op") != units
                    or data.get("output_bytes") != (units if mode == "encode" else 0)):
                raise ValueError(f"{language}/{case}/{representation}/{mode}: invalid sample: {data}")
            return data

        cells = [(language, case, representation, mode) for language in executables for case in values
                 for representation in ("typed", "dynamic") for mode in ("decode", "encode")]
        for language in executables:
            for case in values:
                for representation in ("typed", "dynamic"):
                    invoke(language, case, representation, "emit", 1)
        print("All round trips validated; calibrating...", file=sys.stderr, flush=True)
        iterations = {}
        for cell in cells:
            n = 1
            while True:
                elapsed = invoke(*cell, n, probe=True)["elapsed_ns"]
                if elapsed > 0:
                    break
                if n == 100000:
                    raise ValueError(f"{cell}: clock did not advance during calibration")
                n = min(100000, n * 8)
            iterations[cell] = max(n, round(min(100000, n * args.batch_ms * 1e6 / elapsed)))
        metadata["measurement_started"] = machine_state()
        samples = {cell: [] for cell in cells}
        order_log = []
        rng = random.Random(args.seed)
        for repeat in range(args.repeats):
            order = cells[:]
            rng.shuffle(order)
            order_log.append(order)
            print(f"Repeat {repeat + 1}/{args.repeats}...", file=sys.stderr, flush=True)
            for cell in order:
                samples[cell].append(invoke(*cell, iterations[cell]))
        rows = []
        for language, case, representation, mode in cells:
            cell = language, case, representation, mode
            ns = [sample["elapsed_ns"] / iterations[cell] for sample in samples[cell]]
            byte_count = manifest[case]["bytes"] if mode == "decode" else output_bytes[language, case, representation]
            rows.append({"language": language, "case": case, "representation": representation,
                         "mode": mode, "iterations": iterations[cell],
                         "median_ms": statistics.median(ns) / 1e6,
                         "min_ms": min(ns) / 1e6, "max_ms": max(ns) / 1e6,
                         "mb_per_second": byte_count / (statistics.median(ns) / 1e9) / 1e6,
                         "bytes_per_op": byte_count,
                         "samples": samples[cell]})
        if (sha256(compiler) != compiler_hash or tree_hash(env["BHOPC_STD"]) != std_hash
                or tree_hash(packages_root) != packages_hash
                or tree_hash(env["BHOPC_RUNTIME"]) != runtime_hash):
            raise ValueError("compiler, standard library, bundled packages or runtime changed during measurement")
        metadata["finished"] = machine_state()
        report = {"metadata": metadata, "datasets": manifest, "timings": rows, "sample_order": order_log}
        if args.json:
            print(json.dumps(report, indent=2))
        else:
            print("Milliseconds/document, medians. >1 ratio means serde_json is faster.")
            print("backend      case         repr     mode     BunnyHopper ms   Rust ms BunnyHopper/Rust")
            for case in values:
                for representation in ("typed", "dynamic"):
                    for mode in ("decode", "encode"):
                        pair = {row["language"]: row["median_ms"] for row in rows if
                                (row["case"], row["representation"], row["mode"]) == (case, representation, mode)}
                        for name in bhop_builds:
                            print(f"{name:12} {case:12} {representation:8} {mode:6} {pair[name]:10.3f} "
                              f"{pair['serde_json']:9.3f} {pair[name] / pair['serde_json']:10.2f}x")


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as error:
        print((error.stderr or b"").decode(errors="replace"), file=sys.stderr)
        raise SystemExit(f"benchmark command failed ({error.returncode}): {error.cmd}")
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        raise SystemExit(f"benchmark failed: {error}")
