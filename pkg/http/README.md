# HTTP/1.1

This package provides response framing and request construction. A
`Request` takes an HTTP or HTTPS URL, accepts ordered header fields, and
can take an owned byte body or encode a JSON value. The URL parser accepts
ASCII DNS names, IPv4 addresses, and bracketed IPv6 literals with optional
ports, and rejects user info and fragments.

Create an explicit `Client.new()`, build a `Request.new(method, url)`,
and call `client.send(request)`. It returns a response once its headers
have arrived; `response.status()` and `response.read(mut buffer[..])`
report the status and stream the body. Dropping an incomplete response
closes the connection rather than draining it. Status codes such as 404
are responses, not transport errors. Use `var client = Client.new()`;
`send` takes a mutable borrow to check out an idle connection. After reading a
body to completion, call `client.release(move response)` to return its clean
connection to the same client. Release never reads or waits; it closes the
stream if framing is incomplete, has failed, or requires a close. Dropping a
response, even a complete one, also closes it. The client keeps up to eight idle
connections across origins for reuse within 30 seconds; expiry is checked on
pool operations. A stale connection can fail a send; no request is replayed.
A client is not a shared pool across tasks.

HTTPS uses [pkg/tls](../tls/README.md) with optional `http/1.1` ALPN and
system trust. `Client.with_root(move der)` instead trusts one private DER CA
for the lifetime of that client's pool. Build normally with `bhopc build`;
`pkg/http/build.sh` is a compatibility wrapper around the same command.

Run the scripted exchange without networking:

```sh
python3 tests/run.py --jobs 1 tests/packages/http
```
## Event streams

Set `Accept: text/event-stream` on a request, then consume the response with
`response.events(null)` or pass an idle duration instead of `null`. This
requires status 200 and a single `Content-Type: text/event-stream` header.
`events.next()` returns one event with `kind`, `data`, and `id`, or `null`
at end of stream. Use a short scope for `send` and a separate scope for
`next`. The idle limit applies to waits for body bytes, including comment
heartbeats. Cancellation, idle timeout, and malformed events stop the reader;
drop it to close the stream. The reader limits lines to 8 KiB and event data
to 64 KiB, rejects invalid UTF-8, and does not reconnect automatically.

## Custom streams

`http.send_on[S](move stream, request)` sends a request over an already
connected `S: io.Source + io.Sink` (such as `net.TcpConn` or a scripted memory
stream) and returns an owned streaming `StreamResponse[S]` (which also
implements `io.Source`, as does `Response`).
The request URL supplies the HTTP authority, not the physical destination.
HTTP retries short writes. A nonempty read returning zero means end of stream;
real streams must make operations cancellable under the current scope. Custom
streams are neither dialed nor pooled by this package. This entry point only
accepts HTTP URLs: it cannot verify a custom stream's TLS peer. It uses the
same request serializer, response decoder, and optional SSE reader as the URL
client.

## HTTP/1.1 server and router

`pkg/http` includes a keep-alive HTTP/1.1 server (`Server`), static and
parameterized router (`Router`: exact paths, `:param`, `*wildcard`), and
unified request/response `Context` supporting both single-write buffered
responses (`text`, `bytes`, `json_reply`, `json_value_reply`, `json_str`,
`no_content`, `redirect`) and streaming chunked / SSE responses
(`write_head_chunked`, `write_chunk`, `sse_head`, `sse_event`,
`finish_chunked`). Use `http.serve_mem(req_bytes, shared_router)` to test
handlers and routers in memory without sockets. See `samples/http/` for
complete API server, streaming reverse proxy, embedded debug server, and
keep-alive benchmark examples.
