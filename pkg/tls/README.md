# Verified TLS client streams

`tls.connect(host, port, options)` returns an owned `tls.Stream` implementing
`io.Source` and `io.Sink`. Pass the original DNS name or IP, not a URL or a
pre-resolved substitute. Dial is complete only after peer authentication.
Use `task_scope` deadlines. Reads and writes may be short. Do not retry an
operation after cancellation or an I/O failure: drop the stream instead.

- The default is system trust and TLS 1.2 or newer. `root_der` replaces the
  system anchors with a single private DER CA for that dial. Host/IP checking
  is always enabled. There is no plaintext fallback.
- `alpn` offers one printable ASCII protocol identifier. An empty identifier
  means no offer. Set `require_alpn` to reject a server that does not select
  that identifier before sending any application data.
- `preamble` optionally sends 1–1,024 public bytes and requires a specific
  one-byte reply before starting TLS. A refusal aborts the connection. Never
  put secrets in this unencrypted request. This is not a general socket upgrade.
- macOS uses Network.framework and Security.framework, including platform
  resolution. Linux uses OpenSSL 3 with `pkg/net` and needs development
  headers. The package manifest selects the native sources. There is no
  requirement for a caller-visible socket descriptor.

Run `python3 .github/package_tests.py --packages '["tls","http"]' --compiler ./build/bhopc`.
The loopback fixtures use a temporary private CA and Python's TLS server;
no external network, installed certificates or changes to system trust are needed.
