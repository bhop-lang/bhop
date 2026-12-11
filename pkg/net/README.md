# IP networking

`pkg/net` provides TCP and UDP over IPv4 and IPv6 on Linux, macOS and Windows ARM64. It uses
[`std/os.OwnedFd`](../../docs/std.md#80-descriptor-ownership-and-readiness)
to wait under the current scope's cancellation and deadline. Its public
socket operations are safe to call. On the socket path, the private C shim
issues nonblocking operations and does not park tasks.

- `SocketAddr` holds an `IpAddr` and port. `Ipv6Addr`, `IpAddr`, and
  `SocketAddr` implement `Plain`, `Eq`, and `Format`, and support
  `IpAddr.parse` / `SocketAddr.parse` as well as `IpAddr.v4`,
  `SocketAddr.loopback_v4(0)`, `SocketAddr.loopback_v6(0)`, and
  `SocketAddr.unspecified_v4(0)` / `unspecified_v6(0)`.
  An IPv6 socket accepts IPv6 traffic only.
- `listen(addr)` returns an owned `TcpListener`. Unix listeners use
  `SO_REUSEADDR` and Windows listeners use `SO_EXCLUSIVEADDRUSE`.
  `local_addr()` gives the bound address, `accept()` returns an owned
  `TcpConn`, and `close()` consumes the listener.
- `connect(addr)` returns an owned `TcpConn`. It implements `io.Source` and
  `io.Sink` (composing directly with `io.Reader` and `io.Writer`), and its
  `read`/`write` methods take `self` so concurrent tasks can read and write
  full-duplex under a `scope`. `local_addr()`, `peer_addr()`, `shutdown(how)`,
  and `close()` are also provided; dropping any socket closes it.

- `UdpSocket.bind(addr)` returns an owned datagram socket. `send_to` and
  `recv_from` take `self`. `send_to` sends one datagram, including an empty
  one. `recv_from` returns the number of bytes copied, the sender's address,
  and whether the datagram was truncated. `close()` consumes the socket.

- `resolve(host)` returns IPv4 and IPv6 addresses in system resolver order.
  It respects local resolver policy and does not guarantee a particular
  order or deduplication. Construct a `SocketAddr` with an address from the
  result and the port you want to connect to. Hostname dialing and address
  racing are not part of this API.

A cancelled lookup releases its BunnyHopper caller immediately; the native
resolver may finish later. The package starts at most four native lookups
at once, including abandoned ones, and rejects excess requests with the OS
error `EAGAIN` rather than queuing them. Results are limited to 256 addresses.
No scheduler or privileged standard-library changes are needed.

The compiler links the socket shim from the package manifest when a program
imports `pkg/net`. Run the package suite from the repository root with
`python tests/run.py tests/packages/net`.

HTTP, TLS, and DNS record queries are outside this slice. The
[HTTP client transport](../../docs/std.md#client-transport) dials a host and
port and returns an owned byte stream. It does not require an `OwnedFd`: on
macOS, Network.framework can own the connection from hostname dialing through
TLS and I/O.
