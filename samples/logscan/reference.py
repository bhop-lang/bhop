#!/usr/bin/env python3
"""Reference for logscan's output (BRIEF.md): python3 reference.py sample.log"""
import re
import sys
from datetime import datetime, timezone

LEVELS = ["ERROR", "WARN", "INFO", "DEBUG"]
TS = re.compile(r"\d{4}-\d{2}-\d{2}[Tt]\d{2}:\d{2}:\d{2}(\.\d{1,9})?([Zz]|[+-]\d{2}:\d{2})\Z")


def parse_ts(s):
    """Nanoseconds since the epoch, or None (std.md 7's parse_rfc3339)."""
    if not TS.match(s):
        return None
    frac = 0
    m = re.search(r"\.(\d+)", s)
    if m:
        frac = int(m.group(1).ljust(9, "0"))
        s = s[:m.start()] + s[m.end():]
    s = s.replace("t", "T").replace("z", "Z").replace("Z", "+00:00")
    try:
        d = datetime.fromisoformat(s)
    except ValueError:
        return None
    return (int(d.timestamp())) * 10**9 + frac


def rfc(ns):
    sec, frac = divmod(ns, 10**9)
    out = datetime.fromtimestamp(sec, timezone.utc).strftime("%Y-%m-%dT%H:%M:%S")
    if frac:
        out += "." + f"{frac:09d}".rstrip("0")
    return out + "Z"


def main():
    if len(sys.argv) != 2:
        print("usage: logscan <file>", file=sys.stderr)
        sys.exit(2)
    data = open(sys.argv[1], "rb").read()
    raw = data.split(b"\n")
    if raw and raw[-1] == b"":
        raw.pop()
    total, levels, comps, minutes = 0, dict.fromkeys(LEVELS, 0), {}, {}
    errors, malformed, first, last = [], [], None, None
    for no, b in enumerate(raw, 1):
        if b.endswith(b"\r"):
            b = b[:-1]
        try:
            line = b.decode("utf-8")
        except UnicodeDecodeError:
            total += 1
            malformed.append((no, "not UTF-8"))
            continue
        if line.strip(" \t\r\n") == "":
            continue
        total += 1
        parts = line.split(" ", 3)
        if len(parts) < 3:
            malformed.append((no, "too few fields"))
            continue
        ts, level, comp = parts[0], parts[1], parts[2]
        msg = parts[3] if len(parts) == 4 else ""
        ns = parse_ts(ts)
        if ns is None:
            malformed.append((no, "bad timestamp"))
            continue
        if level not in LEVELS:
            malformed.append((no, f'unknown level "{level}"'))
            continue
        if not re.fullmatch(r"[a-z0-9_.-]+:", comp):
            malformed.append((no, "bad component"))
            continue
        comp = comp[:-1]
        levels[level] += 1
        comps[comp] = comps.get(comp, 0) + 1
        m = ns // (60 * 10**9)
        minutes[m] = minutes.get(m, 0) + 1
        first = ns if first is None else min(first, ns)
        last = ns if last is None else max(last, ns)
        if level == "ERROR":
            errors.append(f"{rfc(ns)} {comp}: {msg}")
    print(f"lines: {total} ({len(malformed)} malformed)")
    print("levels: " + ", ".join(f"{l} {levels[l]}" for l in LEVELS))
    print("components:")
    for name, n in sorted(comps.items(), key=lambda kv: (-kv[1], kv[0])):
        print(f"  {name:<10} {n}")
    if first is not None:
        secs = (last - first) // 10**9
        print(f"span: {rfc(first)} to {rfc(last)} "
              f"({secs // 3600:02}:{secs // 60 % 60:02}:{secs % 60:02})")
        best = min(minutes, key=lambda k: (-minutes[k], k))
        print(f"busiest minute: {rfc(best * 60 * 10**9)} ({minutes[best]} lines)")
    print("errors:")
    for e in errors:
        print("  " + e)
    print("malformed:")
    for no, why in malformed:
        print(f"  line {no}: {why}")


main()
