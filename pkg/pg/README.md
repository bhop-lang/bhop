# Native PostgreSQL client — test groundwork

There is no importable driver yet. This milestone defines a PostgreSQL 3.0
client profile and tests its offline peer, **not** client conformance. The
planned runtime implementation is BunnyHopper, without a libpq dependency.

## Run the offline suite

From the repository root, with a built compiler (`make -j4 compiler`):

```sh
python3 tests/packages/pg/check_vectors.py
python3 tests/run.py --compiler ./build/bhopc --jobs 1 tests/packages/pg
```

The first command reconstructs the expected frames from the declared calls
and results using Python's network-order packing. The second runs the native
`io.Source` / `io.Sink` peer and its self-tests. Neither needs a socket,
PostgreSQL, libpq, credentials, Docker or third-party Python packages.

## Transcript contract

[`protocol.txt`](../../tests/packages/pg/protocol.txt) is UTF-8. Each `case`
starts a fresh session. Cases without `startup` start at idle `ReadyForQuery`
with UTF-8 text. Keep the same session across all turns of one case, including
errors. Blank lines separate cases. One turn consists of:

1. `call` and a JSON object describing the operation and arguments.
2. `>` lines with exact frontend frames, then `<` lines with backend frames.
   Hex fields are the tag (absent on startup), length including its own four
   bytes but not the tag, and body (`-` for empty). Adjacent frames are
   concatenated. Frame boundaries are **not** transport boundaries.
3. Optional `eof` after a truncated response. Otherwise extra reads fail.
4. `want` and a JSON object describing the observable outcome. Row values are
   text or null before application mapping. Column labels and type OIDs are
   positional. Status `I`, `T` or `E` comes from `ReadyForQuery`, not from a
   command tag. Notice and notification fields are per-turn events.

These are canonical **choices** for this client, not the only legal PostgreSQL
encodings. Startup sends user then database. The scripted successful startup
uses AuthenticationOk without a challenge. Extended queries use unnamed
statements and portals, inferred parameter types, default text formats and
Parse/Bind/Describe-portal/Execute-all/Sync in one batch. The error cases
require recovery before the next request. The simple query path is a protocol
exercise, not a recommendation to interpolate SQL values.

## Connecting a driver

For each limit (1, 7, 65536), load `scripts(limit)`. Dispatch each
`turn.request` through the same client state with `mut turn.peer` as its
transport. Pass the independently observed outcome to `turn.accepts`.
A successful turn requires matching bytes, complete consumption, no prior
transport errors and a matching JSON result. Validate that the client has
processed all buffered responses too: transport delivery alone does not
establish protocol synchronization. The current `exercise` function only
checks the peer; never give the driver the expected results or request bytes.

Live PostgreSQL interoperability, TLS, authentication challenges, cancellation,
COPY and pipelining need separate coverage. Protocol references:
[flow](https://www.postgresql.org/docs/18/protocol-flow.html),
[message formats](https://www.postgresql.org/docs/18/protocol-message-formats.html),
[error fields](https://www.postgresql.org/docs/18/protocol-error-fields.html).
