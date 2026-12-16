# Edge Implementation Details

This document describes how `confide-edge` works **today**, at code level:
its classes, the data structures they hold, and how a request moves through
them. For the target design see [edge_arch.md](edge_arch.md); for the server
see [implementation_details.md](implementation_details.md).

Library: [src/lib/confide/edge/](src/lib/confide/edge/). Executable:
[src/app/edge/main.cpp](src/app/edge/main.cpp).

---

## 1. Overview

### 1.1 Components

```
┌────────────────────────────────────────────────────────────────────────┐
│ app/edge/main.cpp      process hardening, wiring, signals         §2   │
├────────────────────────────────────────────────────────────────────────┤
│ relay.cpp              RelayServer: mTLS listener, request checks,     │
│                        next-hop connections, body pipe            §6   │
│ management.cpp         ManagementServer: GET /status, periodic    §9   │
│                        jobs (denial summaries, cert expiry)            │
├────────────────────────────────────────────────────────────────────────┤
│ router.cpp             Router: policy, Via loop check, routes,    §4   │
│                        next hops marked down                           │
│ pool.cpp               ChunkPool / Lease: the mlock()ed buffer    §5   │
│ stats.cpp              EdgeStats: counters and live streams       §7   │
│ audit.cpp              AuditLog / StdoutSink: JSON log lines      §8   │
├────────────────────────────────────────────────────────────────────────┤
│ config.cpp             EdgeConfig: edge.toml, validated           §3   │
└────────────────────────────────────────────────────────────────────────┘
  below: common (Error, names, time), logging (TechLog, ILogSink),
         net (NeighborTrust, TLS contexts, wire headers), config (toml_util)
```

The library must **not** depend on `transaction`, `storage`, `retention`,
`api`, `auth` or `ldapclient` (edge_arch.md §11.1): the edge never stores
or interprets transfer data, it only relays it. The `confide-edge` target
enforces this. `config` is linked privately, for `toml_util` only.

### 1.2 Who owns what

`serve()` in `main.cpp` creates every object on its stack. Each component
takes the others by reference, so they all live until `serve()` returns:

```
serve()
 ├─ std::shared_ptr<ChunkPool> pool   ──┐ shared with both servers
 ├─ Router        router              ──┤ by reference
 ├─ AuditLog      audit               ──┤
 ├─ EdgeStats     stats               ──┤
 ├─ std::unique_ptr<RelayServer>      ◄─┘ uses pool, router, audit, stats
 └─ std::unique_ptr<ManagementServer> ◄── reads pool, router, stats; flushes audit
```

`EdgeConfig` is owned by `main()` and passed by `const&` to everything.
It is never changed after loading, so it needs no lock.

### 1.3 Threads

| Thread(s)       | Runs                                                            |
| --------------- | --------------------------------------------------------------- |
| main            | `signal_io`: waits for SIGINT/SIGTERM, then `stop()` + `wait()` |
| relay workers ¹ | one shared `io_context`; each connection has its own strand     |
| management (1)  | its own `io_context`: `/status`, the 60 s and 24 h timers       |

¹ `listener.threads` of them (0 = number of cores).

Code on a connection's strand never runs at the same time as other code on
that strand, so per-connection state needs no lock. Shared objects (pool,
router, stats, audit) each have their own mutex (§10).

---

## 2. Startup and process hardening (`main.cpp`)

Order in `main()`:

1. **`harden_process()`**, before any file is read, so neither the TLS key
   nor later the pool can ever end up in a core file (E-1):
   - `setrlimit(RLIMIT_CORE, 0)`: no core dumps;
   - `prctl(PR_SET_DUMPABLE, 0)`: no core dumps even if the limit is
     raised again, and no `ptrace` or `/proc/<pid>/mem` access by other
     processes of the same user.
2. `load_config(path)` (§3). Errors go to stderr; exit code 1.
3. `TechLog` writing to `StdoutSink` (§8.1). Config warnings are logged.
4. `serve()`:
   1. `ChunkPool::create()` with `lock = true` (§5). If the pool could not
      be locked and `allow_unlocked` is set, a warning is logged.
   2. `Router`, `AuditLog`, `EdgeStats`.
   3. `RelayServer::create()` builds the TLS contexts;
      `ManagementServer::create()`.
   4. The signal handler is installed **before** `start()`, so an early
      signal is not lost.
   5. `relay->start()`, then `management->start()`. If management fails,
      the relay is stopped again.
   6. `signal_io.run()` blocks until a signal arrives. Then
      `relay->wait()`, `management->wait()`, and a last `audit.flush()` so
      pending denial summaries are written.

The edge writes nothing to disk: all logs go to stdout, which journald
collects, and transfer data stays in the pool.

---

## 3. Configuration (`EdgeConfig`, `load_config`)

