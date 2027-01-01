"""Compare optimized BunnyHopper variants directly, without timing or Rust dependencies."""
import argparse
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
from tempfile import TemporaryDirectory

from algorithms.reference import answers
from backends import styled_source
from bfs_compare import maze_input
from digest_compare import CASES
from json_bench import codec_case, fixtures
from kv_compare import start_server
from re_compare import build_fixtures
from report import ROOT, SUITE_META


def replies(exe, env):
    # The throughput client counts replies. Check actual bytes, including an
    # integer read back as bulk data, missing keys and a reset, in one pipeline.
    commands = ('FLUSHDB', 'SET k 41', 'GET k', 'INCR k', 'SET b value',
                'MGET k b missing k b k b k', 'FLUSHDB', 'GET k')
    wire = bytearray()
    for command in commands:
        args = command.split()
        wire.extend(f'*{len(args)}\r\n'.encode())
        for arg in args:
            wire.extend(f'${len(arg)}\r\n{arg}\r\n'.encode())
    expected = (b'+OK\r\n+OK\r\n$2\r\n41\r\n:42\r\n+OK\r\n*8\r\n'
                b'$2\r\n42\r\n$5\r\nvalue\r\n$-1\r\n$2\r\n42\r\n$5\r\nvalue\r\n'
                b'$2\r\n42\r\n$5\r\nvalue\r\n$2\r\n42\r\n+OK\r\n$-1\r\n')
    proc, port = start_server(exe, env)
    try:
        with socket.create_connection(('127.0.0.1', port), timeout=5) as conn:
            conn.sendall(wire)
            with conn.makefile('rb') as stream:
                result = stream.read(len(expected))
            if result != expected:
                raise ValueError(f'{exe}: incorrect RESP replies: {result!r}')
            return result
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def results(family, exe, work, env):
    def run(*args, stdin=None):
        return subprocess.check_output([exe, *args], input=stdin, env=env, timeout=60)

    def sample(*args):
        data = json.loads(run(*args))
        del data['elapsed_ns']
        return data

    if family in ('algorithms', 'digest'):
        cases = answers() if family == 'algorithms' else CASES
        return {case: run(case).split()[0] for case in cases}
    if family == 'bfs':
        return run(stdin=maze_input(100)).rsplit(None, 2)[0]
    if family == 'graph':
        return {case: run(case) for case in ('ring', 'hub')}
    if family == 'regex':
        out = {}
        for name, mode, pattern, path in build_fixtures(work):
            once = sample(mode, pattern, path, '1')
            batch = sample(mode, pattern, path, '3')
            if batch['checksum'] != 3 * once['checksum']:
                raise ValueError(f'{exe}/{name}: warmup counted in the measured batch')
            out[name] = batch
        return out
    if family == 'kv':
        return replies(exe, env)
    if family == 'json':
        out = {}
        for case, values in fixtures(50).items():
            path = work / f'{case}.json'
            path.write_text(json.dumps(values, ensure_ascii=False, separators=(',', ':')), encoding='utf8')
            for rep in ('typed', 'dynamic'):
                for mode in ('emit', 'encode', 'decode'):
                    args = (codec_case(case), rep, mode, path, '3')
                    out[case, rep, mode] = run(*args) if mode == 'emit' else sample(*args)
        return out
    raise ValueError(family)


def main():
    suffix = '.exe' if sys.platform == 'win32' else ''
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', type=Path, default=ROOT / 'build' / ('bhopc' + suffix))
    parser.add_argument('--backend', choices=('native', 'c'), default='native')
    args = parser.parse_args()
    env = dict(os.environ, BHOPC_STD=str(ROOT / 'lib/std'), BHOPC_RUNTIME=str(ROOT / 'runtime'))
    with TemporaryDirectory() as tmp:
        work = Path(tmp)
        for family, meta in SUITE_META.items():
            for style in ('baseline', 'functional', 'enterprise'):
                src = styled_source(family, meta['bhop_src'], style)
                exe = work / (family + '-' + style + suffix)
                subprocess.run([args.compiler.resolve(), 'build', src, '--opt=3',
                                '--backend=' + args.backend, '-o', exe], check=True, env=env, cwd=ROOT)
                actual = results(family, exe, work, env)
                if style == 'baseline':
                    expected = actual
                elif actual != expected:
                    raise ValueError(f'{family}/{style}: output differs from baseline')
            print(f'{family}: both styles match', flush=True)


if __name__ == '__main__':
    main()
