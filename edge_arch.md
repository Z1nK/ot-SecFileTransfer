# Edge Relay Architecture

Status: **design draft, nothing implemented**. Requirements.md §5 lists "multi-hop routing" and "edge instances" as future work; this document is the plan for them. For the server itself see [Architecture.md](Architecture.md).

## 1. What the Edge Is

An **edge** (`confide-edge`) is a small relay installed on the boundary between two or more network zones (for example plant/OT network, DMZ, office network). Servers in different zones cannot reach each other directly; they reach each other through one or more edges.

At minimum it does four things:

1. **Relays the server-to-server API** (`/internal/transactions/...`) from a server, or another edge, to the next hop towards the destination server.
2. **Routes by destination server name**: one edge can serve several servers in several zones, and a destination can have more than one next hop (failover).
3. **Stores nothing on disk.** Payload exists only in RAM, and only while it is in transit.
4. **Buffers in memory** (the "sponge"), within a fixed budget, so that a fast leg and a slow leg do not hold each other back more than necessary.

It is **not** a server: it has no users, no transactions, no retention and no storage directory. Sending and receiving servers stay the only places where a transaction exists, and they still decide whether it is complete.

It is a **separate executable** (`confide-edge`) shipped in a **separate package** (`confide-edge`, .deb and .rpm), installed on its own on a DMZ host without the server package (§11.2).

```mermaid
flowchart LR
    subgraph Z1[Zone 1: plant network]
        A[Server siteA]
    end
    subgraph DMZ[DMZ]
        E1[edge1<br/>RAM only]
    end
    subgraph Z2[Zone 2: office network]
        B[Server siteB]
        C[Server siteC]
    end
    subgraph Z3[Zone 3: remote site]
        E2[edge2]
        D[Server siteD]
    end
    A -- "/internal push<br/>dest = siteB" --> E1
    E1 --> B
    E1 --> C
    E1 -- "dest = siteD" --> E2 --> D
```

Users and `ftc` never talk to an edge. They use their own zone's server, as today.

## 2. Ground Rules

| # | Rule | Why |
|---|------|-----|
| E-1 | No payload, metadata or tokens are written to disk: no temp files, no swap, no core dumps. Config and TLS keys are read at startup and nothing is written afterwards. | Zone boundary hosts should keep no data at rest. See §8. |
| E-2 | A transaction becomes `delivered` on the sending server **only after the destination server has answered the commit**. An edge never confirms a commit by itself. | A crashed edge loses only bytes in transit, never a transaction. |
| E-3 | Routing is **stateless per request**: every `/internal` request names its destination in a header. | An edge can restart or be replaced at any time; a retry can go through another edge. |
| E-4 | Recovery is end to end: on any failure the sending server's forwarder retries, asks the **destination** how far the earlier push got (existing FR-15 resume) and sends only the rest. Edges keep no recovery state. | Reuses the protocol that already exists; edges stay simple. |
| E-5 | Each hop is a separate TCP + TLS session. No connection goes straight from one zone to another. | Matches the zone/conduit model (IEC 62443): the DMZ ends every session. |
| E-6 | The edge is not an open proxy: only authenticated upstreams, only to destinations their policy allows. | The edge bridges zones, so it must not let anyone else across. |
| E-7 | **Same API as an origin server.** On its relay listener, an edge serves exactly the `/internal` API of a server: same paths, methods, bodies, success statuses and `{"error":"<code>","detail":"..."}` error bodies with the **existing** `ErrCode`s only. The caller cannot tell an edge from the destination, except by the headers it chose to send (§4.1). | The forwarder needs no edge-specific code path: same push, same resume, same retry rules. Edges chain without knowing what is behind them. A new error code would need a new decision in every client (transient or not). |

## 3. What Is Relayed

Only the server-to-server API that the forwarder already uses (Architecture.md §7, §8):