Source: [config.hpp](src/lib/confide/edge/config.hpp),
[config.cpp](src/lib/confide/edge/config.cpp). Example:
[config/edge.example.toml](config/edge.example.toml).

`load_config(path)` reads `edge.toml`. `parse_config(text, base_dir)` does
the same from a string, for tests. Both run the internal `Parser`, which
fills an `EdgeConfig` section by section and returns `validation` on the
first mistake. Relative paths are resolved against the file's directory.
Unknown keys are not errors: they are collected in `EdgeConfig::warnings`
and logged at startup.

### 3.1 Structures

```
EdgeConfig
 ├─ name                  this edge's name, also what it appends to X-Confide-Via
 ├─ listener  ListenerCfg   [listener]
 ├─ tls       EdgeTlsCfg    [tls]
 ├─ management ManagementCfg [management]
 ├─ buffer    BufferCfg     [buffer]
 ├─ neighbors vector<NeighborCfg>  [[neighbor]]
 ├─ routes    vector<RouteCfg>     [[route]]
 ├─ hop_down_s, max_hops
 ├─ log       EdgeLogCfg    [log]
 └─ warnings  vector<string>
```

Fields with their defaults:

- **`ListenerCfg`**: `bind` ("0.0.0.0"), `port` (8443), `threads` (0 = cores).
  The relay port, serving exactly the server's `/internal` API (E-7).
- **`EdgeTlsCfg`**: `cert`, `key`. Required. Used as server towards upstreams
  and as client towards downstreams, so the certificate needs both
  serverAuth and clientAuth.
- **`ManagementCfg`**: `enabled` (true), `bind` ("127.0.0.1"), `port` (9090),
  `token` (""). `bind` may also be `host:port` or `[v6]:port`.
- **`BufferCfg`**: pool size and per-stream flow control, see §3.3.
- **`NeighborCfg`**: `name`, `host`, `port` (8443), `ca`, `cert_name`
  (default: `host`), `send_to`, `send_any`. A machine on either side.
  `send_to = ["*"]` becomes `send_any = true`.
- **`RouteCfg`**: `destination` (a server name, or `"*"` for the default
  route), `next` (neighbour names, tried in order).
- **`EdgeLogCfg`**: `level` (info), `log_paths` (false). `format` must be
  `"json"`.

`EdgeConfig::find_neighbor(name)` returns the `NeighborCfg*` or `nullptr`.

### 3.2 Validation rules

- `name`, neighbour names and destinations: 1–64 characters of `[A-Za-z0-9._-]`.
- `max_hops` in [1, 32] (default 4). `hop_down_s` default 30.
- `tls.cert` and `tls.key` are required: every hop uses mutual TLS.
- Management: when it listens on a non-loopback address, a `token` is
  required. A token must be at least 16 characters.
- Neighbours: at least one. Names and `cert_name`s must be unique; a
  neighbour may not use the edge's own name; `ca` is required;
  `"*"` in `send_to` must be the only entry.
- Routes: no duplicate destination; no route to the edge itself; each
  `next` must name a neighbour **with a `host`** (one we can connect to).
  No routes at all is only a warning ("every push will be refused").
- Policy notes (warnings): a neighbour with `send_to = ["*"]`, or one
  allowed to send to a destination no route leads to.

### 3.3 `[buffer]` and its checks

| Key                      | Default        | Meaning                                           |
| ------------------------ | -------------- | ------------------------------------------------- |
| `max_bytes`              | 2 GiB          | Pool size (§5)                                    |
| `chunk_bytes`            | 1 MiB          | Chunk size, 4 KiB–64 MiB                          |
| `min_stream_chunks`      | 2              | Chunks guaranteed to each stream                  |
| `max_streams`            | 64             | Bodies relayed at once                            |
| `per_conn_bytes`         | 512 MiB        | Upper limit of one stream's cap                   |
| `initial_conn_bytes`     | 16 MiB         | Cap before a drain rate is measured               |
| `max_drain_s`            | 120            | Cap = drain rate × this (§6.5)                    |
| `high_mark` / `low_mark` | 1.0 / 0.75     | Stop / resume reading at this share of the cap    |
| `sender_io_timeout_s`    | 300            | The senders' I/O timeout (forwarder `io_timeout`) |
| `stall_s`                | 60             | No downstream progress this long → 503            |
| `allow_unlocked`         | false          | Keep running if `mlock()` fails                   |
| `ack`                    | `"end_to_end"` | The only value supported                          |

Hard checks:
- `max_streams × min_stream_chunks × chunk_bytes ≤ max_bytes`, so every
  admitted stream can always get its guaranteed chunks (§5.6);
- `per_conn_bytes ≥ min_stream_chunks × chunk_bytes`;
- `0 < low_mark < high_mark ≤ 1`; `max_drain_s`, `stall_s`,
  `sender_io_timeout_s` > 0.

Warnings:
- `max_drain_s` not clearly below `sender_io_timeout_s` (3 × drain > 2 ×
  timeout): a full queue might outlast the sender's patience;
