"""Opt-in native client interoperability. Only use local, disposable Docker servers."""
import argparse
import os
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import tempfile
import time
import uuid


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent / 'http'))
from tls_loopback import make_certs


def docker(*args):
    return subprocess.check_output(['docker', *args], text=True, timeout=60).strip()


def exercise(client, major, ca, scram):
    # No host mounts or published non-loopback ports. Keep other containers off
    # the trust-authenticated server's network and remove anonymous PGDATA too.
    network = 'bhop-pg-' + uuid.uuid4().hex
    docker('network', 'create', network)
    try:
        auth = 'scram-sha-256' if scram else 'trust'
        password = ca.parent / 'test-password'
        container = docker('create', '--pull=never', '--network', network,
                           '-p', '127.0.0.1::5432', '-e', 'POSTGRES_HOST_AUTH_METHOD=' + auth,
                           '-e', 'POSTGRES_PASSWORD_FILE=/tmp/test-password',
                           '-e', 'POSTGRES_INITDB_ARGS=--encoding=UTF8', '--entrypoint', 'sh',
                           'postgres:' + major, '-ec',
                           'chown postgres /tmp/leaf.key; chmod 600 /tmp/leaf.key; '
                           'exec docker-entrypoint.sh postgres -c ssl=on '
                           '-c ssl_cert_file=/tmp/leaf.pem -c ssl_key_file=/tmp/leaf.key')
        try:
            for name in ('leaf.key', 'leaf.pem', password.name):
                docker('cp', ca.parent / name, container + ':/tmp/' + name)
            docker('start', container)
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
            modes = ['negotiated', 'direct'] if major == '18' else ['negotiated']
            if not scram:
                subprocess.run([client, port, major, 'plain'], check=True, timeout=20)
                subprocess.run([client, port, major, 'reject-trust', ca, password], check=True, timeout=20)
            for mode in modes:
                args = [client, port, major, mode, ca]
                if scram:
                    args.append(password)
                subprocess.run(args, check=True, timeout=20)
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
        _, ca = make_certs(tmp)
        password = Path(tmp) / 'test-password'
        password.write_text(secrets.token_hex(24), encoding='ascii')
        password.chmod(0o600)
        for major in args.major or ['16', '18']:
            exercise(client, major, ca, False)
            exercise(client, major, ca, True)


if __name__ == '__main__':
    main()
