#!/usr/bin/env python3
"""Check compiler and program processes independently. Run from the repo root."""

import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys


SEED = 'bootstrap/build/bhopc'
COMPILER = 'pkg/compiler/cmd/bhopc-ng'
MEMCHECK = ['valgrind', '--tool=memcheck', '--leak-check=full',
            '--show-leak-kinds=definite,indirect', '--errors-for-leak-kinds=definite,indirect',
            '--error-exitcode=99', '--track-origins=yes']


def run(label, commands, log, env):
    with log.open('w') as stream:
        for command in commands:
            print('$', shlex.join(map(str, command)), file=stream, flush=True)
            result = subprocess.run(command, env=env, stdout=stream, stderr=subprocess.STDOUT)
            if result.returncode:
                print(f'FAIL {label} (exit {result.returncode}): {log}')
                lines = log.read_text(errors='replace').splitlines()
                for line in (lines[:12] + ['...'] + lines[-4:] if len(lines) > 16 else lines):
                    print(' ', line)
                return False
    print(f'PASS {label}')
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mode', choices=['leak', 'asan', 'memcheck', 'c-asan', 'c-tsan'], default='leak')
    parser.add_argument('--scope', choices=['compiler', 'program', 'both'], default='both')
    parser.add_argument('--compiler', default='build/bhopc', help='normal native compiler for program builds and Memcheck')
    parser.add_argument('--opt', action='append', choices=['debug', '1', '2', '3'], help='repeatable; default debug')
    parser.add_argument('--out', type=Path, default=Path('build/sanitize'))
    parser.add_argument('--workloads', action='store_true', help='compile benchmark packages and selected positive conformance cases (compiler scope only)')
    parser.add_argument('sources', nargs='*', type=Path, help='source files or compiler-only package directories (default tests/sanitize/*.bhop)')
    args = parser.parse_args()
    if args.workloads:
        if args.scope != 'compiler' or args.sources:
            parser.error('--workloads requires --scope compiler and no explicit sources')
        # Compile packages, not isolated main files: JSON needs its derived implementations.
        sources = sorted(p.parent for p in Path('tools/bench').glob('*/main.bhop'))
        sources.extend(Path('tests/conformance') / (case + '.bhop') for case in (
            '02-lexical/byte-literal-escapes', '06-statements/for-packed-array-field-copy',
            '07-ownership/lexical-slice-borrow', '08-generics/builtin-methods-conformance',
            '09-errors/catch-diverging-move-flow', '11-concurrency/cancel-propagates-question',
            'std/box-drops-once', 'std/str-split-list', 'std/json-string-prefix-boundary',
        ))
    else:
        sources = args.sources or sorted(Path('tests/sanitize').glob('*.bhop'))
    if not sources or not all(path.is_file() or (args.scope == 'compiler' and path.is_dir()) for path in sources):
        parser.error('expected source files or, for compiler scope, package directories')

    env = os.environ.copy()
    cc = env.get('CC', 'clang')
    if args.mode == 'memcheck':
        if not shutil.which('valgrind'):
            parser.error('Memcheck requires valgrind on PATH')
    else:
        env['CC'] = cc
        if args.mode == 'leak':
            env['LSAN_OPTIONS'] = env.get('LSAN_OPTIONS', '') + ':detect_leaks=1:exitcode=23'
        elif args.mode != 'c-tsan':
            env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=1:halt_on_error=1'
        else:
            env['TSAN_OPTIONS'] = env.get('TSAN_OPTIONS', '') + ':halt_on_error=1'
    out = args.out / args.mode
    out.mkdir(parents=True, exist_ok=True)
    prefix = MEMCHECK if args.mode == 'memcheck' else []
    c_backend = args.mode.startswith('c-')
    c_build = [SEED, 'build', '--backend=c', '--sanitize=thread' if args.mode == 'c-tsan' else '--sanitize']
    sanitizer = 'leak' if args.mode == 'leak' else 'address'
    link = [cc, '-fsanitize=' + sanitizer, '-g']
    libs = ['-lm', '-pthread']
    checked = args.compiler
    if args.scope != 'program' and not prefix:
        checked = out / 'bhopc'
        if c_backend:
            # Sanitized C builds compile the runtime from source, bypassing
            # the archive that normally supplies Stage 1's fallback accessors.
            build = [*c_build, '--opt=debug', '-o', checked, COMPILER,
                     'bootstrap/runtime/bundle_stub.c', 'bootstrap/runtime/version_stub.c']
        else:
            build = [*link, '-o', checked, 'build/stage3.o', 'build/embedded_bundle.o',
                     'bootstrap/build/obj/version.o', 'build/runtime/bhop_rt_native.o', *libs]
        if not run('prepare compiler', [build], out / 'compiler-build.log', env):
            return 1

    failures = 0
    for opt in args.opt or ['debug']:
        level = '--opt=' + opt
        for index, src in enumerate(sources):
            case = out / f'{index}-{src.stem}-{opt}'
            case.mkdir(exist_ok=True)
            label = f'{src} {level}'
            if args.scope != 'program':
                command = [*prefix, checked, 'build', level, '--emit-obj', case / 'compiler.o', src]
                failures += not run('compiler ' + label, [command], case / 'compiler.log', env)
            if args.scope == 'compiler':
                continue
            # Never depend on output left behind by a failing compiler process.
            exe = case / 'program'
            obj = case / 'program.o'
            if c_backend:
                commands = [[*c_build, level, '-o', exe, src]]
            elif args.mode in ('leak', 'memcheck'):
                flag = '--sanitize=leak' if args.mode == 'leak' else '-g'
                commands = [[args.compiler, 'build', level, flag, '-o', exe, src]]
            else:
                commands = [[args.compiler, 'build', level, '-g', '--emit-obj', obj, src],
                            [*link, '-o', exe, obj, 'build/runtime/libbhop_rt.a', *libs]]
            commands.append([*prefix, exe])
            failures += not run('program ' + label, commands, case / 'program.log', env)
    print(f'{failures} failed; logs: {out}')
    return int(bool(failures))


if __name__ == '__main__':
    try:
        sys.exit(main())
    except OSError as exc:
        sys.exit(f'{exc} (run make compiler and check tool paths)')