- `stall_s ≥ sender_io_timeout_s`: the sender would give up first;
- `drain_grace_s` is accepted but ignored (buffered mode only).

---

## 4. Routing and policy (`Router`)

Source: [router.hpp](src/lib/confide/edge/router.hpp),
[router.cpp](src/lib/confide/edge/router.cpp). Design: edge_arch.md §4.2, §5.4.

`Router` answers three questions per request and remembers one thing:
which next hops are currently down.

### 4.1 State

```
const EdgeConfig& cfg_
Clock clock_                                   steady_clock::now, replaceable in tests
std::mutex mu_
std::map<string, time_point> down_until_       neighbour -> skip until
```

### 4.2 Operations

Checks, used by the relay for every request:

- **`check_policy(from, dest)`**: `from` must be a neighbour, and `dest`
  must be in its `send_to` (or it has `send_any`).
  Error: `forbidden` (403).
- **`check_via(via)`**: splits `X-Confide-Via` and refuses if this edge's
  name is already in it (a loop), or if adding it would exceed `max_hops`.
  Error: `unknown_destination` (422), because this is a configuration
  error, not a transient one.
- **`next_hops(dest)`**: finds the route (an exact destination match wins,
  otherwise `"*"`) and returns its `next` list in order, **without** the
  hops marked down.
  Errors: `unknown_destination` (422) if there is no route,
  `unavailable` (503) if every hop is down.

Down hops and `X-Confide-Via` helpers:

| Method                    | Does                                            |
| ------------------------- | ----------------------------------------------- |
| `mark_down(n)`            | `down_until_[n] = now + hop_down_s`             |
| `mark_up(n)`              | Erases `n`                                      |
| `is_down(n)`              | `now < down_until_[n]`                          |
| `append_via(via)`         | `"a, b"` → `"a, b, <name>"`; empty → `"<name>"` |
| `split_via(via)` (static) | `"a, b"` → `{"a", "b"}`, trimmed, empty dropped |

A down entry simply expires: after `hop_down_s` the hop is tried again
without any explicit reset.

---

## 5. Chunk pool (`ChunkPool`, `Lease`)

Source: [pool.hpp](src/lib/confide/edge/pool.hpp),
[pool.cpp](src/lib/confide/edge/pool.cpp). Design: edge_arch.md §6.2, §6.4.

All data relayed through the edge goes through one fixed memory buffer,
created once at startup, cut into equal chunks and shared between streams.
The rules below keep two promises:

- the edge never uses more than `buffer.max_bytes` of buffer memory;
- once a stream is admitted, it can always make progress.

### 5.1 Structures

```
Chunk        { std::byte* data; size_t size; uint32_t index; }   a view, no ownership
PoolOptions  { max_bytes, chunk_bytes, min_stream_chunks, max_streams, lock, allow_unlocked }
PoolStats    { chunk_bytes, total_chunks, free_chunks, streams, waiting, locked }

ChunkPool
 ├─ base_, mapped_, locked_, total_      the mapping
 ├─ mu_                                  guards everything below, and every Lease::held_
 ├─ free_                 vector<uint32_t>   stack of free chunk indices
 ├─ reserved_outstanding_ uint64             reserved chunks not taken yet
 ├─ streams_              uint32             live leases
 └─ waiters_              deque<Waiter>      FIFO of pending takes (lease, executor, handler)

Lease
 ├─ pool_  shared_ptr<ChunkPool>          keeps the pool alive while a lease exists
 └─ held_  vector<uint32_t>               indices it holds
```

### 5.2 Layout

`ChunkPool::create()` maps one contiguous region and divides it:

```
base_
 │
 ▼
 ┌────────┬────────┬────────┬────────┬─────┬─────────┐
 │chunk 0 │chunk 1 │chunk 2 │chunk 3 │ ... │chunk N-1│   N = max_bytes / chunk_bytes
 └────────┴────────┴────────┴────────┴─────┴─────────┘
   chunk_bytes each (1 MiB by default)
```

- A chunk is identified only by its **index**. Its address is
  `base_ + index * chunk_bytes` (`pop_chunk`).
- `free_` is filled in reverse, so chunk 0 is handed out first.
- After startup the pool never allocates again. Taking or returning a chunk
  is a `push_back` or `pop_back` on a vector of integers, under `mu_`.

`create()` fails with `validation` if `max_bytes` cannot hold even one
stream's `min_stream_chunks`, and with `io` if the region cannot be mapped,
or cannot be locked while `allow_unlocked` is false.

### 5.3 Leases: one per stream

Each request **with a body** gets a `Lease` from `admit()` (§6.3 step 4).
Admission is where overload control happens:

| Check                                | If it fails                       |
| ------------------------------------ | --------------------------------- |
| `streams_ < max_streams`             | `throttled` (HTTP 429)            |
| `shared_free() >= min_stream_chunks` | `throttled`: "memory buffer full" |

