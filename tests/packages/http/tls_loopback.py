"""Exercise the public HTTPS client against a private loopback TLS peer."""
import os
import socket
import ssl
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


def make_certs(directory):
    root = Path(directory)

    def openssl(*args):
        subprocess.run(["/usr/bin/openssl", *args], cwd=root, check=True, capture_output=True)

    (root / "ca.cnf").write_text("[req]\ndistinguished_name=dn\nx509_extensions=ca\n"
                                 "[dn]\n[ca]\nbasicConstraints=critical,CA:TRUE\n"
                                 "keyUsage=critical,keyCertSign,cRLSign\n")
    (root / "leaf.cnf").write_text("subjectAltName=DNS:localhost\n"
                                   "basicConstraints=critical,CA:FALSE\n"
                                   "keyUsage=critical,digitalSignature,keyEncipherment\n"
                                   "extendedKeyUsage=serverAuth\n")
    openssl("req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
            "-config", "ca.cnf", "-subj", "/CN=BunnyHopper loopback test CA",
            "-keyout", "ca.key", "-out", "ca.pem")
    openssl("req", "-new", "-newkey", "rsa:2048", "-nodes", "-config", "ca.cnf",
            "-subj", "/CN=localhost", "-keyout", "leaf.key", "-out", "leaf.csr")
    openssl("x509", "-req", "-in", "leaf.csr", "-CA", "ca.pem", "-CAkey", "ca.key",
            "-CAcreateserial", "-days", "1", "-extfile", "leaf.cnf", "-out", "leaf.pem")
    openssl("x509", "-in", "ca.pem", "-outform", "DER", "-out", "ca.der")
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(root / "leaf.pem", root / "leaf.key")
    context.set_alpn_protocols(["http/1.1"])
    return context, root / "ca.der"


def request(conn, path):
    actual = bytearray()
    while not actual.endswith(b"\r\n\r\n"):
        byte = conn.recv(1)
        assert byte and len(actual) < 4096, actual
        actual.extend(byte)
    assert actual.split(b"\r\n", 1)[0] == b"GET " + path + b" HTTP/1.1", actual


def exercise(client, context, ca, case):
    env = os.environ.copy()
    env.pop("BHOP_HTTP_TLS_TEST_CA_DER", None)
    env.pop("SSL_CERT_FILE", None)
    if case in ("success", "wrong-host"):
        env["BHOP_HTTP_TLS_TEST_CA_DER"] = str(ca)
        env["SSL_CERT_FILE"] = str(ca.with_suffix(".pem"))
    host = "127.0.0.1" if case == "wrong-host" else "localhost"
    with socket.socket() as listener, ThreadPoolExecutor(1) as worker:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(4)
        port = listener.getsockname()[1]

        def serve():
            conn, _ = listener.accept()
            with conn:
                conn.settimeout(4)
                if case == "cancel":
                    time.sleep(0.4)
                try:
                    stream = context.wrap_socket(conn, server_side=True)
                except (ssl.SSLError, ConnectionError):
                    assert case != "success"
                    return
                with stream:
                    # A certificate rejection must never send request data.
                    assert case == "success", case
                    assert stream.selected_alpn_protocol() == "http/1.1"
                    with stream.makefile("rb") as wire:
                        assert wire.readline() == b"POST /tls HTTP/1.1\r\n"
                        fields = {}
                        for line in wire:
                            if line == b"\r\n":
                                break
                            key, val = line.split(b":", 1)
                            fields[key.lower()] = val.strip()
                        assert fields[b"authorization"] == b"Bearer fixture-token"
                        assert fields[b"host"] == f"localhost:{port}".encode()
                        assert fields[b"content-length"] == b"20000"
                        assert wire.read(20000) == b"x" * 20000
                        for fragment in (b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n",
                                         b"2\r\nse\r\n", b"4\r\ncure\r\n0\r\n\r\n"):
                            stream.sendall(fragment)
                        # Only one accept: the client must reuse this TLS connection.
                        assert wire.readline() == b"GET /tls HTTP/1.1\r\n"
                        assert wire.readline() == f"Host: localhost:{port}\r\n".encode()
                        assert wire.readline() == b"\r\n"
                        stream.sendall(b"HTTP/1.1 204 No Content\r\n\r\n")

        server = worker.submit(serve)
        args = [str(client), f"https://{host}:{port}/tls"]
        if case == "cancel":
            args.append("cancel")
        proc = subprocess.run(args, env=env, capture_output=True, timeout=6)
        server.result()
        assert proc.returncode == (0 if case in ("success", "cancel") else 1), proc
    print(f"PASS {case}")


if __name__ == "__main__":
    client = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as directory:
        context, ca = make_certs(directory)
        for case in ("success", "unknown-ca", "wrong-host", "cancel"):
            exercise(client, context, ca, case)
