#!/usr/bin/env python3
"""Matched BunnyHopper pkg/kv vs Rust single-threaded RESP2 KV server benchmark."""
import argparse
import json
import os
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor, TimeoutError
import statistics
import subprocess
import sys

from backends import add_build_options, benchmark_directory, bhop_commands, selected_backends

ROOT = Path(__file__).resolve().parents[2]


def start_server(exe: Path, env: dict):
    proc = subprocess.Popen(
        [str(exe), "0"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=env,
    )
    with ThreadPoolExecutor(max_workers=1) as pool:
        try:
            line = pool.submit(proc.stdout.readline).result(timeout=10).strip()
            if not line.startswith("READY "):
                raise ValueError(f"unexpected startup message {line!r}")
            port = int(line.split()[1])
        except (ValueError, TimeoutError) as error:
            proc.kill()
            proc.wait()
            raise RuntimeError(f"server {exe} failed to start: {error}; {proc.stderr.read()}") from error
    return proc, port


def main():
    ap = argparse.ArgumentParser()
    windows = os.name == "nt"
    bootstrap = "windows-arm64/bhopc.exe" if windows else "bhopc"
    ap.add_argument("--compiler", type=Path, default=ROOT / "bootstrap/build" / bootstrap)
    ap.add_argument("--repeats", type=int, default=3)
    add_build_options(ap, default="native" if windows else "c")
    args = ap.parse_args()
    backends = selected_backends(ap, args.backend)

    if args.repeats < 1:
        ap.error("repeats must be positive")
    compiler = args.compiler.resolve()
    env = dict(os.environ)
    env.setdefault("BHOPC_STD", str(ROOT / "lib/std"))
    env.setdefault("BHOPC_RUNTIME", str(ROOT / "runtime"))

    workloads = [
        # (label, workload, clients, pipeline, batches_per_client)
        ("SET   p=1  c=4", "set", 4, 1, 2000),
        ("GET   p=1  c=4", "get", 4, 1, 2000),
        ("SET   p=16 c=4", "set", 4, 16, 1500),
        ("GET   p=16 c=4", "get", 4, 16, 1500),
        ("INCR  p=16 c=4", "incr", 4, 16, 1500),
        ("MGET8 p=16 c=4", "mget8", 4, 16, 800),
    ]

    suffix = ".exe" if windows else ""
    with benchmark_directory("kv", args.build_only) as work:
        env["CARGO_TARGET_DIR"] = str(work / "rust-target")
        rust_root = Path(__file__).with_name("rust_kv_bench")
        bhop_builds = bhop_commands(compiler, Path(__file__).with_name("kv_server"), work, backends)
        for command in bhop_builds.values():
            subprocess.run(command, env=env, check=True)
        print("Building Rust RESP2 server + client...", file=sys.stderr, flush=True)
        subprocess.run(
            ["cargo", "build", "--release", "--manifest-path", str(rust_root / "Cargo.toml")],
            env=env,
            check=True,
        )
        if args.build_only is not None:
            return

        rust_srv = work / ("rust-target/release/rust-kv-server" + suffix)
        client_exe = work / ("rust-target/release/kv-client" + suffix)

        servers = {name: work / (name + suffix) for name in bhop_builds}
        servers["rust"] = rust_srv
        results = {(name, w[0]): [] for name in servers for w in workloads}

        for lang, srv_exe in servers.items():
            proc, port = start_server(srv_exe, env)
            try:
                for rep in range(args.repeats):
                    print(f"[{lang}] repeat {rep + 1}/{args.repeats}...", file=sys.stderr, flush=True)
                    for label, wl, clients, pipe, batches in workloads:
                        p = subprocess.run(
                            [str(client_exe), str(port), wl, str(clients), str(pipe), str(batches)],
                            capture_output=True,
                            text=True,
                            check=True,
                            timeout=60,
                        )
                        data = json.loads(p.stdout)
                        results[lang, label].append(data["ops_per_sec"])
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()

        print()
        print("| Backend | Workload | BunnyHopper (ops/s) | Rust (ops/s) | BunnyHopper / Rust |")
        print("|---|---|---:|---:|---:|")
        for label, *_ in workloads:
            r = statistics.median(results["rust", label])
            for lang in bhop_builds:
                k = statistics.median(results[lang, label])
                ratio = k / r if r > 0 else 0.0
                print(f"| {lang} | `{label}` | {k:,.0f} | {r:,.0f} | {ratio:.2f}x |")


if __name__ == "__main__":
    main()