On success the lease **reserves** `min_stream_chunks` chunks. No chunk is
handed over yet. The pool increases `reserved_outstanding_`, which removes
those chunks from what other streams can take:

```
shared_free = free_.size() − reserved_outstanding_
```

New streams are refused when memory is short, but streams that are already
running are never starved. Admission is the only place a stream can be
turned away.

### 5.4 Taking a chunk: `Lease::async_take` → `ChunkPool::take`

A request is served immediately in either of two cases:

1. **From its own reservation**: the lease holds fewer than
   `min_stream_chunks`. The reserved chunks are guaranteed to be in `free_`,
   because `shared_free` never counted them.
2. **From the shared pool**: `shared_free() > 0` *and nobody is already
   waiting*. The "nobody waiting" check stops newcomers from jumping ahead of
   streams already in the queue.

Otherwise the request joins `waiters_`, one FIFO queue shared by all leases.
At most one take may be pending per lease.

The result is always delivered with `asio::post` to the caller's own
executor (its strand), never run directly inside `take`. This means:

- user code never runs while `mu_` is held, so re-entering the pool cannot
  deadlock;
- each stream's handler runs on that stream's strand, so the stream needs no
  locking of its own.

That is why every pool function collects completions into a
`std::vector<Ready>` while holding the lock and calls `complete(ready)` only
after releasing it.

### 5.5 Returning a chunk, ending a stream

`give_back(chunk)`:
1. `OPENSSL_cleanse` wipes the chunk to zero **before** it is reused, so one
   stream's data can never reach another stream.
2. The pool checks that the chunk belongs to this lease. If it doesn't, the
   call is ignored instead of corrupting the free list.
3. The index goes back on `free_`. If the lease is now below its minimum,
   the chunk is counted again as reserved for that lease.
4. `serve_waiters()` hands free chunks to the oldest waiters first.

`~Lease` → `release()` cleans everything up, even when the stream ended on
an error: any pending take finishes with `operation_aborted`; every chunk
the lease still holds is wiped and returned; its unused reservation is
released and `streams_` goes down by one; waiters are served from the
memory that just came free.

`Lease::cancel()` only ends a pending take with `operation_aborted`. The
relay uses it to wake a reader when the writer has failed.

### 5.6 Why it cannot deadlock

The risk with a fixed pool is that every stream holds one chunk and waits
for a second that will never come free. This design rules that out: each
admitted stream always gets its first `min_stream_chunks` immediately, and
admission refuses any stream whose reservation would not fit. Every stream
therefore has enough to read into one chunk while writing out another, and
only *extra* chunks are ever waited for. The config check
`max_streams × min_stream_chunks × chunk_bytes ≤ max_bytes` (§3.3) makes
sure the stream limit, not memory, is what normally refuses streams.

### 5.7 Why `mmap` instead of `new` / `std::vector`

The benefits are mostly about **security and predictability**, not speed:

- **`mlock` covers exactly our pages** (E-1: never written to swap).
  `mlock` works on whole 4 KiB pages. On heap memory it would also lock
  whatever other objects share the first and last page, and `munlock`
  would *unlock* them, which could unpin other locked secrets such as keys.
- **`MADV_DONTDUMP` covers exactly our pages** (E-1: never in a core dump).
  Same page problem: on the heap it would also hide unrelated data from
  core dumps, or miss the edges of our buffer.
- **Page-aligned by construction.** `mmap` always returns page-aligned
  memory, so both calls above apply cleanly to the whole region.
- **Memory really goes back to the OS on `munmap`.** `free`/`delete` may
  keep the memory in the allocator's cache, where it could be handed to
  another part of the process. Here it is wiped (`OPENSSL_cleanse`),
  unlocked and unmapped in `~ChunkPool`.
- **No fragmentation, fixed memory ceiling.** Buffer memory is set once at
  startup (`max_bytes`) and never grows. There is no `malloc` in the data
  path, so nothing can fail under load and there is no OOM surprise.
- **Fails at startup, not mid-transfer.** If the memory cannot be mapped or
  locked (for example `RLIMIT_MEMLOCK` too low), the service refuses to
  start, with a message naming `LimitMEMLOCK=infinity` in the systemd unit
  or `buffer.allow_unlocked = true`.
- **Zero-filled by the kernel.** Anonymous mappings start as zero pages, so
  old data from elsewhere can never appear in a chunk.

`malloc` does use `mmap` internally for large blocks, but it does not let us
pick the flags or guarantee that the region belongs only to us. That
ownership is exactly what `mlock` and `madvise` need.

**Page residency.** With `lock = true`, `mlock` forces the whole region into
RAM right away, so resident memory equals `max_bytes` from the start. With
`lock = false`, or when `mlock` failed and `allow_unlocked` is set, pages only
get real memory the first time a chunk is written, so resident memory grows
gradually up to `max_bytes`.

