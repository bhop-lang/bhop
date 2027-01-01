# Native PostgreSQL client

`pkg/pg` implements protocol 3.0 in BunnyHopper, without libpq. Connections
own a stream and a session. Use a `task_scope` deadline around network I/O.

```c
import "pkg/pg";
import "pkg/pg/wire";

fn lookup(host: str, password: []u8, id: str) wire.Reply ! wire.Error {
    var conn = try pg.connect_scram(host, 5432, "app", "app", password, .{});
    let rows = try conn.query("SELECT name FROM users WHERE id = $1", [_]?str{ id });
    try conn.close();
    return move rows;
}
```

- `connect_scram` requires both verified TLS and SCRAM-SHA-256. It rejects
  unchallenged success, cleartext password or MD5 challenges, an invalid server
  signature, and iteration counts outside 4,096–1,000,000. Passwords must be
  1–1,024 printable ASCII bytes. No SASLprep or SCRAM-SHA-256-PLUS yet.
  The client borrows the password during startup and does not store it in
  the connection. Cryptographic operations use [pkg/crypto](../crypto/README.md).
- `connect_tls(host, port, user, database, options)` verifies the server but
  expects no password challenge. Both TLS functions use [pkg/tls](../tls/README.md)
  with system trust or a single private DER CA passed in `root_der`. The
  default sends SSLRequest; `direct = true` selects direct TLS with mandatory
  `postgresql` ALPN on PostgreSQL 17+. Neither mode falls back to plaintext.
- `connect_plain(addr, user, database)` is **unencrypted**, for isolated,
  trusted transports only. It never answers password challenges.
- `conn.query` binds text parameters. `conn.simple` sends one simple query.
  Inspect `conn.state()` after errors; drop a closed connection. `conn.close()`
  consumes the connection, sending Terminate if synchronized. Dropping it
  releases the stream without protocol I/O or replay.

## Low-level session contract

`pkg/pg/wire` also operates directly on a supplied `io.Source` + `io.Sink`.

- Pair `wire.Session.new()` with one stream. Pass `wire.startup(user, database)`
  to `session.exchange(mut stream, request)` for passwordless startup or use
  `session.start_scram(mut stream, request, password)` with a verified TLS
  stream. `wire.Session.established()` skips startup **only** for
  an already-idle UTF-8 session with no unread input.
- Send one operation at a time. Use `wire.extended(sql, params)` with `$1`,
  `$2`, … and `[]?str` text parameters. `null` is SQL NULL, not an empty string.
  `wire.simple(sql)` supports a single result; never interpolate untrusted
  values. Multiple results, binary formats, COPY and pipelining are unsupported.
- `wire.Reply` owns its text rows, column names and type OIDs. It also reports
  command tags, DML counts, notices, notifications and parameter updates.
  Responses are buffered, not streamed. Limits are 10,000 bytes for startup,
  16 MiB per frame length field and 64 MiB of wire bytes per response.
- On ordinary SQL errors, `exchange` drains through `ReadyForQuery` before
  returning `Error.Server`. Read `session.state()` for `Idle`, `Transaction`
  or `Failed`; a failed transaction can issue `ROLLBACK`. An invalid operation
  for the current state fails before writing. Protocol or transport failure,
  unsupported messages, startup failure and fatal errors leave the session
  `Closed`. Discard that stream. `wire.terminate()` also ends the session,
  without waiting for a response.

## Run the offline suite

From the repository root, with a built compiler (`make -j4 compiler`):

```sh
python3 .github/package_tests.py --packages '["pg"]' --compiler ./build/bhopc
```

This reconstructs the expected frames from the declared calls and results
using Python's network-order packing, then runs the native client against the
scripted peer. Neither step needs a socket, PostgreSQL, libpq, credentials,
Docker or third-party Python packages. After editing the package, rebuild the
compiler bundle or set `BHOPC_STD="$PWD/lib/std"` and `BHOPC_RUNTIME="$PWD/runtime"`
in the command environment to test the checkout directly.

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

## What the tests check

The suite runs 10 scenarios (15 turns) at transfer caps of 1, 7 and 65,536
bytes. `client.bhop` builds packets from the declared calls, not the expected
bytes. `outcomes.bhop` normalizes decoded replies, errors and session state
without consulting `want`. The peer checks the outgoing bytes and requires
complete delivery; the result comparison checks what the client decoded.
Recovery cases reuse the same session through the next query.

`boundaries.bhop` separately checks malformed and truncated responses, failed
writes, unsupported authentication, rejection of closed-session reuse and a
9,000-byte value that must survive buffer growth and a subsequent query.

## Opt-in live tests

```sh
python3 tests/packages/pg/live.py
python3 tests/packages/pg/live.py --opt 3 --major 18
```

Requires Docker with local `postgres:16` and `postgres:18` images (or select
one `--major`) and `/usr/bin/openssl`. No images are pulled. Run only on a
trusted development machine: the disposable trust-authenticated server is
reachable by local processes on a random loopback port. The harness also
starts a separate SCRAM server, creates temporary credentials and a private
CA, and removes the containers, anonymous volumes, networks and files on exit.
It does not connect to an existing database or use its credentials.

The native executable checks `pg_stat_ssl`, startup errors, prepared text
parameters, a 20 KB result, constraint diagnostics and transaction recovery.
Both versions run SSLRequest and 18 also runs direct TLS. The required-SCRAM
client must reject the trust-only server. The offline tests separately check
the RFC 7677 transcript, malformed challenges and incorrect server signatures.

Protocol references:
[flow](https://www.postgresql.org/docs/18/protocol-flow.html),
[message formats](https://www.postgresql.org/docs/18/protocol-message-formats.html),
[error fields](https://www.postgresql.org/docs/18/protocol-error-fields.html).
