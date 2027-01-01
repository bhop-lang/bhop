"""Exercise the shared TLS package and its HTTP consumer against local peers."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'http'))
import tls_loopback as https


def exercise(client, context, ca, mode):
    context.set_alpn_protocols(['example/1'] if mode in ('required', 'upgrade') else [])
    with socket.socket() as listener, ThreadPoolExecutor(1) as pool:
        listener.bind(('127.0.0.1', 0))
        listener.listen(1)
        listener.settimeout(5)

        def serve():
            sock, _ = listener.accept()
            with sock:
                sock.settimeout(5)
                if mode in ('upgrade', 'refused'):
                    assert sock.recv(6, socket.MSG_WAITALL) == b'TLS?\x00\xff'
                    if mode == 'refused':
                        sock.sendall(b'N')
                        assert not sock.recv(1), 'client continued after refusal'
                        return
                    sock.sendall(b'Y')
                with context.wrap_socket(sock, server_side=True) as stream:
                    assert stream.selected_alpn_protocol() == ('example/1' if mode in ('required', 'upgrade') else None)
                    if mode == 'missing':
                        try:
                            assert not stream.recv(1), 'sent application data before ALPN verification'
                        except (ConnectionResetError, BrokenPipeError):
                            pass
                    else:
                        with stream.makefile('rb') as reader:
                            assert reader.read(4) == b'ping'
                        stream.sendall(b'po')
                        stream.sendall(b'ng')

        future = pool.submit(serve)
        result = subprocess.run([client, str(listener.getsockname()[1]), ca, mode], timeout=6)
        future.result()
        assert result.returncode == (1 if mode in ('missing', 'refused') else 0), mode
        print('PASS ALPN', mode)


def main():
    cli = argparse.ArgumentParser()
    cli.add_argument('--compiler', default='./build/bhopc')
    args = cli.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        context, ca = https.make_certs(root)
        for template in (HERE / 'client.bhop.in', HERE.parent / 'http/native_client.kee.in'):
            source = root / 'main.bhop'
            client = root / template.stem
            shutil.copyfile(template, source)
            subprocess.run([args.compiler, 'build', source, '-o', client], check=True)
            if template.parent == HERE:
                for mode in ('required', 'missing', 'optional', 'upgrade', 'refused'):
                    exercise(client, context, ca, mode)
            else:
                context.set_alpn_protocols(['http/1.1'])
                for case in ('success', 'unknown-ca', 'wrong-host', 'cancel'):
                    https.exercise(client, context, ca, case)


if __name__ == '__main__':
    main()