---

## 6. Relay (`RelayServer`)

Source: [relay.hpp](src/lib/confide/edge/relay.hpp),
[relay.cpp](src/lib/confide/edge/relay.cpp). Design: edge_arch.md §3, §4, §6.

`RelayServer` accepts mTLS connections from neighbours, checks each
`/internal` request and relays it to the next hop over a second mTLS
connection. The forwarded request is the original header plus this edge's
name in `X-Confide-Via`; the body is streamed through the chunk pool; the
answer is passed back **unchanged** (E-7). Acknowledgement is
`end_to_end`: every success comes from the destination, never from the edge.

### 6.1 Public interface

- **`create(cfg, pool, router, audit, stats, tlog)`**: builds the TLS
  contexts (`Impl::init`). `io` or `validation` if a certificate, key or CA
  cannot be used.
- **`start()`**: binds `listener.bind:port`, starts `accept_loop` and the
  worker threads. `io` if the port cannot be bound.
- **`stop()`**: closes the acceptor and every connection; returns at once.
  Thread-safe.
- **`wait()`**: joins the worker threads, which end once every connection
  is gone.
- **`port()`**: the bound port (`port = 0` in a config built by a test
  picks a free one).
- **`~RelayServer`**: `stop()` + `wait()`.

The implementation is hidden behind `std::unique_ptr<Impl>` (pimpl), so the
header pulls in no Asio or Beast.

### 6.2 Structures (`RelayServer::Impl`)

```
Impl
 ├─ ioc                       io_context; declared first, destroyed last
 ├─ cfg, pool, router, audit, stats, tlog     shared components
 ├─ trust       shared_ptr<const net::NeighborTrust>   CA + cert_name per neighbour
 ├─ server_ctx  ssl::context                  own cert/key, requires client certs
 ├─ client_ctx  map<neighbour, ssl::context>  per neighbour with a host: trusts only its CA
 ├─ acceptor, bound_port
 ├─ mu ─┬─ started, stopping
 │      └─ conns  vector<shared_ptr<Conn>>    open upstream connections, for stop()
 └─ threads

Conn        { strand; tcp_stream* up; tcp_stream* down; }   what stop() must close
Downstream  { neighbor; unique_ptr<Stream> stream; }        open connection to a next hop
Pipe        state shared by one body's reader and writer (§6.4)
```

File-local helpers in `relay.cpp`:

- **`Endpoint`, `Match`, `match()`**: map method + path to one of the five
  `/internal` endpoints, and extract `tx` and `path` for the audit log:

  | Endpoint        | Method | Path                                          |
  | --------------- | ------ | --------------------------------------------- |
  | `create`        | POST   | `/internal/transactions`                      |
  | `get`           | GET    | `/internal/transactions/{id}`                 |
  | `commit`        | POST   | `/internal/transactions/{id}/commit`          |
  | `upload`        | PUT    | `/internal/transactions/{id}/files/{path*}`   |
  | `upload_offset` | GET    | `/internal/transactions/{id}/uploads/{path*}` |

  Any other path → `notfound` (404); a known path with another method → 405.
- **`Signal`**: a condition variable for two coroutines on one strand,
  built on a `steady_timer` that waits "forever" and is cancelled by
  `notify()`. No wake-up can be lost, because nothing runs between checking
  the condition and starting the wait.
- **`DrainMeter`**: moving average of the downstream write rate,
  `rate = 0.8 × rate + 0.2 × latest` (the first sample is taken as is).

Fixed limits:

| Constant                     | Value       | Use                                          |
| ---------------------------- | ----------- | -------------------------------------------- |
| `kHeaderLimit`               | 16 KiB      | Request header size                          |
| `kMaxJsonBody`               | 64 KiB      | Body of POST `/internal/transactions`        |
| `kMaxReplyBytes`             | 16 MiB      | Answer read from the next hop                |
| `kHandshakeTimeout`          | 30 s        | TLS handshake, both sides                    |
| `kIdleTimeout`               | 60 s        | Between requests; writing an answer upstream |
| `kDrainBytes` / `kDrainTime` | 8 MiB / 2 s | Body read and dropped after a refusal (§6.3) |

### 6.3 One upstream connection: `session()`

```
accept_loop ──► co_spawn(session) on a new strand
                 │
                 ├─ track(): register Conn (refused if stopping)
                 ├─ TLS handshake (30 s)            ─ fail ─► denied, refused_connections++
                 ├─ trust->identify(peer cert)      ─ fail ─► denied, refused_connections++
                 │     → neighbour name = `from`
                 ├─ loop: read header (60 s idle, 16 KiB)
                 │     ├─ EOF / timeout / closed ──► end
                 │     ├─ parse error ──► denied, 400, close
                 │     └─ handle() ──► keep the connection?
                 ├─ TLS shutdown (5 s)
                 ├─ close the downstream, if any
                 ├─ audit.relayed(rec) if at least one request was relayed
                 └─ forget(): unregister Conn
```

