#!/usr/bin/env python3
"""Reference for kv (samples/kv/BRIEF.md): python3 reference.py <data-file> <script>"""
import os
import struct
import sys
import zlib

PUT, DEL = 1, 2
HEADER = 13
MAX_KEY = 1024
MAX_VALUE = 1 << 20


def crc32(b):
    return zlib.crc32(b) & 0xFFFFFFFF


def record(kind, key, value=b""):
    body = struct.pack("<BII", kind, len(key), len(value)) + key + value
    return struct.pack("<I", crc32(body)) + body


def fail(msg, status=1):
    sys.stdout.flush()
    sys.stderr.write(f"kv: {msg}\n")
    sys.exit(status)


def recover(path):
    """Returns the live map and the file's length after recovery."""
    if not os.path.exists(path):
        open(path, "wb").close()
    data = open(path, "rb").read()
    live, o = {}, 0
    while o < len(data):
        rem = len(data) - o
        if rem < HEADER:
            return torn(path, live, o, rem)
        crc, kind, klen, vlen = struct.unpack_from("<IBII", data, o)
        if (kind not in (PUT, DEL) or klen == 0 or klen > MAX_KEY or vlen > MAX_VALUE
                or (kind == DEL and vlen != 0)):
            fail(f"{path}: corrupt record at offset {o}")
        size = HEADER + klen + vlen
        if size > rem:
            return torn(path, live, o, rem)
        if crc32(data[o + 4:o + size]) != crc:
            if size == rem:
                return torn(path, live, o, rem)
            fail(f"{path}: corrupt record at offset {o}")
        key = data[o + HEADER:o + HEADER + klen]
        value = data[o + HEADER + klen:o + size]
        try:
            key.decode("utf-8")
            value.decode("utf-8")
        except UnicodeDecodeError:
            fail(f"{path}: corrupt record at offset {o}")
        if kind == PUT:
            live[key] = value
        else:
            live.pop(key, None)
        o += size
    return live, len(data)


def torn(path, live, o, n):
    with open(path, "r+b") as f:
        f.truncate(o)
    sys.stderr.write(f"kv: {path}: dropped a torn record at offset {o} ({n} bytes)\n")
    return live, o


def main():
    if len(sys.argv) != 3:
        sys.stderr.write("usage: kv <data-file> <script>\n")
        sys.exit(2)
    path, script = sys.argv[1], sys.argv[2]
    try:
        text = open(script, "rb").read().decode("utf-8")
    except (OSError, UnicodeDecodeError) as e:
        fail(f"{script}: {e}")
    live, size = recover(path)
    out = sys.stdout.buffer

    def append(rec):
        nonlocal size
        with open(path, "ab") as f:
            f.write(rec)
        size += len(rec)

    lines = text.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    for no, line in enumerate(lines, 1):
        if line.endswith("\r"):
            line = line[:-1]
        if line.strip(" \t") == "" or line.startswith("#"):
            continue

        def err(msg):
            out.flush()
            fail(f"{script}:{no}: {msg}")

        word, sp, rest = line.partition(" ")
        rest = rest.encode() if sp else None

        def key_of(k):
            if k == b"":
                err("empty key")
            if len(k) > MAX_KEY:
                err("key too long")
            return k

        if word == "put":
            if rest is None or b" " not in rest:
                err("usage: put <key> <value>")
            key, _, value = rest.partition(b" ")
            key_of(key)
            if len(value) > MAX_VALUE:
                err("value too long")
            append(record(PUT, key, value))
            live[key] = value
            out.write(b"ok\n")
        elif word in ("get", "del"):
            if rest is None or b" " in rest:
                err(f"usage: {word} <key>")
            key = key_of(rest)
            if key not in live:
                out.write(key + b" not found\n")
            elif word == "get":
                out.write(key + b" = " + live[key] + b"\n")
            else:
                append(record(DEL, key))
                del live[key]
                out.write(b"deleted\n")
        elif word in ("list", "count", "size", "compact"):
            if rest is not None:
                err(f"usage: {word}")
            if word == "list":
                for k in sorted(live):
                    out.write(k + b" = " + live[k] + b"\n")
            elif word == "count":
                out.write(f"{len(live)}\n".encode())
            elif word == "size":
                out.write(f"{size} bytes\n".encode())
            else:
                tmp = path + ".tmp"
                with open(tmp, "wb") as f:
                    for k in sorted(live):
                        f.write(record(PUT, k, live[k]))
                os.replace(tmp, path)
                old, size = size, os.path.getsize(path)
                out.write(f"compacted {old} -> {size} bytes\n".encode())
        else:
            err(f"unknown command '{word}'")
    out.flush()


if __name__ == "__main__":
    main()
