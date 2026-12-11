# pkg/kv

An in-memory, Redis-compatible (RESP2) key-value store and single-threaded
nonblocking event-loop server built on `std/poll.Queue`, `pkg/net`,
`pkg/collections` (`Slab`, `PriorityQueue`), and `pkg/re`.

## Overview

- **`Store`** (`store.bhop`): `Map[str, Entry]` + min-heap `PriorityQueue[Expiry]`
  with lazy versioned invalidation for O(1) lookups and O(log N) TTL expiration,
  atomic `INCR`/`DECR` integer counters, and `KEYS` glob matching via `pkg/re`.
- **RESP2 codec** (`resp.bhop`): zero-allocation streaming command parser returning
  byte-range `Span`s into the connection read buffer, plus direct-to-buffer
  response encoders.
- **`Server`** (`server.bhop`): single-threaded `std/poll.Queue` event loop with
  `collections.Slab[Client]` connection table, nonblocking `try_accept` /
  `try_read` / `try_write`, pipelined command batching, write-readiness
  backpressure, idle TTL wakeups via `park_until`, and graceful `scope`
  cancellation.

## Supported Commands

`PING`, `ECHO`, `QUIT`, `GET`, `SET [EX|PX|NX|XX]`, `DEL`, `EXISTS`, `INCR`,
`DECR`, `INCRBY`, `DECRBY`, `MGET`, `MSET`, `EXPIRE`, `PEXPIRE`, `PERSIST`,
`TTL`, `PTTL`, `KEYS`, `DBSIZE`, `FLUSHDB`, `FLUSHALL`.