| Method | Path | Edge behaviour |
|--------|------|----------------|
| POST | `/internal/transactions` | Small JSON body (≤ 64 KiB), relayed as is |
| GET | `/internal/transactions/{id}` | Relayed; answer comes from the destination |
| GET | `/internal/transactions/{id}/uploads/{path*}` | Relayed; resume offset comes from the destination |
| PUT | `/internal/transactions/{id}/files/{path*}` | Streamed through the memory buffer (§6) |
| POST | `/internal/transactions/{id}/commit` | Relayed; in `buffered` mode it waits until earlier files have drained (§6.3) |

Everything else gets `404` with `{"error":"notfound"}`, as on a server. The edge's own status page is not on this listener (§10). The user API (`/transactions`, `/auth`, `/admin`) is not relayed in the minimum version.

## 4. Routing

### 4.1 Headers added by the forwarder

| Header | Set by | Meaning |
|--------|--------|---------|
| `X-Confide-Destination: siteB` | sending server, never changed | Name of the final server |
| `X-Confide-Hop-Token: <secret>` | each hop, replaced by every edge | Proves to the next edge that the caller is an allowed upstream (§5) |
| `X-Confide-Via: edge1, edge2` | each edge appends its name | Loop detection, hop limit, trace |
| `Authorization: Bearer <token>` | sending server, **passed through unchanged** | The existing peer token, checked by the destination as today (§5) |

The destination server checks `X-Confide-Destination`: if present and not its own `instance_name`, it answers `422` with `unknown_destination` (detail: "this is siteX, not siteB"); this catches wrong route tables early.

### 4.2 Route table

Each edge has a static table: destination name → ordered list of next hops. A next hop is either a server or another edge.

```toml
# confide-edge.toml (edge1)
[[route]]
destination = "siteB"
next = ["siteB-direct"]          # tried in order; the next one on connect failure

[[route]]
destination = "siteD"
next = ["edge2"]                 # multi-hop: go through edge2

[[route]]
destination = "*"                # optional default route
next = ["edge-core"]
```

Selection per request: take the first next hop that is not marked down; on a connect or TLS failure mark it down for `hop_down_s` and try the next one; if all are down, answer `503` (the forwarder treats `unavailable` as transient and retries with backoff).

Rules:
- Unknown destination with no `*` route → `422 unknown_destination` (non-transient in the forwarder, so it shows up as an error for the sender).
- `X-Confide-Via` already contains this edge's name, or has more than `max_hops` names (default 4) → `422 unknown_destination` with detail "routing loop via edge1, edge2". Not transient: a loop is a config error and must be seen, not retried forever.
- One push attempt uses one upstream connection, and the edge pairs it with one downstream connection for its whole life. All requests of one attempt therefore take the same path, keep their order, and the state in §6.3 lives on that pair of connections only.

### 4.3 Sending server side

A peer gains an optional `via`: the edges to try, in order. Without `via` it works exactly as today.

```toml
# server siteA
[[edge]]
name = "edge1"
host = "edge1.dmz.example.org"
port = 8443
hop_token = "<secret siteA sends to edge1>"

[[edge]]
name = "edge1b"                   # second edge for failover
host = "edge1b.dmz.example.org"
port = 8443
hop_token = "<...>"

[[peer]]
name = "siteB"
via = ["edge1", "edge1b"]         # host/port of siteB are then not used by siteA
token = "<secret we send to siteB>"
accept_token = "<secret siteB sends to us>"
```

The return path (siteB → siteA) is configured the same way on siteB. An edge relays in both directions; which directions are allowed is a policy question (§5).

## 5. Authentication and Trust

Two separate questions, two separate secrets:

| Question | Who answers it | How |
|----------|----------------|-----|
| *May this caller use this edge, and for this destination?* | each edge | `X-Confide-Hop-Token` matched against the edge's `[[upstream]]` list; each upstream has a list of allowed destinations. Option: mTLS client certificates instead of the hop token. |
| *Which server sent this transaction?* | the destination server | The unchanged `Authorization: Bearer` peer token, exactly as today: the destination maps it to a peer name, so `alice@siteA` stays provable end to end. |

