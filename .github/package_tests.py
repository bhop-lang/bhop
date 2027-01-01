#!/usr/bin/env python3
"""Select PR package tests and run them on a CPU-only host, from the repo root."""
import argparse
import json
from pathlib import Path
import subprocess
import sys


DEVICE_PACKAGES = {'ane', 'metal', 'ptx', 'd3d12'}


def changed_packages(base, head):
    # Include both sides of moves, even when the destination isn't a package.
    paths = subprocess.check_output([
        'git', 'diff', '--name-only', '--no-renames', '-z', base, head, '--',
        'pkg/', 'tests/packages/',
    ])
    names = set()
    for path in paths.decode().split('\0'):
        parts = path.split('/')[2 if path.startswith('tests/') else 1:]
        if len(parts) > 1 and parts[0] != 'compiler' and (Path('pkg') / parts[0]).is_dir():
            names.add(parts[0])
    return sorted(names)


def suites(name, compiler):
    package = Path('pkg') / name
    if any(package.rglob('*_test.bhop')):
        yield [compiler, 'test', str(package)]

    fixtures = Path('tests/packages') / name
    if not fixtures.is_dir():
        return
    # These integration suites open real devices, not CPU kernel implementations.
    if name in DEVICE_PACKAGES:
        print(f'{name}: skipping device-only integration fixtures', flush=True)
        return
    if name == 'pg':
        yield [sys.executable, str(fixtures / 'check_vectors.py')]
    if name == 'datetime':
        yield [sys.executable, str(fixtures / 'run.py'), '--compiler', compiler]
        return
    if name == 'fft':
        # The other transforms explicitly open Metal, CUDA or D3D12 devices.
        fixtures = fixtures / 'fft.bhop'
    yield [sys.executable, 'tests/run.py', '--compiler', compiler, '--jobs', '1', str(fixtures)]


def run(names, compiler):
    commands = []
    if set(names) & (DEVICE_PACKAGES | {'compute'}):
        commands.append([sys.executable, 'tests/run.py', '--compiler', compiler,
                         'tests/conformance/12-kernels'])
    if set(names) & {'tls', 'http'}:
        commands.append([sys.executable, 'tests/packages/tls/loopback.py', '--compiler', compiler])
    for name in names:
        package_commands = list(suites(name, compiler))
        if not package_commands:
            print(f'pkg/{name}: no package-specific CPU tests discovered', flush=True)
        commands.extend(package_commands)
    failed = False
    for command in commands:
        print('+', *command, flush=True)
        if subprocess.run(command).returncode:
            failed = True
    return int(failed)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--diff', nargs=2, metavar=('BASE', 'HEAD'))
    mode.add_argument('--packages', type=json.loads)
    parser.add_argument('--compiler', default='./build/bhopc-s1')
    args = parser.parse_args()
    if args.diff:
        print(json.dumps(changed_packages(*args.diff)))
    else:
        sys.exit(run(args.packages, args.compiler))
