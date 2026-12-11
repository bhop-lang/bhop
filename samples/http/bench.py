#!/usr/bin/env python3
"""Reproducible HTTP/1.1 keep-alive benchmark for samples/http/api_server.bhop.

Measures throughput (req/s) and latency (p50 / p99 in microseconds) across
concurrent keep-alive connections against `GET /health` and `POST /echo`.
"""

from __future__ import annotations

import argparse
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path


def worker(host: str, port: int, req_bytes: bytes, n_reqs: int, latencies: list[float], errors: list[str]) -> None:
    try:
        sock = socket.create_connection((host, port), timeout=5.0)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        buf = bytearray()
        for _ in range(n_reqs):
            t0 = time.perf_counter()
            sock.sendall(req_bytes)
            # Read until full HTTP/1.1 response (headers + Content-Length body)
            while b"\r\n\r\n" not in buf:
                chunk = sock.recv(4096)
                if not chunk:
                    raise EOFError("connection closed")
                buf.extend(chunk)
            hdr_end = buf.index(b"\r\n\r\n") + 4
            cl = 0
            for line in bytes(buf[:hdr_end]).split(b"\r\n"):
                if line.lower().startswith(b"content-length:"):
                    cl = int(line.split(b":", 1)[1].strip())
                    break
            need = hdr_end + cl
            while len(buf) < need:
                chunk = sock.recv(4096)
                if not chunk:
                    raise EOFError("connection closed mid-body")
                buf.extend(chunk)
            del buf[:need]
            latencies.append((time.perf_counter() - t0) * 1e6)
        sock.close()
    except Exception as exc:
        errors.append(str(exc))


def run_bench(host: str, port: int, label: str, req_bytes: bytes, conns: int, reqs_per_conn: int) -> None:
    lats: list[list[float]] = [[] for _ in range(conns)]
    errs: list[str] = []
    threads = [
        threading.Thread(target=worker, args=(host, port, req_bytes, reqs_per_conn, lats[i], errs))
        for i in range(conns)
    ]
    t0 = time.perf_counter()
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    dt = time.perf_counter() - t0
    if errs:
        print(f"[{label}] ERRORS ({len(errs)}): {errs[:3]}", file=sys.stderr)
        sys.exit(1)
    all_l = sorted(x for sub in lats for x in sub)
    total = len(all_l)
    rps = total / dt
    p50 = all_l[total // 2]
    p99 = all_l[int(total * 0.99)]
    print(f"{label:18s} | {total:6d} reqs in {dt:.3f}s | {rps:9.0f} req/s | p50={p50:6.1f}us  p99={p99:6.1f}us")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", type=Path, required=True, help="Compiled api_server binary")
    ap.add_argument("--port", type=int, default=18080)
    ap.add_argument("--conns", type=int, default=8)
    ap.add_argument("--reqs", type=int, default=1000, help="Requests per connection")
    args = ap.parse_args()

    proc = subprocess.Popen(
        [str(args.binary), str(args.port)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        # Wait for listening banner
        assert proc.stdout is not None
        line = proc.stdout.readline()
        if "listening" not in line:
            err = proc.stderr.read() if proc.stderr else ""
            print(f"server failed to start: {line!r} {err}", file=sys.stderr)
            return 1

        get_req = b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
        post_body = b'{"msg":"hello bhop"}'
        post_req = (
            f"POST /echo HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
            f"Content-Length: {len(post_body)}\r\n\r\n"
        ).encode() + post_body

        print(f"=== BunnyHopper HTTP/1.1 Keep-Alive Benchmark ({args.conns} conns x {args.reqs} reqs) ===")
        run_bench("127.0.0.1", args.port, "GET /health", get_req, args.conns, args.reqs)
        run_bench("127.0.0.1", args.port, "POST /echo (JSON)", post_req, args.conns, args.reqs)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
    return 0


if __name__ == "__main__":
    sys.exit(main())
