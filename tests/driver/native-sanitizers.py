#!/usr/bin/env python3
"""Hosted driver checks. Requires CC with standalone LeakSanitizer."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


compiler = Path(sys.argv[1]).resolve()
env = dict(os.environ, LSAN_OPTIONS='exitcode=71:detect_leaks=1')


def run(*args, expect=0):
    p = subprocess.run(args, env=env, text=True, capture_output=True, timeout=90)
    assert p.returncode == expect, (args, p.returncode, p.stdout, p.stderr)
    return p.stderr


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    exe = root / 'probe'
    src = root / 'probe.bhop'
    shim = root / 'leak.c'
    # Deliberately lose a C allocation so this remains a positive control even
    # after all of the native ownership issues have been fixed.
    shim.write_text('#include <stdlib.h>\nvoid lose(void) { void *volatile p = malloc(251); (void)p; }\n')
    src.write_text('extern fn lose();\npub fn main() { unsafe { lose(); } }\n')
    for flag in ('--sanitize', '--sanitize=thread', '--sanitize=address'):
        assert 'sanitize' in run(compiler, 'build', flag, src, '-o', exe, expect=2)
    for flags in (['--emit-obj', exe], ['--freestanding', '-o', exe],
                  ['--target=x86_64-none', '-o', exe]):
        assert '--sanitize=leak' in run(compiler, 'build', '--sanitize=leak', src, *flags, expect=2)
    assert not exe.exists()
    log = run(compiler, 'build', '-g', '--opt=3', '--verbose', src, '--emit-obj', exe)
    assert 'opt=3 ' in log and b'probe.bhop' in exe.read_bytes(), log
    run(compiler, 'build', '--opt=3', '--sanitize=leak', src, shim, '-o', exe)
    for report in (run(exe, expect=71),
                   run(compiler, 'run', '--sanitize=leak', src, shim, expect=71)):
        assert 'LeakSanitizer' in report and '251 byte' in report, report
    if '--memcheck' in sys.argv[2:]:
        run(compiler, 'build', '--opt=3', '-g', src, shim, '-o', exe)
        report = run('valgrind', '--leak-check=full', '--error-exitcode=99', exe, expect=99)
        assert 'probe.bhop:2' in report and '251 bytes' in report, report
    tests = root / 'unit'
    tests.mkdir()
    (tests / 'probe_test.bhop').write_text('pub fn test_clean() {}\n')
    run(compiler, 'test', tests, '-g', '--opt=3', '--sanitize=leak')
