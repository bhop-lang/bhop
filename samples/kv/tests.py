#!/usr/bin/env python3
"""Generates and checks kv's tests (samples/kv/BRIEF.md).

    python3 tests.py gen            rewrites tests/ from the cases below and reference.py
    python3 tests.py check CMD...   runs CMD (e.g. ./kv, or python3 reference.py) on every test
"""
import os
import struct
import subprocess
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
TESTS = os.path.join(HERE, "tests")


def rec(kind, key, value=b"", crc=None, klen=None, vlen=None):
    key, value = key.encode() if isinstance(key, str) else key, value.encode() if isinstance(value, str) else value
    body = struct.pack("<BII", kind, len(key) if klen is None else klen,
                       len(value) if vlen is None else vlen) + key + value
    c = zlib.crc32(body) & 0xFFFFFFFF if crc is None else crc
    return struct.pack("<I", c) + body


def put(k, v):
    return rec(1, k, v)


def dele(k):
    return rec(2, k)


def flip(b, i):
    """b with one bit of byte i inverted."""
    b = bytearray(b)
    b[i] ^= 0x01
    return bytes(b)


BASE = put("alpha", "1") + put("beta", "two") + put("gamma", "three 3")

# name: (script, starting data file or None for none, arguments or None for the default)
CASES = {
    "basic": ("""\
# Puts, gets, overwrites and deletes on a new store.
put alpha 1
put beta hello world
get alpha
get beta
get gamma
put alpha 2
get alpha
del beta
del beta
get beta
put empty \

get empty
count
list
size
""", None, None),
    "reopen": ("""\
get alpha
get beta
get gamma
get delta
count
size
put delta 4
size
""", BASE + dele("beta") + put("delta", "x") + put("gamma", "3"), None),
    "crlf": ("put a 1\r\n\r\n   \r\n# comment\r\nget a\r\nput b  two  spaces \r\nget b\r\nlist", None, None),
    "utf8": ("""\
put sää pilvinen ☁
put 鍵 値
get sää
list
size
""", None, None),
    "empty-file": ("count\nsize\nput k v\nsize\n", b"", None),
    "empty-script": ("", BASE, None),
    "torn-header": ("list\nsize\nput delta 4\nsize\n", BASE + put("delta", "4")[:7], None),
    "torn-body": ("list\nsize\nput delta 4\nsize\n", BASE + put("delta", "a longer value")[:20], None),
    "torn-crc": ("list\nsize\n", BASE + flip(put("delta", "4"), 14), None),
    "torn-only": ("count\nsize\n", put("only", "record")[:12], None),
    "torn-del": ("get beta\nsize\n", BASE + dele("beta")[:-1], None),
    "corrupt-crc": ("list\n", put("alpha", "1") + flip(put("beta", "two"), 15) + put("gamma", "3"), None),
    "corrupt-crc-field": ("list\n", flip(put("alpha", "1"), 0) + put("beta", "two"), None),
    "corrupt-kind": ("list\n", BASE + rec(3, "delta", "4"), None),
    "corrupt-tail-header": ("list\n", BASE + rec(1, "delta", "4", vlen=(1 << 20) + 1), None),
    "corrupt-del-value": ("list\n", BASE + rec(2, "beta", "x"), None),
    "corrupt-empty-key": ("list\n", BASE + rec(1, "", "x"), None),
    "corrupt-utf8": ("list\n", put("alpha", "1") + put(b"b\xffta", "two") + put("gamma", "3"), None),
    "compact": ("""\
put a 1
put b 2
put c 3
put a 10
put b 20
put a 100
del c
put d 4
size
compact
size
list
put e 5
del a
size
compact
list
count
""", None, None),
    "compact-reopen": ("size\ncompact\nsize\nlist\ncompact\n", BASE + put("alpha", "one") + dele("gamma"), None),
    "compact-empty": ("put a 1\ndel a\ncompact\ncount\nsize\n", None, None),
    "compact-torn": ("compact\nlist\n", BASE + put("beta", "2") + put("zeta", "z")[:15], None),
    "unknown-command": ("put a 1\nget a\nfrob a\nput b 2\n", None, None),
    "bad-put": ("put a 1\nput b\nput c 3\n", None, None),
    "bad-get": ("get a b\n", None, None),
    "bad-list": ("put a 1\nlist all\n", None, None),
    "empty-key": ("put a 1\nget \n", None, None),
    "key-too-long": ("put " + "k" * 1024 + " ok\nput " + "k" * 1025 + " no\n", None, None),
    "corrupt-before-script-error": ("frob\n", flip(put("alpha", "1"), 18) + put("beta", "2"), None),
    "usage": ("", None, []),
    "usage-extra": ("", None, ["data.kv", "script.txt", "more"]),
}