A refused certificate ends the connection **before any HTTP is read**
(§5.1). One `RelayRecord` covers the whole connection, so the audit log has
**one `relayed` line per upstream connection**, not per request.

The downstream connection (`std::optional<Downstream> down`) lives as long
as the upstream session and is reused for the next request, as long as the
same neighbour is still the first choice.

### 6.4 One request: `handle()`

Checks run in this order; the first failure answers and stops:

| Step | Check                                            | Error     | Audited as `denied` |
| ---- | ------------------------------------------------ | --------- | ------------------- |
| 1    | `match()`: one of the five `/internal` endpoints | 404 / 405 | no                  |
| 2    | `X-Confide-Relay` equals the supported version   | 400       | yes                 |
| 2    | `X-Confide-Destination` is a valid server name   | 400       | yes                 |
| 3    | `router.check_policy(from, dest)`                | 403       | yes                 |
| 3    | `router.check_via(via)`                          | 422       | yes                 |
| 3    | POST create body ≤ 64 KiB                        | 400       | yes                 |
| 3    | `router.next_hops(dest)`                         | 422 / 503 | 422 only            |
| 4    | `pool->admit()` (only if the request has a body) | 429       | no (tech log)       |

Every refusal counts `denied` in `EdgeStats`. Policy runs before anything
is forwarded, so a refused request never reaches the other side.

**Refusing a request with a body.** The connection is closed after the
answer, because the unread body would be taken for the next request. But
closing a socket with unread data makes TCP send a reset, and the sender
would lose the answer. So `drain_body()` first reads and discards up to
8 MiB or 2 s of the body, giving the sender time to read the error.

Then:

5. **Next hop.** If the open downstream is not the first choice anymore,
   it is closed. Otherwise the hops from `next_hops` are tried in order with
   `connect()`: DNS, TCP (`stall_s`), TLS handshake (30 s) with SNI and
   host-name check against the neighbour's `cert_name`, using its own
   `client_ctx` that trusts only its CA. Success → `mark_up`. Failure →
   `mark_down` for `hop_down_s` and try the next one. All failed → 503.
6. **Forwarded header.** A copy of the request header, with
   `X-Confide-Via` = `append_via(via)` and `Host` = the next hop's
   `host:port`. Everything else is passed on as received.
7. **Body.** With a body: `stats.open_stream()` and `pipe_body()` (§6.5).
   Without: the header is written. The lease is released right after
   (`lease.reset()`), so memory goes back as soon as the body is through,
   not when the answer arrives.
8. **Answer.** Read from the next hop (limit 16 MiB, timeout
   `sender_io_timeout_s`, since the destination re-hashes every file on
   commit) and written back unchanged, except `Keep-Alive`.

Outcome handling:

| What happened                             | Answer upstream | Connections     |
| ----------------------------------------- | --------------- | --------------- |
| Upstream broke during the body            | none            | both closed     |
| Next hop broke, stalled or did not answer | 503             | both closed     |
| Answer received                           | as received     | kept, see below |

When there is no answer to give, it is because nobody is left to read it.
After a normal answer, the upstream connection is kept if the client asked
for keep-alive and its body was fully read; the downstream connection is
kept if the next hop kept it.

The edge's own errors use only the server's codes: 400, 403, 404, 405, 422,
429, 503, with the server's JSON error body (`net::error_body`).

### 6.5 Streaming the body: `pipe_body()`

Two coroutines run together on the connection's strand
(`co_await (reader() && writer())`), joined by a `Pipe`:

```
upstream ──► reader ──► Pipe.queue (chunks) ──► writer ──► downstream
              │  ▲                                  │
              │  └──── space_ready ◄────────────────┤ queued ≤ low
              └──────► data_ready ─────────────────►┘
                 lease.async_take()        lease.give_back() after each write
```

```
Pipe
 ├─ queue           deque<{Chunk, filled}>   chunks read, not yet written
 ├─ queued          bytes of chunk memory in queue (full chunk size)
 ├─ reader_done, paused
 ├─ upstream_error  set by the reader
 ├─ downstream_error set by the writer
 ├─ relayed         body bytes written downstream
 └─ data_ready, space_ready   Signals
```

**Reader:** while the body is not finished, take a chunk from the lease
(waiting if the pool is busy), fill it from upstream (each read has a
`sender_io_timeout_s` timeout), push it on the queue, notify the writer.
Before each chunk, if `queued + chunk > high`, it pauses until the writer
signals space.

**Writer:** writes the header (timeout `stall_s`), then for each queued
chunk: writes it (timeout `stall_s`), gives it back to the pool, updates the
drain meter and the stream's `EdgeStats::Slot`, and wakes the reader once
`queued ≤ low`. At the end it writes the final empty piece of the body.

