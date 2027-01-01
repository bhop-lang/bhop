"""Opt-in native client interoperability. Only use local, disposable Docker servers."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import uuid


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


def docker(*args):
    return subprocess.check_output(['docker', *args], text=True, timeout=60).strip()


def exercise(client, major):
    # No host mounts or published non-loopback ports. Keep other containers off
    # the trust-authenticated server's network and remove anonymous PGDATA too.
    network = 'bhop-pg-' + uuid.uuid4().hex
    docker('network', 'create', network)
    try:
        container = docker('run', '--pull=never', '-d', '--network', network,
                           '-p', '127.0.0.1::5432', '-e', 'POSTGRES_HOST_AUTH_METHOD=trust',
                           '-e', 'POSTGRES_INITDB_ARGS=--encoding=UTF8', 'postgres:' + major)
        try:
            address = docker('port', container, '5432/tcp')
            host, port = address.rsplit(':', 1)
            if host != '127.0.0.1' or not port.isdecimal():
                raise RuntimeError(f'unexpected Docker mapping: {address}')
            # The temporary initdb server listens only on a Unix socket.
            deadline = time.monotonic() + 40
            while subprocess.run(['docker', 'exec', container, 'pg_isready', '-q',
                                  '-h', '127.0.0.1', '-U', 'postgres'], timeout=6).returncode:
                if time.monotonic() >= deadline:
                    raise RuntimeError('PostgreSQL did not become ready')
                time.sleep(0.25)
            subprocess.run([client, port, major], check=True, timeout=20)
        finally:
            docker('rm', '-fv', container)
    finally:
        docker('network', 'rm', network)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='./build/bhopc')
    parser.add_argument('--opt', choices=['debug', '3'], default='debug')
    parser.add_argument('--major', choices=['16', '18'], action='append')
    args = parser.parse_args()
    env = dict(os.environ, BHOPC_STD=str(ROOT / 'lib/std'), BHOPC_RUNTIME=str(ROOT / 'runtime'))
    with tempfile.TemporaryDirectory(dir=ROOT / 'build', prefix='pg-live-') as tmp:
        source = Path(tmp) / 'live.bhop'
        client = Path(tmp) / 'client'
        shutil.copyfile(HERE / 'live.bhop.in', source)
        subprocess.run([args.compiler, 'build', '--opt=' + args.opt, source, '-o', client],
                       check=True, env=env)
        for major in args.major or ['16', '18']:
            exercise(client, major)


if __name__ == '__main__':
    main()