```toml
# confide-edge.toml
[[upstream]]
name = "siteA"
hop_token = "<secret siteA sends to us>"
allow = ["siteB", "siteC", "siteD"]

[[upstream]]
name = "edge2"
hop_token = "<...>"
allow = ["siteA"]

[[next_hop]]
name = "siteB-direct"
host = "siteb.office.example.org"
port = 8080

[[next_hop]]
name = "edge2"
host = "edge2.remote.example.org"
port = 8443
hop_token = "<secret we send to edge2>"   # only for edges
```

Consequences to accept knowingly:
- The edge **does not need to know** peer tokens and cannot mint a valid one. A compromised edge cannot invent transactions from a site whose token it has never seen.
- The edge terminates TLS, so it **does see** payload and the passing Bearer token in RAM. A compromised edge can read data and replay a token. Removing that needs end-to-end protection (signed manifests, payload encryption): listed as later work (§12), not minimum.

## 6. Memory Buffer (the "Sponge")

### 6.1 What it can and cannot do

Sustained throughput is always the speed of the slowest leg; no buffer changes that. The buffer helps when:
- a leg is **bursty or jittery** (WAN, shared link): the buffer keeps the slow leg busy through gaps in the fast one;
- there is **high latency on one leg** and many small files: in `buffered` mode the sender does not wait one full round trip through both legs per file;
- the **upstream should be released quickly**: a transaction that fits in the buffer leaves the sending server at the speed of the fast leg, and that server's single forwarder worker can move on to the next transaction.

When the buffer is full, the edge stops reading from upstream, and TCP flow control slows the sender down to the slow leg's speed. Nothing is dropped and nothing spills to disk (details in §6.4).

### 6.2 Structure

```mermaid
flowchart LR
    U[upstream connection<br/>reader] -->|chunks| Q[per-connection queue<br/>≤ cap, §6.4]
    Q -->|chunks| D[downstream connection<br/>writer]
    P[(global chunk pool<br/>≤ max_bytes)] -.allocates.- Q
```

- Payload is cut into fixed-size chunks (`chunk_bytes`, default 1 MiB) taken from one **global pool** limited to `max_bytes`.
- Each relayed connection (one push attempt: its PUTs one after another) has one queue, capped at `per_conn_bytes` and by its measured drain speed (§6.4), so one big transfer cannot take the whole pool. In `buffered` mode, files already answered early but not yet drained count against the same cap.
- Each admitted stream is guaranteed `min_stream_chunks` (default 2), so a stream can always make progress and the pool cannot deadlock. `max_streams` is checked at admission: `max_streams × min_stream_chunks × chunk_bytes ≤ max_bytes` is enforced when the config is loaded.
- Over `max_streams`, a new request gets `429 throttled` (as an overloaded server would): the forwarder backs off and retries.
- Pool memory is locked (`mlock`) so it cannot go to swap (E-1). Startup fails if it cannot be locked, unless `allow_unlocked = true`.
- Chunks are zeroed when they go back to the pool.

```toml
[buffer]
max_bytes = "2GiB"
per_conn_bytes = "512MiB"
chunk_bytes = "1MiB"
min_stream_chunks = 2
max_streams = 64
ack = "end_to_end"               # or "buffered", see 6.3
drain_grace_s = 300              # buffered mode: keep draining after upstream left
```

### 6.3 Acknowledge modes