**Per-stream cap (§6.4).** How much one stream may hold depends on how fast
its next hop drains:

```
cap  = clamp( rate × max_drain_s   (or initial_conn_bytes before a rate exists),
              min_stream_chunks × chunk_bytes,
              per_conn_bytes )
high = max(cap × high_mark, chunk_bytes)      at least one chunk may always be queued
low  = cap × low_mark
```

A full buffer only stops **reading**. The upstream socket is then not read,
TCP's flow control fills up, and the sender is slowed down naturally. A
slow next hop never makes the edge buffer more than about `max_drain_s`
seconds of its traffic, so a full queue drains before the sender's own
timeout.

Two limits work together: the per-stream cap stops one stream from taking
too much, and the pool's FIFO (§5.4) shares what is left fairly between
streams.

**Failure.** Either side sets its error and calls `abort_both()`: cancel
the pending take, cancel both sockets, notify both signals. Both
coroutines see `pipe.failed()` and finish.

### 6.6 Shutdown

`stop()` sets `stopping`, closes the acceptor on its executor, and posts a
close of `up` and `down` to each tracked connection's strand (posted, so
the close happens on the right strand). Sessions finish, `forget()` their
`Conn`, the `io_context` runs out of work, the worker threads return, and
`wait()` joins them. A worker that throws logs the error and runs
`ioc.run()` again.

---

## 7. Statistics (`EdgeStats`)

Source: [stats.hpp](src/lib/confide/edge/stats.hpp),
[stats.cpp](src/lib/confide/edge/stats.cpp). Design: edge_arch.md §10.1.

Counters and live streams for `GET /status`. Thread-safe, one mutex.

### 7.1 Structures

```
Counters    { requests, bytes, errors, denied }         uint64 each
StreamInfo  { id, from, dest, next, queued_bytes, cap_bytes, relayed_bytes, drain_rate }

EdgeStats
 ├─ mu_
 ├─ next_id_
 ├─ streams_         map<id, StreamInfo>        bodies in flight
 ├─ by_neighbor_     map<name, Counters>        as upstream
 ├─ by_destination_  map<name, Counters>
 ├─ by_next_hop_     map<name, Counters>
 └─ refused_         connections refused before a neighbour was known

Snapshot    copies of the three maps, the streams as a vector, refused_connections
```

### 7.2 Operations

| Method                                     | Does                                          |
| ------------------------------------------ | --------------------------------------------- |
| `open_stream(from, dest, next)`            | Adds a `StreamInfo`; returns a `Slot` (RAII)  |
| `Slot::update(queued, cap, relayed, rate)` | Called by the relay's writer after each chunk |
| `~Slot`                                    | Removes the stream                            |
| `count(from, dest, next, delta)`           | Adds `delta` to each non-empty key's counters |
| `count_refused_connection()`               | Failed handshake or unknown certificate       |
| `snapshot()`                               | A consistent copy for `/status`               |

The `Slot` makes it impossible to leave a dead stream in the list: it is
removed as soon as the relay's local `slot` goes out of scope.

---

## 8. Logs (`StdoutSink`, `AuditLog`)

Source: [audit.hpp](src/lib/confide/edge/audit.hpp),
[audit.cpp](src/lib/confide/edge/audit.cpp). Design: edge_arch.md §10.2.

Everything goes to **stdout, one JSON object per line**, which journald
collects. Payload, tokens and `Authorization` headers are never logged.

### 8.1 `StdoutSink`

An `ILogSink` that writes a line plus `\n` and flushes, under one static
mutex (`StdoutSink::mutex()`) shared by every instance. The technical log
(`TechLog`, in `main.cpp`) and the audit log each have their own
`StdoutSink`, but because the mutex is shared their lines never mix.

### 8.2 `AuditLog`

```
AuditLog
 ├─ sink_       unique_ptr<ILogSink>
 ├─ log_paths_  file paths in relayed lines (can be sensitive; off by default)
 ├─ clock_      system_clock::now, replaceable in tests
 ├─ mu_
 └─ windows_    map<source, Window{start, suppressed, last_reason}>
```

Three kinds of lines:

- **`relayed`**: written by `relayed(RelayRecord)`, once per upstream
  connection. Fields: `ts`, `tx`, `from`, `dest`, `next`, `via[]`,
  `requests`, `files` (PUTs), `bytes`, `paths[]` (only with `log_paths`),
  `ms`, `result` (`"ok"`, an error code, or `"http <status>"`).
- **`denied`**: written by `denied(DenyRecord)`. Fields: `ts`, `from_ip`,
  `from`, `cert`, `dest`, `reason`.
- **`denied_summary`**: written by the rate limiting described below.
  Fields: `ts`, `source`, `count`, `since`, `last_reason`.

Empty fields are left out of the line.

