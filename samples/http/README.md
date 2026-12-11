# HTTP Server Samples (`samples/http/`)

Examples and benchmarks built on `pkg/http` (`Server`, `Router`, `Context`):

- **`api_server.bhop`** — JSON API microservice (`/health`, `/users/:id?format=json`, `POST /echo`, `/events` SSE stream).
- **`reverse_proxy.bhop`** — Streaming HTTP/1.1 reverse proxy forwarding requests to an upstream origin and streaming chunks back with `write_head_chunked` / `write_chunk`.
- **`debug_server.bhop`** — Lightweight embedded diagnostic server running inside a scoped background task with clean cancellation on `s.cancel()`.
- **`bench_client.bhop`** — Native multi-threaded BunnyHopper keep-alive benchmark (8 concurrent connections × 10,000 requests = 80,000 requests per scenario).
- **`bench.py`** — External Python keep-alive benchmark driver with p50/p99 latency reporting against `api_server`.

## Running the native benchmark

```sh
bhopc build samples/http/bench_client.bhop -o /tmp/http_bench --opt=3
/tmp/http_bench
```