| Mode | PUT answered to upstream when | Commit | Use when |
|------|-------------------------------|--------|----------|
| `end_to_end` (default, minimum) | the destination answered the PUT; its answer is relayed | relayed | Simplest. The buffer only smooths jitter. |
| `buffered` | the edge has the **whole remaining body** in its queue (only when it fits in the connection's cap; otherwise it falls back to `end_to_end` for that file). Answer: `201` with `{"path","size","sha256"}`, the same as a server's (E-7), rebuilt by the edge from the request path and its `X-Upload-Length` / `X-Checksum-SHA256` headers. Only a log line on the edge says it was an early answer. | The edge holds the commit until every earlier file of this connection has drained with `201` from downstream, then relays it. If any drain failed, it answers the commit with `503`. | High-latency or slow far leg, many files, upstream should be released quickly. |

Why `buffered` is safe: an early `201` for a file means only "the edge has it in RAM". The transaction is still `committed` (not `delivered`) on the sender until the destination confirms the commit (E-2). If the edge dies or a drain fails, the commit fails, the forwarder retries, the retry's `POST` gets `409` from the destination, and the forwarder asks the destination for each file's offset and sends only the rest (E-4, the code path that already exists in `Forwarder::push`).

If the upstream disconnects in `buffered` mode, the edge keeps draining what it already acknowledged for up to `drain_grace_s`, so a retry finds those files already at the destination, then closes the downstream connection.

The destination still checks the SHA-256 of every file and re-hashes all of them on commit, so an early `201` from the edge never replaces the destination's integrity check.

### 6.4 When the buffer is full

A full buffer is not an error. It is the normal state whenever the downstream leg is slower than the upstream leg: the sponge is full, and from then on the upstream runs at the downstream's speed. The edge **never** drops data, writes to disk or rejects a running transfer because the buffer is full. It only **stops reading** from the upstream until there is room again, and lets TCP tell the sender to wait.

How it works, step by step:

```mermaid
sequenceDiagram
    participant A as siteA (sender)
    participant K as edge kernel<br/>socket buffer
    participant E as edge relay
    participant B as siteB (slow)

    Note over E: queue below high mark: reading
    A->>K: data
    K->>E: async_read_some into a free chunk
    E->>B: write chunk (slow)
    Note over E: queue reaches high mark (or pool empty):<br/>no new async_read_some is started
    A->>K: data keeps arriving...
    Note over K: kernel buffer fills, TCP window -> 0
    Note over A: sender's write waits (no error, no busy loop)
    B-->>E: chunk written, chunk back to pool
    Note over E: queue falls below low mark: read again
    K->>E: async_read_some
    Note over K: window opens, sender continues
```

1. **Reading is driven by free chunks.** The edge starts `async_read_some` on the upstream socket only when it has a free chunk to read into. With no free chunk, no read is started. Nothing blocks a thread: the connection simply waits in Asio, like an idle one.
2. **The kernel does the rest.** Unread data fills the edge's socket receive buffer (a few MiB, kernel RAM, not disk). TCP then advertises a zero window, and the sender's kernel stops sending. The forwarder's `write_some` waits. It is not an error, and the sender does not resend anything.
3. **Draining frees chunks.** Each chunk written to the downstream goes back to the pool (zeroed) and wakes a waiting reader.
4. **High and low marks.** A stream stops reading at `high_mark` (default 100% of its cap) and starts again at `low_mark` (default 75%). Without the gap, a full stream would flip between reading and waiting for every single chunk.
5. **Fair sharing when the global pool is empty.** Streams waiting for a chunk wait in a FIFO queue. A freed chunk goes to the stream that has waited longest, not back to the stream that freed it. Each stream always keeps its `min_stream_chunks`, so a stream that has to wait still moves forward at its own downstream's speed and is not starved by a big one.
6. **New transfers when the pool is full.** A new connection needs its `min_stream_chunks`. If they cannot be reserved (or `max_streams` is reached), it gets `429 throttled` and the forwarder retries with backoff. Running transfers are never affected.

What the sender sees: its upload gets slower, and nothing else happens. Throughput on both legs is the speed of the slower one, memory stays flat at the budget, and the whole flow resumes at full speed as soon as the downstream is fast again (the buffer then fills up again and absorbs the next gap).

#### How much can be buffered: the timeout limit

There is one hard limit. While the edge drains its buffer, the sender is waiting for an answer (to the PUT in `end_to_end` mode, to the commit in `buffered` mode). The forwarder gives up after `io_timeout` (default 5 min) with no answer, and then retries the whole step. So:

> bytes buffered for one connection ÷ downstream speed < sender's `io_timeout`

Example: 512 MiB buffered at 1 MB/s takes about 9 minutes to drain, so the sender times out and retries for no reason. Two measures:

- **The cap follows the measured speed.** The edge measures each downstream connection's drain rate (moving average) and caps that connection's queue at `min(per_conn_bytes, rate × max_drain_s)`, with `max_drain_s = 120` by default, well below the forwarder's 5 minutes. A fast downstream gets a big sponge, a slow one a small sponge. Until the first rate is measured, the cap starts at `initial_conn_bytes` (default 16 MiB).
- **Config check at startup:** a warning if `max_drain_s` is not clearly below the `io_timeout` of the senders (that value is in the senders' config, so the edge config states which `sender_io_timeout_s` it assumes).

Stuck downstream: if a downstream connection makes **no progress** for `stall_s` (default 60 s), the edge closes it and the upstream connection with `503 unavailable`, and frees the chunks. The forwarder retries and resumes (E-4). The rule is about progress, not total time, so a slow but moving transfer is never cut.

```toml
[buffer]
high_mark = 1.0                  # stop reading at this share of the connection's cap
low_mark = 0.75                  # read again below this share
max_drain_s = 120                # cap = min(per_conn_bytes, drain rate x this)
initial_conn_bytes = "16MiB"     # cap before the first rate is measured
sender_io_timeout_s = 300        # what the senders use; max_drain_s must stay well below
stall_s = 60                     # no downstream progress this long -> abort, sender retries
```

## 7. Request Flow (buffered mode, one edge)

```mermaid
sequenceDiagram
    participant A as siteA forwarder
    participant E as edge1
    participant B as siteB api

    A->>E: POST /internal/transactions (Dest: siteB, hop token, Bearer)
    E->>E: check hop token, policy, route
    E->>B: POST /internal/transactions (Bearer unchanged, Via: edge1)
    B-->>E: 200
    E-->>A: 200
    loop each file
        A->>E: PUT .../files/path (stream)
        E->>B: PUT .../files/path (stream from buffer)
        E-->>A: 200 buffered (whole body in RAM)
        Note over E,B: draining continues while A sends the next file
        B-->>E: 200 (file stored, checksum OK)
    end
    A->>E: POST .../commit
    E->>E: wait until all files drained OK
    E->>B: POST .../commit
    B-->>E: 200 (re-hashed, committed)
    E-->>A: 200
    A->>A: mark delivered
```

## 8. "Nothing on Disk" Checklist

| Risk | Measure |
|------|---------|
| Payload in temp files | No body is ever written to a file; the code has no file-writing path for payload. |
| Swap | Pool `mlock`ed; systemd `MemorySwapMax=0`; packaging docs recommend hosts without swap. |
| Core dumps | `prctl(PR_SET_DUMPABLE, 0)` at startup; systemd `LimitCORE=0`. |
| Logs | Technical log to stdout/stderr (journald) or syslog only. Only metadata: transaction id, origin, destination, sizes, timing, status. File paths are logged only if `log_paths = true` (paths can be sensitive). Never tokens. |
| Config holds secrets | Read-only file, `chmod 600`; the edge never writes it. |
| TLS session tickets / caches | In memory only (OpenSSL defaults, no file cache). |

Systemd unit with `ProtectSystem=strict`, `ReadOnlyPaths=/`, `PrivateTmp=yes` and no writable path makes E-1 something the OS enforces, not only a promise.

## 9. Failure Cases

| Event | What happens | Data at risk |
|-------|--------------|--------------|
| Edge crashes / restarts | Open connections drop; forwarder retries (maybe via a second edge) and resumes from the destination's offsets. | None: bytes in RAM were never confirmed by a commit. |
| Next hop down | Next entry in `next` is tried; if all down: `503`, forwarder backs off. | None |
| Destination slow (re-hashing on commit) | Commit is relayed with a long `io_timeout` (same as forwarder: 5 min). | None |
| Buffer full | Upstream reading pauses (TCP backpressure). | None |
| Too many streams | `429 throttled` at admission. | None |
| Upstream gone in `buffered` mode | Already acknowledged files keep draining for `drain_grace_s`. | None |
| Route loop / wrong route | `422 unknown_destination` with a detail naming the loop or the wrong server. Shown to the sender as a forward error. | None |

## 10. Observability

- `GET /status` on a **separate management listener** (`[management] bind = "127.0.0.1:9090"` by default, own token), so the relay listener stays identical to a server's `/internal` API (E-7): pool use, per-stream queue sizes, active streams, per-route and per-next-hop counters, next-hop up/down.
- One log line per relayed transaction attempt: id, origin (upstream name), destination, path through `Via`, bytes, duration, result. This is the edge's audit trail; the business log stays on the servers.

## 11. Implementation Plan

### 11.1 Code layout

```
src/app/edge/main.cpp            confide-edge executable: config, signals, mlock, dumpable off
src/lib/confide/edge/
    config      route table, upstreams, next hops, buffer settings (reuses config/ TOML loader)
    router      destination -> next hop selection, hop-down tracking, Via/loop checks
    policy      hop-token check, allowed destinations per upstream
    pool        locked chunk pool with global and per-stream budgets
    relay       paired upstream/downstream connection, streamed PUT, commit barrier
    listener    Beast/Asio accept loop, TLS, one listener per zone interface
```

Reused: `net` (TLS client context, URL handling), `logging` (TechLog with a stdout sink), `config` (TOML), `common` (errors). Not reused: `api::HttpServer`, because its handlers own the whole request; the edge needs Beast's `request_parser` with a `buffer_body` to stream a body from one socket to another in chunks.

The edge **must not link** `transaction`, `storage`, `retention`, `api`, `auth` or `ldapclient`. That keeps the binary small, keeps OpenLDAP out of its dependencies, and makes "nothing on disk" checkable: there is no storage code in the binary to call by mistake. A CMake check (or a test that inspects the link interface of the `confide-edge` target) guards this rule.

### 11.2 Executable and package

The edge is built from the same repository and version as the server, but is a separate binary in a separate package. Installing it does not pull in the server, and installing the server does not pull in the edge.

| | Server | Edge |
|---|--------|------|
| Executable | `/usr/bin/confide-server` | `/usr/bin/confide-edge` |
| CMake target / dir | `src/app/main` | `src/app/edge` |
| CPack component | `server` | `edge` |
| Package (.deb / .rpm) | `confide` | `confide-edge` |
| Config | `/etc/confide/server.toml` | `/etc/confide-edge/edge.toml` (from `config/edge.example.toml`) |
| System user | `confide` | `confide-edge` (separate, so a compromise of one does not give access to the other's secrets) |
| systemd unit | `confide-server.service` | `confide-edge.service` |
| Writable directories | `/var/lib/confide`, `/var/log/confide` | **none** |

Build switch: `-DBUILD_EDGE=ON` (default ON), so a server-only build can leave it out. CPack gets one more entry in `CPACK_COMPONENTS_ALL` with `CPACK_DEBIAN_EDGE_PACKAGE_NAME` / `CPACK_RPM_EDGE_PACKAGE_NAME = confide-edge`; the RPM build in `docker/builders` then produces it next to the others with no extra steps.

New packaging files, in their own folders next to the client's:

```
config/edge.example.toml
packaging/confide-edge.service
packaging/deb/edge/{conffiles,postinst,prerm,postrm}
packaging/rpm/edge/{pre,post,preun,postun}.sh
```

Package scripts do the same as the server's: create the `confide-edge` user and group, set `/etc/confide-edge` to `0750 root:confide-edge` and `edge.toml` to `0640`, keep `edge.toml` on upgrade if edited (conffile / `%config(noreplace)`), do not enable the service on install (the config must be edited first), and restart a running edge on upgrade.

`confide-edge.service` differs from the server's unit where the "nothing on disk" rule (§8) needs it:

```ini
[Service]
User=confide-edge
Group=confide-edge
ExecStart=/usr/bin/confide-edge /etc/confide-edge/edge.toml
# No StateDirectory / LogsDirectory: nothing writable at all.
ProtectSystem=strict
ReadOnlyPaths=/
PrivateTmp=yes
# Pool is mlock()ed: allow it, no core files, no swap.
LimitMEMLOCK=infinity
LimitCORE=0
MemorySwapMax=0        # takes effect with cgroup v2; EL8 default (v1) ignores it -> host without swap
StandardOutput=journal
```

Compatibility: an edge relays requests without understanding them beyond the headers in §4.1, so an edge and the servers behind it do not need the same version. The headers are versioned with `X-Confide-Relay: 1`; an edge answers `400 validation` to a version it does not know, and a server ignores the edge headers if it is older than the edge feature (it then sees an ordinary peer push).

### 11.3 Changes in the server

| Where | Change |
|-------|--------|
| `config` | `[[edge]]` blocks; `via = [...]` on `[[peer]]` |
| `forwarder` | If the peer has `via`: connect to the first reachable edge, add `X-Confide-Destination` and `X-Confide-Hop-Token`, keep the Bearer peer token. Optional later: one worker per peer, so a slow destination does not block the others. |
| `api` (`/internal` handlers) | Reject `X-Confide-Destination` ≠ own name with `422 unknown_destination` |
| `net::HttpClient` | None: edges answer like servers (E-7) |
| Tests | Integration test: siteA → edge → siteB; kill the edge mid-file and check resume through a second edge |

### 11.4 Phases

| Phase | Content | Done when |
|-------|---------|-----------|
| 1 — minimum | `confide-edge` executable and `confide-edge` package (.deb/.rpm, unit, config example); relay of `/internal` in `end_to_end` mode, static routes with failover list, hop tokens + destination policy, chunk pool with budgets, nothing on disk, status endpoint, server-side `via` | The package installs on a host without `confide` and starts with no writable path; a 10 GB transaction goes siteA → edge → siteB with flat edge memory; an edge killed mid-transfer causes a resumed, correct delivery |
| 2 | `buffered` ack mode with commit barrier and drain grace | Many-small-files benchmark over a high-latency link is clearly faster than phase 1 |
| 3 | Multi-hop (edge → edge), `Via` loop and hop-limit checks | siteA → edge1 → edge2 → siteD works and a misconfigured loop is reported |
| Later | mTLS between hops, signed manifests / payload encryption end to end, user API relay for `ftc` across zones, per-route bandwidth limits | — |

## 12. Alternatives Considered

| Option | Why not (for now) |
|--------|-------------------|
| nginx / HAProxy as reverse proxy | Fine for phase 1 alone, but: request buffering in nginx spills to disk temp files (breaks E-1) or is off (no sponge); no commit barrier; no policy on our destination header without custom scripting; a second product to configure and audit. Worth keeping as a fallback for a quick pilot. |
| L4 TCP relay with SNI routing (end-to-end TLS) | Edge cannot see payload (good), but: no session break at the zone boundary (E-5), no application-level ack, routing only by host name, no multi-hop by destination name. |
| Store-and-forward edge (a full server in the DMZ) | Possible today with two one-hop forwards, but it keeps data at rest in the DMZ, which is what the edge is meant to avoid. |

## 13. Open Questions

1. Do the zone rules require mTLS between hops from the start, or are hop tokens over TLS enough for phase 1?
2. Should the edge relay in both directions by default, or must each direction be allowed explicitly per upstream (proposed: explicit)?
3. Is there a target buffer size and link profile (bandwidth, RTT on each leg)? It decides whether `buffered` mode is worth doing in phase 2.
4. Should the edge also relay the user API for `ftc` clients in zones without their own server, or does every zone get a server?
5. Are unidirectional gateways (data diodes) in scope anywhere? HTTP needs a return channel, so they would need a separate design.
