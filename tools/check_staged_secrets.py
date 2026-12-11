#!/usr/bin/env python3
"""Check the staged versions of added and changed files for likely credentials."""

import os
import re
import subprocess
import sys


RULES = {
    "private key": re.compile(
        rb"-----BEGIN (?:[A-Z0-9 -]{1,48} )?PRIVATE KEY(?: BLOCK)?-----"
        rb"|PuTTY-User-Key-File-[123]:"
    ),
    "SSH public key": re.compile(
        rb"(?:ssh-(?:rsa|dss|ed25519)|(?:sk-)?ecdsa-sha2-nistp(?:256|384|521)"
        rb"|sk-ssh-ed25519)(?:-cert-v01)?(?:@openssh\.com)?[ \t]+AAAA[A-Za-z0-9+/]{20,}"
    ),
    "access key or service token": re.compile(
        rb"(?<![A-Za-z0-9_-])(?:"
        rb"(?:AKIA|ASIA)[A-Z0-9]{16}\b|AIza[A-Za-z0-9_-]{35}"
        rb"|gh[pousr]_[A-Za-z0-9]{36}|github_pat_[A-Za-z0-9_]{40,}"
        rb"|glpat-[A-Za-z0-9_-]{20,}|xox[baprs]-[A-Za-z0-9-]{16,}"
        rb"|sk-[A-Za-z0-9_-]{20,}|(?:sk|rk)_live_[A-Za-z0-9]{16,}"
        rb"|pypi-AgEI[A-Za-z0-9_-]{24,}|npm_[A-Za-z0-9]{36}"
        rb")"
    ),
    "bearer token": re.compile(rb"(?i)\bBearer[ \t]+[A-Za-z0-9._~+/-]{20,}"),
    "signed token": re.compile(rb"\beyJ[A-Za-z0-9_-]{8,}\.eyJ[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{16,}"),
    "password in connection URL": re.compile(
        rb"(?i)\b(?:postgres(?:ql)?|mysql|redis(?:s)?|mongodb(?:\+srv)?)://"
        rb"[^:/@\s]{0,80}:[A-Za-z0-9%_+.=/!-]{8,128}@"
    ),
}

# Also catch unrecognized providers in JSON, source code and env/config files.
ASSIGNMENT = re.compile(
    rb"""(?ix)(?<![a-z0-9])"""
    rb"""(?:api[_-]?key|access[_-]?token|auth[_-]?token|refresh[_-]?token|"""
    rb"""client[_-]?secret|secret[_-]?(?:access[_-]?)?key|password|passwd|token|secret)"""
    rb"""["']?[ \t]{0,32}[:=][ \t]{0,32}"""
    rb"""(?: "([^"\r\n]{12,256})" | '([^'\r\n]{12,256})' |"""
    rb""" ([A-Za-z0-9+/=_@.-]{12,256})(?=[ \t]*(?:[\r\n\x23,;}]|$)) )"""
)
PLACEHOLDER = re.compile(
    rb"(?i)^(?:<[^>]+>|\$\{[^}]+\}|\$[A-Za-z_]\w*|(?:process\.env|os\.environ)\..+"
    rb"|your[-_ ].+|replace[-_ ]me|x+|\*+)$"
)


def content_findings(data):
    findings = {label for label, rule in RULES.items() if rule.search(data)}
    for match in ASSIGNMENT.finditer(data):
        value = next(group for group in match.groups() if group is not None)
        if not PLACEHOLDER.fullmatch(value):
            findings.add("literal credential assignment")
            break
    return findings


def risky_filename(path):
    name = path.rsplit(b"/", 1)[-1].lower()
    if name in {b"id_rsa", b"id_ed25519", b"id_ecdsa", b"id_dsa", b".netrc", b"_netrc"}:
        return True
    if name.endswith((b".p12", b".pfx", b".ppk")) or path.lower().endswith(b".aws/credentials"):
        return True
    return (name == b".env" or name.startswith(b".env.")) and not name.endswith(
        (b".example", b".sample", b".template", b".dist")
    )


def staged_entries():
    raw = subprocess.check_output([
        "git", "diff", "--cached", "--raw", "--no-abbrev", "--no-renames",
        "--no-ext-diff", "--diff-filter=ACMT", "-z", "--",
    ])
    fields = raw.split(b"\0")
    for i in range(0, len(fields) - 1, 2):
        _, mode, _, oid, _ = fields[i].split()
        if mode != b"160000":  # A submodule stages a commit, not a file.
            yield fields[i + 1], oid


def scan_blob(reader, oid):
    reader.stdin.write(oid + b"\n")
    reader.stdin.flush()
    header = reader.stdout.readline().split()
    if len(header) != 3 or header[:2] != [oid, b"blob"]:
        raise ValueError("could not read staged Git blob")
    remaining = int(header[2])
    findings = set()
    tail = b""
    while remaining:
        chunk = reader.stdout.read(min(remaining, 65536))
        if not chunk:
            raise ValueError("incomplete staged Git blob")
        # Also recognize ASCII credentials in UTF-16 and in binary files.
        data = tail + chunk.replace(b"\0", b"")
        findings.update(content_findings(data))
        tail = data[-1024:]
        remaining -= len(chunk)
    if reader.stdout.read(1) != b"\n":
        raise ValueError("invalid Git blob terminator")
    return findings


def main():
    entries = list(staged_entries())
    if not entries:
        return 0
    blocked = False
    with subprocess.Popen(["git", "--no-replace-objects", "cat-file", "--batch"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as reader:
        try:
            for path, oid in entries:
                findings = scan_blob(reader, oid)
                if risky_filename(path):
                    findings.add("credential filename")
                path_findings = content_findings(path)
                if findings or path_findings:
                    blocked = True
                    name = "<redacted filename>" if path_findings else ascii(os.fsdecode(path))
                    print(f"{name}: {', '.join(sorted(findings | path_findings))}", file=sys.stderr)
        finally:
            reader.stdin.close()
            reader.stdout.close()
        if reader.wait():
            raise ValueError("git cat-file failed")
    if blocked:
        print("Commit blocked. Review the staged files, remove personal keys or credentials, "
              "and stage the corrected versions.", file=sys.stderr)
    return int(blocked)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"Could not check the staged files: {error}")
