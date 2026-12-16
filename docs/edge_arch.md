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
| E-1 | The edge process writes nothing to disk: no payload, no tokens, no temp files, no swap, no core dumps. Config and TLS keys are read at startup and nothing is written afterwards. Logs (metadata only, never payload or tokens) leave the process on stdout; whether the host keeps them on disk, in RAM, or sends them on is host policy (§10.2). | Zone boundary hosts should keep no data at rest, but must stay auditable. See §8. |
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

Everything else gets `404` with `{"error":"notfound"}`, as on a server. The edge's own status page is not on this listener (§10). The user API (`/transactions`, `/auth`, `/admin`) is not relayed: the edge is for server-to-server traffic first.

**Last phase, not planned in detail yet: user API relay for `ftc`.** It is for users in a zone that has no confide server of its own. A sketch of what it would need, so that nothing in the earlier phases blocks it:
- a separate user listener on the edge (no client certificate, like a server's user port, §5.2), relaying to **one configured home server** per listener. No routing by destination: users always talk to their home server, which then forwards as usual;
- the user's `Authorization` header (Basic login or Bearer user token) passed through unchanged; the home server checks it, the edge stores no user data;
- streaming in both directions through the same chunk pool: uploads as today, and downloads (`GET .../files/{path}`) the other way round;
- the same E-7 rule: `ftc` cannot tell the edge from the home server, so `ftc` needs no change, only another `server` URL and the edge's user CA.

## 4. Routing

### 4.1 Headers added by the forwarder

| Header | Set by | Meaning |
|--------|--------|---------|
| `X-Confide-Destination: siteB` | sending server, never changed | Name of the final server |
| `X-Confide-Via: edge1, edge2` | each edge appends its name | Loop detection, hop limit, trace |
| `Authorization: Bearer <token>` | sending server, **passed through unchanged** | The existing peer token, checked by the destination as today (§5) |

Who the caller of each hop is comes from its TLS client certificate (mTLS, §5), not from a header.

The destination server checks `X-Confide-Destination`: if present and not its own `instance_name`, it answers `422` with `unknown_destination` (detail: "this is siteX, not siteB"); this catches wrong route tables early.

### 4.2 Route table

Each edge has a static table: destination name → ordered list of next hops. A next hop is either a server or another edge.

```toml
# confide-edge.toml (edge1)
[[route]]
destination = "siteB"
next = ["siteB"]                 # [[neighbor]] names (§5), tried in order; the next one on connect failure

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
- The edge pairs each upstream connection with one downstream connection for its whole life, so requests on it keep their order. A push attempt may use several connections at once (parallel file uploads, §6.5); each is relayed on its own, and the edge needs no state across them in `end_to_end` mode. Every connection of one attempt must reach the same destination, which the sender guarantees by naming it in every request.

### 4.3 Sending server side

A peer gains an optional `via`: the edges to try, in order. Without `via` it works exactly as today.

```toml
# server siteA
[[edge]]
name = "edge1"
host = "edge1.dmz.example.org"
port = 8443
ca = "/etc/confide/trust/org1-ca.pem"     # who may sign edge1's certificate (§5)
cert_name = "edge1.dmz.example.org"       # the name that must be in it

[[edge]]
name = "edge1b"                            # second edge for failover
host = "edge1b.dmz.example.org"
port = 8443
ca = "/etc/confide/trust/org1-ca.pem"
cert_name = "edge1b.dmz.example.org"

[[peer]]
name = "siteB"
via = ["edge1", "edge1b"]                  # host/port/ca of siteB are then not needed by siteA
token = "<secret we send to siteB>"
accept_token = "<secret siteB sends to us>"
```

The return path (siteB → siteA) is configured the same way on siteB. Which directions an edge relays is decided per neighbour (`send_to`, §5.4). A full example with all three machines is in Appendix A.

## 5. Authentication and Trust

### 5.1 Two questions, two mechanisms

| Question | Who answers it | How |
|----------|----------------|-----|
| *Is the machine at the other end of this hop really edge1 / siteA, and where may it send?* | both ends of every hop | **mTLS**: both sides present a certificate in the TLS handshake. Each side checks it against the CA configured **for that neighbour** and against the neighbour's expected name (§5.3). |
| *Which server sent this transaction?* | the destination server | The unchanged `Authorization: Bearer` peer token, exactly as today: the destination maps it to a peer name, so `alice@siteA` stays provable end to end. The edges pass it through and cannot mint one. |

mTLS replaces the hop token of the first draft: a caller without an accepted certificate is dropped in the handshake, before the edge reads one byte of HTTP, and the private key never leaves its machine. Shared hop secrets are not used at all.

### 5.2 Users and servers use separate ports and separate certificates

A server gets a second listener used only by peers and edges. Users never connect to it, and peers never use the user port.

```mermaid
flowchart LR
    U[users, ftc<br/>maybe outside the org] -- "HTTPS :8080<br/>[rest] + [tls]<br/>no client cert" --> S
    E[edge or direct peer] -- "mTLS :8443<br/>[peer_listener]<br/>client cert required" --> S
    subgraph S[confide-server]
        R[user API<br/>/transactions /auth /admin]
        I[peer API<br/>/internal]
    end
```

| | User listener (`[rest]` + `[tls]`, exists) | Peer listener (`[peer_listener]`, new) |
|---|---|---|
| Serves | `/transactions`, `/auth`, `/admin` | `/internal` only |
| Server certificate | `[tls] cert/key`: from whatever CA the users trust (org CA, public CA for outside users, ...) | `[peer_listener] cert/key`: from the CA the neighbours trust. **Defaults to the `[tls]` files** when the same certificate is fine for both |
| Client certificate | not asked for | **required**, checked per neighbour (§5.3) |
| Firewall | open to users | open only to the edges / peers |

Why separate: the TLS handshake happens before the request path is known, so a single port cannot ask peers for a certificate without also asking users. Separate ports also let users and servers use certificates from different CAs, and let the firewall expose the peer API to the edges only.

Backward compatibility: without `[peer_listener]`, `/internal` stays on the user port with Bearer tokens only, as today. Direct peers without edges keep working unchanged.

The server's outgoing connections (forwarder → edge or peer) present the `[peer_listener]` certificate as client certificate. It therefore needs both `serverAuth` and `clientAuth` in its Extended Key Usage. Check with:

```bash
openssl x509 -in peer.pem -noout -ext extendedKeyUsage
#   TLS Web Server Authentication, TLS Web Client Authentication   <- good
```

### 5.3 Trust per neighbour, so several organisations can take part

Servers can belong to different organisations, each with its own CA. Trust is therefore never global: **every neighbour entry carries its own `ca` and `cert_name`**:

```toml
[[neighbor]]                       # on an edge; [[edge]] / [[peer]] on a server look the same
name = "siteB"
ca = "/etc/confide-edge/trust/org2-ca.pem"   # org2 signs siteB's certificate
cert_name = "siteb.org2.example"             # DNS name (SAN) that must be in it
```

A connection is accepted only if **all** of these hold:

1. The certificate chain is valid, not expired, and (if a CRL is configured) not revoked.
2. The certificate's SAN contains the `cert_name` of a configured neighbour.
3. The chain ends at **that neighbour's** `ca`, not just at any CA the listener knows.

Rule 3 matters once several organisations are involved. The listener has to accept certificates from org1 and org2, but org2's CA must not be able to issue a certificate named `sitea.org1.example` and pass as siteA. Implementation: the listener's trust store holds every neighbour's CA so that the handshake can complete. Right after it, the presented chain is verified again against only the CA of the neighbour that `cert_name` selected.

A `ca` file can be:
- an organisation root, plus the allowlist of names above (the common case);
- a sub-CA used only for confide machines (stricter: other org certificates fail in the handshake already);
- the neighbour's own self-signed certificate (tests, or pinning one machine).

Several neighbours from the same organisation simply point to the same `ca` file.

Each hop only needs to trust its direct neighbours. siteA trusts edge1's CA and nothing from siteB's organisation; edge1 trusts both. The end-to-end link between siteA and siteB is the Bearer peer token.

### 5.4 Edge policy

On an edge, one `[[neighbor]]` block describes a machine on either side: how to reach it (for routes towards it), how to recognise it (for connections from it), and where it may send through this edge:

```toml
[[neighbor]]
name = "siteA"
host = "sitea.org1.example"        # used when a route points to siteA
port = 8443
ca = "/etc/confide-edge/trust/org1-ca.pem"
cert_name = "sitea.org1.example"
send_to = ["siteB", "siteC"]       # destinations siteA may reach via this edge; [] = none

[[neighbor]]
name = "edge2"
host = "edge2.remote.example"
port = 8443
ca = "/etc/confide-edge/trust/org3-ca.pem"
cert_name = "edge2.remote.example"
send_to = ["siteA"]
```

#### `send_to` rules

- `send_to` lists the destination server names (`X-Confide-Destination`) that pushes **started by or arriving from** this neighbour may name. It says nothing about traffic *to* the neighbour, which only needs a route.
- Missing or `[]`: the neighbour may not push anything through this edge. It can still receive, if a route points to it.
- `["*"]`: any destination this edge has a route for. With a default route (`destination = "*"`), that means any destination at all. `"*"` must be the only entry; mixing it with names is a config error. The edge logs a notice at startup for every neighbour with `"*"`, because adding a route then quietly widens what that neighbour may reach.
- A destination outside `send_to` → `403 forbidden`, on the first request (`POST /internal/transactions`), so no payload crosses. The forwarder does not retry it; the sender sees a forward error.
- At startup, a name in `send_to` without a route gives a warning.
- Answers always flow back. The destination's replies to a push (`201`, the commit answer, resume offsets) travel on the sender's own connection. A one-way policy only stops the other side from *starting* pushes.

So each direction is allowed explicitly (§13, question 2).

#### Examples

Both directions (the lab in Appendix A):

```toml
[[neighbor]]
name = "siteA"
send_to = ["siteB"]

[[neighbor]]
name = "siteB"
send_to = ["siteA"]
```

One way only: data may leave the OT zone, nothing may be pushed into it:

```toml
[[neighbor]]
name = "siteA-plant"          # OT zone
send_to = ["siteB-office"]

[[neighbor]]
name = "siteB-office"         # office zone
send_to = []                  # or leave the line out
```

One edge between several sites with different rights:

```toml
[[neighbor]]
name = "plant-ctrl"
send_to = ["office", "archive"]

[[neighbor]]
name = "plant-safety"
send_to = ["archive"]

[[neighbor]]
name = "office"
send_to = ["plant-ctrl"]      # never to plant-safety

[[neighbor]]
name = "archive"
send_to = []                  # receives only
```

Trusted core network, anything goes:

```toml
[[neighbor]]
name = "core-hub"
send_to = ["*"]               # every destination this edge can route to
```

#### Multi-hop: who checks what

An edge sees only its direct neighbours' certificates. For a push arriving from `edge2`, edge1 cannot tell whether siteD or siteE behind edge2 started it, so `send_to` on an edge neighbour applies to everything that edge relays. Finer rules are not added at edge1 (for example from an origin header), because edge1 could not verify such a header, and the destination already decides reliably. Each layer checks what it can verify:

| Who | Checks | Based on |
|-----|--------|----------|
| edge2 | siteD may send to siteA, siteE may not | siteD's and siteE's certificates (`send_to` on edge2) |
| edge1 | what comes from edge2 may only go to siteA | edge2's certificate (`send_to` on edge1) |
| siteA | only configured peers may deliver to it | Bearer peer token (`[[peer]]` on siteA). An unknown sender gets `401` on its first request, before any file is sent |

### 5.5 Optional: tie a peer token to its path

On the destination, `via` on a `[[peer]]` can also be enforced: siteB accepts siteA's Bearer token only on connections authenticated as siteA itself or as one of the edges in siteA's `via`. A stolen siteA token is then useless from any other machine.

### 5.6 What remains open

- The edge terminates TLS, so it **does see** payload and the passing Bearer token in RAM. A compromised edge can read data and replay a token. Removing that needs end-to-end protection (signed manifests, payload encryption): later work (§11.4), not minimum.
- Certificates expire. Expiry dates are shown on the status page (§10), and a warning is logged 30 days before.

## 6. Memory Buffer (the "Sponge")

### 6.1 What it can and cannot do

Sustained throughput is always the speed of the slowest leg; no buffer changes that. The buffer helps when:
- a leg is **bursty or jittery** (WAN, shared link): the buffer keeps the slow leg busy through gaps in the fast one;
- the **upstream should be released quickly**: in `buffered` mode, a transaction that fits in the buffer leaves the sending server at the speed of the fast leg, even though its delivery takes as long as before.

It does **not** remove the per-file round trip on a high-latency leg: the sender still waits for the edge after each file, and the edge still uploads files one at a time to the next hop. Many small files over a long round trip need parallel uploads instead (§6.5).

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
| `buffered` (later, only if measurements justify it, §6.5) | the edge has the **whole remaining body** in its queue (only when it fits in the connection's cap; otherwise it falls back to `end_to_end` for that file). Answer: `201` with `{"path","size","sha256"}`, the same as a server's (E-7), rebuilt by the edge from the request path and its `X-Upload-Length` / `X-Checksum-SHA256` headers. Only a log line on the edge says it was an early answer. | The edge holds the commit until every earlier file of this connection has drained with `201` from downstream, then relays it. If any drain failed, it answers the commit with `503`. | High-latency or slow far leg, many files, upstream should be released quickly. |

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

### 6.5 Typical deployment: remote sites over VPN

The expected main case is a remote site behind a VPN, and the edge plus the main servers inside the main site:

```
siteA (remote) <── VPN: RTT 65..250 ms, bandwidth varies ──> edge (main site) <── LAN: < 1 ms, fast ──> siteB (main site)
```

The VPN is usually the slower leg, but not always (a busy main-site network, a good VPN). The table assumes 2 ms of work at the destination per file.

| Transfer | Direction | `end_to_end`, one connection | `buffered`, one connection | `end_to_end`, 8 parallel uploads |
|----------|-----------|-----------------------------|----------------------------|----------------------------------|
| 1000 files × 10 KB, VPN 65 ms | either | ≈ 67 s | ≈ 67 s | ≈ 9 s |
| 1000 files × 10 KB, VPN 100 ms | either | ≈ 102 s | ≈ 102 s | ≈ 13 s |
| 1000 files × 10 KB, VPN 250 ms | either | ≈ 252 s | ≈ 252 s | ≈ 32 s |
| 200 MB, VPN 10 MB/s | siteB → siteA | sender busy 20 s, delivered in 20 s | sender free after ~2 s, delivered in 20 s | delivered in 20 s (bandwidth-bound) |
| 10 GB, VPN 10 MB/s | either | ≈ 17 min | ≈ 17 min | ≈ 17 min, unless one TCP stream cannot fill the VPN (below) |

Why `buffered` mode gains nothing here:
- **siteA → siteB:** the slow leg comes first. The sender waits for the edge's answer across the VPN after each file, early answer or not, and the edge drains each file at once onto the fast LAN. The buffer stays almost empty.
- **siteB → siteA:** the slow leg comes last. The edge uploads files to siteA one at a time across the VPN, so delivery takes as long as before. siteB is freed sooner, but one forwarder worker per peer gives the same benefit without the edge's commit barrier.

What helps instead, in order:

1. **Parallel file uploads in the forwarder** (`parallel_files`, default 4, up to 8 per push). Files of a transaction are independent PUTs that already resume on their own (FR-15). The forwarder sends N of them at once on N connections and sends the commit when all are done. This divides the per-file round trip on **every** leg by N, in both directions, and needs nothing new on the edge in `end_to_end` mode.
2. **One forwarder worker per peer**, so a slow VPN site does not hold up pushes to the others.
3. **TCP tuning on the VPN-facing hosts** (edge and remote servers), documented in the packaging notes. One TCP stream carries at most window ÷ RTT. With the common Linux maximum receive window of 6 MiB, that is about 97 MB/s at 65 ms, 63 MB/s at 100 ms and 25 MB/s at 250 ms; packet loss on a VPN lowers it far more. Two changes:
   - raise `net.core.rmem_max` / `wmem_max` and `net.ipv4.tcp_rmem` / `tcp_wmem` to at least bandwidth × RTT;
   - use BBR congestion control (`net.ipv4.tcp_congestion_control = bbr`), which keeps much more throughput on long, slightly lossy links than the default CUBIC.
4. **The edge itself helps a little.** Each leg is its own TCP connection, so loss on the VPN is recovered over the VPN's RTT only, not over the whole path.

Uploading parts of **one large file** over several connections would need a change in how the server assembles a file (today it appends to `partial/` in order). It is only worth doing if measurements show that one tuned TCP stream cannot fill a VPN.

The memory buffer (§6.2–6.4) is still needed in this setup. It is what lets a fast leg wait for a slow one without losing data, and it absorbs the VPN's ups and downs. Its size per connection follows the VPN's speed: about 1.2 GB at 10 MB/s with `max_drain_s = 120`.

How to check a VPN before choosing settings:

```bash
iperf3 -c <edge> -t 30          # one TCP stream
iperf3 -c <edge> -t 30 -P 8     # eight streams
ping -c 50 <edge>               # RTT and loss
```

If eight streams are much faster than one, the VPN is limited by TCP per stream, not by bandwidth: parallel uploads and the tuning above will help.

## 7. Request Flow (buffered mode, one edge)

```mermaid
sequenceDiagram
    participant A as siteA forwarder
    participant E as edge1
    participant B as siteB api

    A->>E: POST /internal/transactions (mTLS as siteA, Dest: siteB, Bearer)
    E->>E: check client certificate, send_to policy, route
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
| Logs | Written to stdout only, never to a file by the edge; metadata only, never payload or tokens (§10.2). |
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

### 10.1 Status page

`GET /status` on a **separate management listener** (`[management] bind = "127.0.0.1:9090"` by default, own token), so the relay listener stays identical to a server's `/internal` API (E-7): pool use, per-connection queue sizes, active connections, per-route and per-neighbour counters, neighbour up/down, certificate expiry dates.

### 10.2 Logs

A box on a zone boundary must be auditable, so the edge logs, but only metadata, and only to stdout. Three kinds of entries:

| Log | Content | Who needs it |
|-----|---------|--------------|
| **Technical** (text, levels debug/info/warn/error) | Startup and config, neighbours going down and up, timeouts, buffer pressure, certificate expiry warnings | Operators |
| **Relay audit** (JSON, one line per event) | One line when a relayed connection ends: transaction id, neighbour it came from, destination, next hop, `Via`, files, bytes, duration, result | Operators, auditors |
| **Security** (JSON, same stream, `"event":"denied"`) | Refused handshakes (unknown or expired certificate, name not configured, wrong CA), `send_to` refusals, routing loops, malformed requests: who (certificate name or IP), what, why | Security team / SIEM |

Example lines:

```json
{"ts":"2026-12-15T10:21:07Z","event":"relayed","tx":"tx-7f3a","from":"siteA","dest":"siteB","next":"siteB","via":["edge1"],"files":12,"bytes":48211933,"ms":5310,"result":"ok"}
{"ts":"2026-12-15T10:22:41Z","event":"denied","from_ip":"10.0.1.77","cert":"laptop42.org1.test","reason":"certificate name not a configured neighbour"}
{"ts":"2026-12-15T10:23:02Z","event":"denied","from":"siteB","dest":"siteA-plant","reason":"not in send_to"}
```

Rules:
- Never payload, tokens or `Authorization` headers. File paths only with `log_paths = true`, because paths can be sensitive.
- Refusals are rate-limited per source (first one logged, then one summary line per minute with a count), so a scanner on the network cannot flood the log.
- `[log] level = "info"`, `format = "json" | "text"` for the technical log.

Where the logs end up is host configuration, not edge code:

| Host setting | Effect |
|--------------|--------|
| journald `Storage=persistent` (distribution default) | Logs on the edge's disk, metadata only. Normal choice. |
| journald `Storage=volatile` | Logs in RAM only, lost on reboot. Strictest "nothing on disk"; use together with forwarding. |
| Forwarding (rsyslog `omfwd` over TLS, or `systemd-journal-upload`) | Logs sent to the organisation's central log server / SIEM. Recommended for every edge, as for any DMZ host. |

The packaging notes show both settings and a forwarding example.

### 10.3 Audit trail on the servers

The servers already record every transfer in their business logs (`forwarded` on the sender, `received` on the destination). They also record the path: the destination stores the `X-Confide-Via` it received, and the sender stores the edge it used, as a `via` field in those events. So the full path of a transaction (`siteA → edge1 → siteB`) can be seen in the servers' business logs, even if no edge log was kept.

Not planned: edges sending their logs to a confide server. It would add an endpoint, buffering while the server is down, and coupling between products. Standard log forwarding to a SIEM does it better.

## 11. Implementation Plan

### 11.1 Code layout

```
src/app/edge/main.cpp            confide-edge executable: config, signals, mlock, dumpable off
src/lib/confide/edge/
    config      route table, upstreams, next hops, buffer settings (reuses config/ TOML loader)
    router      destination -> next hop selection, hop-down tracking, Via/loop checks
    policy      client certificate -> neighbour (name + its CA), send_to check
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
| Package (.deb / .rpm) | `confide-server` | `confide-edge` |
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
| `config` | `[peer_listener]` (bind, port, cert/key defaulting to `[tls]`); `[[edge]]` blocks; `via`, `ca`, `cert_name` on `[[peer]]` |
| `api` / `HttpServer` | Second listener for `/internal` only, client certificate required and mapped to a neighbour (§5.3); `/internal` removed from the user port when `[peer_listener]` is set |
| `forwarder` | If the peer has `via`: connect to the first reachable edge, present the peer certificate (mTLS), add `X-Confide-Destination`, keep the Bearer peer token. Phase 2: one worker per peer, so a slow destination does not block the others, and `parallel_files` uploads per push (§6.5). |
| `api` (`/internal` handlers) | Reject `X-Confide-Destination` ≠ own name with `422 unknown_destination` |
| `logging` | `via` field in the `forwarded` and `received` business events (§10.3) |
| `net::HttpClient` | Present a client certificate; verify the server against a per-neighbour CA and `cert_name`. API answers need no change (E-7) |
| Tests | Integration test: siteA → edge → siteB; kill the edge mid-file and check resume through a second edge |

### 11.4 Phases

| Phase | Content | Done when |
|-------|---------|-----------|
| 1 — minimum | `confide-edge` executable and `confide-edge` package (.deb/.rpm, unit, config example); relay of `/internal` in `end_to_end` mode, static routes with failover list, mTLS with per-neighbour CA + `send_to` policy, server `[peer_listener]`, chunk pool with budgets, nothing on disk, status endpoint, server-side `via` | The package installs on a host without `confide` and starts with no writable path; a 10 GB transaction goes siteA → edge → siteB with flat edge memory; an edge killed mid-transfer causes a resumed, correct delivery |
| 2 | Forwarder: `parallel_files` uploads and one worker per peer; TCP tuning guide for VPN-facing hosts (§6.5) | 1000 small files over a 100 ms link take under 20 s; a slow peer does not delay pushes to other peers |
| 3 | Multi-hop (edge → edge), `Via` loop and hop-limit checks | siteA → edge1 → edge2 → siteD works and a misconfigured loop is reported |
| Later | `buffered` ack mode with commit barrier and drain grace, only if measurements show a gain that parallel uploads do not give; parallel parts of one large file; CRL / OCSP checks, signed manifests / payload encryption end to end, per-route bandwidth limits | — |
| Last | User API relay for `ftc` clients in zones without a server (§3) | `ftc send` / `inbox` / `get` work through an edge with an unchanged `ftc` |

## 12. Alternatives Considered

| Option | Why not (for now) |
|--------|-------------------|
| nginx / HAProxy as reverse proxy | Fine for phase 1 alone, but: request buffering in nginx spills to disk temp files (breaks E-1) or is off (no sponge); no commit barrier; no policy on our destination header without custom scripting; a second product to configure and audit. Worth keeping as a fallback for a quick pilot. |
| L4 TCP relay with SNI routing (end-to-end TLS) | Edge cannot see payload (good), but: no session break at the zone boundary (E-5), no application-level ack, routing only by host name, no multi-hop by destination name. |
| Shared hop tokens instead of mTLS | Simpler without a PKI, but the edge parses HTTP from anyone who can reach its port, and a copied token works from any machine. Dropped: a small test CA (Appendix A) is enough for labs. |
| Store-and-forward edge (a full server in the DMZ) | Possible today with two one-hop forwards, but it keeps data at rest in the DMZ, which is what the edge is meant to avoid. |

## 13. Open Questions

1. ~~mTLS or hop tokens?~~ Decided: mTLS from phase 1, a CA per neighbour, separate peer port (§5). Still to ask: does the org publish a CRL, and can it issue a confide-only sub-CA?
2. ~~Both directions by default?~~ Decided: no. Each direction is allowed explicitly per neighbour with `send_to`, with `["*"]` as an explicit "anything routable" (§5.4).
3. ~~Link profile?~~ Known: remote sites over VPN (RTT 65–250 ms) to an edge in the main site, fast LAN behind it (§6.5). `buffered` mode moved to "later"; phase 2 is parallel uploads and one worker per peer. Still to measure per VPN: bandwidth with one and with eight streams, and loss (`iperf3`, `ping`), to set `parallel_files`, TCP buffers and `max_bytes`.
4. ~~Relay the user API for `ftc`?~~ Decided: yes, but in the last phase. Server-to-server comes first (§3, §11.4).
5. Data diodes (one-way gateways): **deferred.** None in the current deployments. HTTP needs a return channel, so a diode would need its own design (a one-way sender and receiver around the diode, no answers, integrity checked only at the end). Decide when a real case comes up, and only if it does not complicate the edge.
6. Edge on the internet border: **deferred, idea only.** External people send into the organisation through an edge on the border instead of a server in the DMZ, so nothing is stored there. This builds on the `ftc` user relay of the last phase (§3), plus internet hardening: one-way policy (inbound only), rate limits, login lockout at the home server, strict request size limits. Not needed now; decide later.

## Appendix A. Test Setup: siteA → edge1 → siteB

Planned config, nothing implemented yet. Three machines, two organisations, separate certificates for users and for servers:

```mermaid
flowchart LR
    UA[users of siteA] -- ":8080 users-ca" --> A
    subgraph O1[Org1]
        A[siteA<br/>sitea.org1.test]
        E[edge1<br/>edge1.org1.test]
    end
    subgraph O2[Org2]
        B[siteB<br/>siteb.org2.test]
    end
    A -- "mTLS :8443<br/>org1 ↔ org1" --> E
    E -- "mTLS :8443<br/>org1 ↔ org2" --> B
    UB[users of siteB] -- ":8080 users-ca" --> B
```

### A.1 Certificates

Self-signed certificates are fine for tests. Better than one self-signed certificate per machine is a small **self-signed test CA** per organisation: it works exactly like production (a CA plus a name allowlist), and a renewed certificate needs no config change on the neighbours. Run once, on a machine of your own (not one of the three):

```bash
#!/usr/bin/env bash
# Test PKI for siteA -> edge1 -> siteB. Not for production.
set -euo pipefail
mkdir -p test-pki && cd test-pki

# ca <file> <common name>: self-signed CA, 10 years
ca() {
  openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
    -keyout "$1.key" -out "$1.pem" -days 3650 -subj "/CN=$2" \
    -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,keyCertSign,cRLSign"
}

# cert <file> <ca file> <dns name> <eku>: key + certificate signed by the CA, ~2 years
cert() {
  openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
      -keyout "$1.key" -subj "/CN=$3" |
    openssl x509 -req -CA "$2.pem" -CAkey "$2.key" -CAcreateserial \
      -out "$1.pem" -days 825 -extfile <(printf '%s\n' \
        "subjectAltName=DNS:$3" \
        "basicConstraints=critical,CA:FALSE" \
        "keyUsage=critical,digitalSignature" \
        "extendedKeyUsage=$4")
}

ca users-ca "Test Users CA"     # user HTTPS on both servers
ca org1-ca  "Test Org1 CA"      # siteA and edge1
ca org2-ca  "Test Org2 CA"      # siteB, another organisation

cert sitea-users users-ca sitea.org1.test serverAuth
cert siteb-users users-ca siteb.org2.test serverAuth
cert sitea-peer  org1-ca  sitea.org1.test serverAuth,clientAuth
cert edge1       org1-ca  edge1.org1.test serverAuth,clientAuth
cert siteb-peer  org2-ca  siteb.org2.test serverAuth,clientAuth

chmod 600 ./*.key
```

Checked with OpenSSL 3.5: `openssl verify -purpose sslclient -CAfile org1-ca.pem edge1.pem` → OK; siteB's certificate against `org1-ca.pem` → fails, as it should; a `*-users` certificate as client certificate → fails (no `clientAuth`), as it should.

### A.2 What goes on which machine

| Machine | Own key + certificate | Trusts (CA files) | Never copy there |
|---------|-----------------------|-------------------|------------------|
| siteA | `sitea-users.{pem,key}` (users), `sitea-peer.{pem,key}` (peers) | `org1-ca.pem` (for edge1) | any `*-ca.key` |
| edge1 | `edge1.{pem,key}` | `org1-ca.pem` (for siteA), `org2-ca.pem` (for siteB) | any `*-ca.key` |
| siteB | `siteb-users.{pem,key}`, `siteb-peer.{pem,key}` | `org1-ca.pem` (for edge1) | any `*-ca.key` |
| user PCs | – | `users-ca.pem` (`ca` in `ftc.toml`) | any `*.key` |

The `*-ca.key` files stay on the machine that made them: whoever has them can make certificates for any name. siteA never needs anything from Org2, because it only talks to edge1.

One shared secret is still needed for the end-to-end peer tokens, one per direction:

```bash
openssl rand -hex 32   # T_AB: siteA -> siteB
openssl rand -hex 32   # T_BA: siteB -> siteA
```

Name resolution in a lab without DNS (`/etc/hosts` on all three machines, and on user PCs for the servers):

```
10.0.1.10  sitea.org1.test
10.0.2.10  edge1.org1.test
10.0.3.10  siteb.org2.test
```

### A.3 siteA: `/etc/confide/server.toml`

```toml
instance_name = "siteA"

[rest]                                  # users
bind = "0.0.0.0"
port = 8080

[tls]                                   # certificate users see
enabled = true
cert = "/etc/confide/tls/sitea-users.pem"
key  = "/etc/confide/tls/sitea-users.key"

[peer_listener]                         # new: peers and edges only, client cert required
bind = "0.0.0.0"
port = 8443
cert = "/etc/confide/tls/sitea-peer.pem"   # leave cert/key out to use the [tls] files
key  = "/etc/confide/tls/sitea-peer.key"

[[edge]]
name = "edge1"
host = "edge1.org1.test"
port = 8443
ca = "/etc/confide/trust/org1-ca.pem"
cert_name = "edge1.org1.test"

[[peer]]
name = "siteB"
via = ["edge1"]
token = "<T_AB>"
accept_token = "<T_BA>"
```

### A.4 edge1: `/etc/confide-edge/edge.toml`

```toml
name = "edge1"

[listener]
bind = "0.0.0.0"
port = 8443

[tls]                                   # presented to both sides, as server and as client
cert = "/etc/confide-edge/tls/edge1.pem"
key  = "/etc/confide-edge/tls/edge1.key"

[management]
bind = "127.0.0.1:9090"

[buffer]
max_bytes = "256MiB"                    # small for a lab

[[neighbor]]
name = "siteA"
host = "sitea.org1.test"
port = 8443
ca = "/etc/confide-edge/trust/org1-ca.pem"
cert_name = "sitea.org1.test"
send_to = ["siteB"]

[[neighbor]]
name = "siteB"
host = "siteb.org2.test"
port = 8443
ca = "/etc/confide-edge/trust/org2-ca.pem"
cert_name = "siteb.org2.test"
send_to = ["siteA"]

[[route]]
destination = "siteB"
next = ["siteB"]

[[route]]
destination = "siteA"
next = ["siteA"]
```

### A.5 siteB: `/etc/confide/server.toml`

```toml
instance_name = "siteB"

[rest]
bind = "0.0.0.0"
port = 8080

[tls]
enabled = true
cert = "/etc/confide/tls/siteb-users.pem"
key  = "/etc/confide/tls/siteb-users.key"

[peer_listener]
bind = "0.0.0.0"
port = 8443
cert = "/etc/confide/tls/siteb-peer.pem"
key  = "/etc/confide/tls/siteb-peer.key"

[[edge]]
name = "edge1"
host = "edge1.org1.test"
port = 8443
ca = "/etc/confide/trust/org1-ca.pem"   # edge1 belongs to Org1
cert_name = "edge1.org1.test"

[[peer]]
name = "siteA"
via = ["edge1"]
token = "<T_BA>"
accept_token = "<T_AB>"
```

### A.6 Firewall

| To | Port | Open for |
|----|------|----------|
| siteA, siteB | 8080 | their users |
| siteA, siteB | 8443 | edge1 only |
| edge1 | 8443 | siteA, siteB only |
| edge1 | 9090 | nobody (localhost only) |

### A.7 Variants

- **One certificate for users and peers:** leave `cert`/`key` out of `[peer_listener]`; it uses the `[tls]` files. The certificate then needs `clientAuth` as well, and users must trust the same CA as the neighbours.
- **Org sub-CA for confide machines:** point `ca` at the sub-CA's certificate instead of the org root. Nothing else changes.
- **Self-signed certificate per machine, no CA:** make each certificate with `openssl req -x509 ... -addext "subjectAltName=DNS:<name>" -addext "extendedKeyUsage=serverAuth,clientAuth"`, and set a neighbour's `ca` to **that neighbour's certificate file**. It works, but every renewal means copying the new file to all neighbours.

### A.8 Checking the handshake (once implemented)

```bash
# From siteA: edge1 must accept siteA's certificate ...
openssl s_client -connect edge1.org1.test:8443 -verify_return_error \
  -CAfile org1-ca.pem -verify_hostname edge1.org1.test \
  -cert sitea-peer.pem -key sitea-peer.key </dev/null
# ... and refuse a connection without one (handshake alert, no HTTP answer)
openssl s_client -connect edge1.org1.test:8443 -CAfile org1-ca.pem </dev/null
```