def to_hex(b):
    return "".join(b[i:i + 16].hex(" ") + "\n" for i in range(0, len(b), 16))


def from_hex(text):
    return bytes.fromhex("".join(text.split()))


def run(cmd, name, script, before, args):
    """Runs one test in a fresh directory: (stdout, stderr, status, data file or None, other files)."""
    with tempfile.TemporaryDirectory(prefix="kv-test-") as d:
        with open(os.path.join(d, "script.txt"), "wb") as f:
            f.write(script)
        if before is not None:
            with open(os.path.join(d, "data.kv"), "wb") as f:
                f.write(before)
        argv = ["data.kv", "script.txt"] if args is None else args
        p = subprocess.run(cmd + argv, cwd=d, capture_output=True)
        data = None
        if os.path.exists(os.path.join(d, "data.kv")):
            data = open(os.path.join(d, "data.kv"), "rb").read()
        extra = sorted(set(os.listdir(d)) - {"script.txt", "data.kv"})
        return p.stdout, p.stderr, p.returncode, data, extra


def gen():
    ref = [sys.executable, os.path.join(HERE, "reference.py")]
    os.makedirs(TESTS, exist_ok=True)
    want = set()
    for name, (script, before, args) in CASES.items():
        want |= {f"{name}.{e}" for e in ("script", "stdout", "stderr", "status")}
        want |= {f"{name}.before.hex"} if before is not None else set()
        want |= {f"{name}.args"} if args is not None else set()
    stale = sorted(n for n in os.listdir(TESTS) if n not in want and not n.endswith(".after.hex"))
    if stale:
        sys.exit(f"tests/ holds files no case makes; delete them first: {', '.join(stale)}")
    for name, (script, before, args) in CASES.items():
        script = script.encode()
        out, err, status, data, extra = run(ref, name, script, before, args)
        assert not extra, (name, extra)
        again = run(ref, name, script, before, args)
        assert again == (out, err, status, data, extra), name
        base = os.path.join(TESTS, name)
        with open(base + ".script", "wb") as f:
            f.write(script)
        if before is not None:
            with open(base + ".before.hex", "w") as f:
                f.write(to_hex(before))
        if args is not None:
            with open(base + ".args", "w") as f:
                f.write("".join(a + "\n" for a in args))
        for ext, b in (("stdout", out), ("stderr", err), ("status", f"{status}\n".encode())):
            with open(f"{base}.{ext}", "wb") as f:
                f.write(b)
        if data is not None:
            with open(base + ".after.hex", "w") as f:
                f.write(to_hex(data))
        elif os.path.exists(base + ".after.hex"):
            sys.exit(f"{name}.after.hex is stale; delete it first")
        print(f"{name}: status {status}")


def check(cmd):
    names = sorted(n[:-7] for n in os.listdir(TESTS) if n.endswith(".script"))
    failed = 0
    for name in names:
        base = os.path.join(TESTS, name)
        script = open(base + ".script", "rb").read()
        before = from_hex(open(base + ".before.hex").read()) if os.path.exists(base + ".before.hex") else None
        args = open(base + ".args").read().split("\n")[:-1] if os.path.exists(base + ".args") else None
        out, err, status, data, extra = run(cmd, name, script, before, args)
        want_data = from_hex(open(base + ".after.hex").read()) if os.path.exists(base + ".after.hex") else None
        problems = []
        if out != open(base + ".stdout", "rb").read():
            problems.append("stdout")
        if err != open(base + ".stderr", "rb").read():
            problems.append("stderr")
        if f"{status}\n" != open(base + ".status").read():
            problems.append(f"status {status}")
        if data != want_data:
            problems.append("data file")
        if extra:
            problems.append(f"left {', '.join(extra)}")
        print(f"{name}: {'ok' if not problems else 'FAIL ' + ', '.join(problems)}")
        failed += bool(problems)
    print(f"{len(names) - failed} of {len(names)} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    if sys.argv[1:2] == ["gen"]:
        gen()
    elif sys.argv[1:2] == ["check"] and len(sys.argv) > 2:
        check(sys.argv[2:])
    else:
        sys.exit(__doc__)