**Rate limiting of `denied`.** A misconfigured or hostile peer could
otherwise flood the log. Per `source` (neighbour name, or IP before the
neighbour is known), only the **first** refusal in each one-minute window
is written. Later ones only increase `suppressed` and record
`last_reason`. When the window is over, one `denied_summary` line reports
how many were suppressed. This happens either at the source's next refusal
or from `flush()`, which the management thread calls every 60 s, so a
burst's count is not held back until the next refusal. Lines are built
under `mu_` but written after releasing it.

---

## 9. Management (`ManagementServer`)

Source: [management.hpp](src/lib/confide/edge/management.hpp),
[management.cpp](src/lib/confide/edge/management.cpp). Design:
edge_arch.md §10.1.

A separate plain-HTTP listener (default `127.0.0.1:9090`), **never on the
relay port**, so the relay stays identical to a server's `/internal` API
(E-7). It has one thread and its own `io_context`, and also runs the
periodic jobs.

### 9.1 Structures

```
CertExpiry  { what ("own certificate" | "CA of <neighbour>"), path, not_after }

ManagementServer::Impl
 ├─ ioc, thread
 ├─ cfg, pool, router (const), stats (const), audit, tlog, version
 ├─ started       for uptime_s
 ├─ mu ── certs   vector<CertExpiry>, refreshed daily
 ├─ acceptor, bound_port
 └─ stopped
```

### 9.2 `GET /status`

One request per connection (10 s timeout, then closed):

| Request                                                            | Answer                      |
| ------------------------------------------------------------------ | --------------------------- |
| Path other than `/status`                                          | 404                         |
| Method other than GET                                              | 405                         |
| Token configured, `Authorization: Bearer <token>` missing or wrong | 401 with `WWW-Authenticate` |
| Otherwise                                                          | 200, the status JSON        |

The token is compared with `CRYPTO_memcmp`, which takes the same time
whatever the input, so its value cannot be guessed from response times.

Status JSON (`status_json()`), built from `pool->stats()`,
`stats.snapshot()`, `router.is_down()` and the stored certificate dates:

```json
{
  "name": "edge-a", "version": "0.9.1", "uptime_s": 3600,
  "pool": { "bytes_total": 0, "bytes_used": 0, "chunk_bytes": 0, "chunks_total": 0,
            "chunks_free": 0, "streams": 0, "max_streams": 64, "waiting": 0, "locked": true },
  "streams": [ { "id": 1, "from": "", "dest": "", "next": "", "queued_bytes": 0,
                 "cap_bytes": 0, "relayed_bytes": 0, "drain_rate": 0.0 } ],
  "neighbors": [ { "name": "", "down": false, "host": "", "port": 8443, "send_to": [],
                   "as_upstream": {Counters}, "as_next_hop": {Counters}, "ca_expires": "" } ],
  "routes": { "<destination>": { "next": [], "counters": {Counters} } },
  "destinations": { "<destination>": {Counters} },
  "refused_connections": 0,
  "certificate_expires": "2027-…"
}
```

`{Counters}` is `{ "requests", "bytes", "errors", "denied" }`.

### 9.3 Periodic jobs

- **At `start()`, then every 24 h: `check_certificates()`.** Reads
  `not_after` of the own certificate and of every neighbour CA. Logs an
  error if one has expired and a warning if one expires within 30 days. An
  unreadable file is logged, not fatal. The result feeds `/status`.
- **Every 60 s: `audit.flush()`** (§8.2).

The jobs run even when `management.enabled = false`; only the listener is
skipped then. `stop()` simply stops the `io_context`, since there is
nothing to finish gracefully.

---

## 10. Concurrency summary

| Object                               | Lock                  | Accessed from                          |
| ------------------------------------ | --------------------- | -------------------------------------- |
| `EdgeConfig`                         | none (read-only)      | all                                    |
| `ChunkPool` (+ every `Lease::held_`) | `ChunkPool::mu_`      | relay workers; management (`stats()`)  |
| `Router::down_until_`                | `Router::mu_`         | relay workers; management (`is_down`)  |
| `EdgeStats`                          | `EdgeStats::mu_`      | relay workers; management (`snapshot`) |
| `AuditLog::windows_`                 | `AuditLog::mu_`       | relay workers; management (`flush`)    |
| stdout                               | `StdoutSink::mutex()` | every log writer (process-wide lock)   |
| `RelayServer::Impl::conns` ¹         | `Impl::mu`            | accept, sessions, `stop()`             |
| `ManagementServer::Impl::certs`      | `Impl::mu`            | management thread                      |
| per-connection state ²               | none: its strand      | that connection only                   |

¹ Also `started` and `stopping`.
² `Pipe`, `Downstream`, the HTTP parser, `RelayRecord`.

Rule used throughout: **no callback or I/O while holding a lock.** The pool
posts completions after unlocking; `AuditLog` writes lines after unlocking.
