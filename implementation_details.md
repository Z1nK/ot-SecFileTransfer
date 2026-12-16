# Current Architecture (as implemented)

This document describes how the code works **today**: which function calls
which, from process start to a byte landing on disk and the response going
back. For the target design see [Architecture.md](Architecture.md).

Committed transactions for another server are pushed there by the
forwarder (§5.10), which then marks them `delivered`.

---

## 1. Layers

```
┌──────────────────────────────────────────────────────────────────────┐
│ app/main/main.cpp         wiring, signals                            │
├──────────────────────────────────────────────────────────────────────┤
│ forwarder/forwarder.cpp   pushes committed remote transactions to    │
│                           peers (worker thread, retries), §5.10      │
│ retention/scheduler.cpp   deletes expired transactions (worker)      │
├──────────────────────────────────────────────────────────────────────┤
│ api/server.cpp            HttpServer: sockets, TLS, HTTP parsing,    │
│                           SessionExchange (implements api::Exchange) │
│ api/router.cpp            Router: method + path -> Route             │
│ api/handlers.cpp          TransactionHandlers: HTTP <-> service      │
│ api/auth_handlers.cpp     AuthHandlers: POST/DELETE /auth/token      │
│ api/json.cpp, http.cpp    JSON decode/encode, ErrCode -> HTTP status │
├──────────────────────────────────────────────────────────────────────┤
│ auth/authenticator.cpp    Basic / user token / peer token checks     │
│ auth/session_store.cpp    user tokens (in memory, SHA-256 keyed)     │
│ auth/login_limiter.cpp    backoff on wrong passwords (429)           │
│ auth/user_directory.cpp   IUserDirectory factory:                    │
│   local_directory.cpp       users/groups from config (PBKDF2)        │
│   ldap_directory.cpp        users/groups from LDAP (WITH_LDAP only)  │
│ ldapclient/               LDAP bind + search (for ldap_directory)    │
├──────────────────────────────────────────────────────────────────────┤
│ transaction/service.cpp   TransactionService: access rules, state    │
│                           machine, per-transaction locks, biz log    │
│ transaction/repository.cpp  in-memory index + meta.json persistence  │
│ transaction/codec.cpp     meta.json / manifest.json encode/decode    │
│ transaction/state_machine.cpp  allowed state transitions             │
├──────────────────────────────────────────────────────────────────────┤
│ storage/storage.cpp       FileStore, Upload, Download (disk I/O)     │
├──────────────────────────────────────────────────────────────────────┤
│ net/http_client.cpp       HTTP(S) client, used by forwarder and ftc  │
├──────────────────────────────────────────────────────────────────────┤
│ common/ logging/ config/  errors, ids, paths, sha256, base64, logs,  │
│                           TOML                                       │
└──────────────────────────────────────────────────────────────────────┘
```

Each layer only calls the layer below it. `api` never touches `storage`
directly except through the `storage::Download` / `PendingUpload` objects that
the service hands out.

### Library dependencies

Static libraries under `src/lib/confide/` and `src/lib/client/` (CMake targets `confide::<name>-static`) and the
executables under `src/app/`, as linked in their `CMakeLists.txt`. An arrow
points from a target to what it links, in that target's color (the color of
its border); solid = `PUBLIC` (its headers use the dependency, so users of the
target get it too), dashed = `PRIVATE` (used only inside its `.cpp` files). Only direct links are drawn: `confide-server` gets
`transaction`, `storage`, `config`, `logging` and `common` through `api` and
`forwarder`.

```mermaid
flowchart TB
    subgraph apps[Executables]
        server[confide-server<br/>app/main]
        ftc[ftc<br/>app/cli]
        passwd[confide-passwd<br/>app/passwd]
    end

    subgraph libs[Libraries]
        client
        forwarder
        retention
        api
        auth
        ldapclient
        transaction
        net
        storage
        config
        logging
        common
    end

    version([confide::version<br/>generated header])

    server --> api
    server --> auth
    server --> retention
    server --> forwarder
    server --> version
    ftc -.-> net
    ftc -.-> common
    passwd --> auth

    forwarder --> transaction
    forwarder --> storage
    forwarder --> logging
    forwarder --> net
    forwarder -.->|encode_receive| api

    retention --> transaction
    retention --> logging

    api --> transaction
    api --> config
    api --> logging

    auth --> config
    auth --> common
    auth -.->|WITH_LDAP| ldapclient

    transaction --> storage
    transaction --> logging
    transaction --> common

    net --> common
    storage --> common
    config --> logging
    config --> common
    logging --> common

    ftc -.-> client
    client --> net
    client --> common

    %% Arrow and border color = the target the arrow starts from.
    %% linkStyle counts arrows in the order declared above (from 0):
    %% adding or removing one shifts the numbers after it.
    linkStyle 0,1,2,3,4 stroke:#2563eb,stroke-width:2px
    linkStyle 5,6 stroke:#9333ea,stroke-width:2px
    linkStyle 7 stroke:#db2777,stroke-width:2px
    linkStyle 8,9,10,11,12 stroke:#ea580c,stroke-width:2px
    linkStyle 13,14 stroke:#ca8a04,stroke-width:2px
    linkStyle 15,16,17 stroke:#16a34a,stroke-width:2px
    linkStyle 18,19,20 stroke:#dc2626,stroke-width:2px
    linkStyle 21,22,23 stroke:#0891b2,stroke-width:2px
    linkStyle 24 stroke:#65a30d,stroke-width:2px
    linkStyle 25 stroke:#64748b,stroke-width:2px
    linkStyle 26,27 stroke:#a16207,stroke-width:2px
    linkStyle 28 stroke:#0f766e,stroke-width:2px
    linkStyle 29 stroke:#9333ea,stroke-width:2px
    linkStyle 30,31 stroke:#4f46e5,stroke-width:2px
    style server stroke:#2563eb,stroke-width:3px
    style ftc stroke:#9333ea,stroke-width:3px
    style passwd stroke:#db2777,stroke-width:3px
    style forwarder stroke:#ea580c,stroke-width:3px
    style retention stroke:#ca8a04,stroke-width:3px
    style api stroke:#16a34a,stroke-width:3px
    style auth stroke:#dc2626,stroke-width:3px
    style transaction stroke:#0891b2,stroke-width:3px
    style net stroke:#65a30d,stroke-width:3px
    style storage stroke:#64748b,stroke-width:3px
    style config stroke:#a16207,stroke-width:3px
    style logging stroke:#0f766e,stroke-width:3px
    style client stroke:#4f46e5,stroke-width:3px
```

Things the graph shows:

- `api` does not depend on `auth`: it only knows the `api::IAuthenticator`
  interface, and `main` adapts `auth::Authenticator` to it
  (`HeaderAuthenticator`). Likewise `transaction` knows nothing of `config`,
  `auth` or `forwarder`; `main` hands it lambdas (`DestinationCheck`,
  `MembershipCheck`, `CommitHook`).
- `ftc` shares only `net` and `common` with the server; it never links the
  server libraries. The UI-independent part of `ftc` lives in `client`
  (`src/lib/client/`), so other front ends (GUI, ...) can reuse it.
- `forwarder -> api` is the one link that goes sideways: it uses
  `api::encode_receive()` so that the push body is exactly what the peer's
  `decode_receive()` parses. It is `PRIVATE`, so nothing above inherits it.
- `ldapclient` is built and linked only with `-DWITH_LDAP=ON` (the default);
  without it `auth` compiles `ldap_directory_disabled.cpp` instead.
- Tests link the library they test: `<lib>_tests` in `tests/unit/<lib>/`;
  `forwarder_tests` also links `api` to run a real peer server in-process.

External libraries, per target:

| Target        | PUBLIC                                     | PRIVATE                                                 |
| ------------- | ------------------------------------------ | ------------------------------------------------------- |
| `common`      |                                            | Boost (headers: Uuid), OpenSSL::Crypto (SHA-256)        |
| `logging`     | Threads                                    |                                                         |
| `config`      |                                            | toml11                                                  |
| `auth`        |                                            | OpenSSL::Crypto (PBKDF2, token hashes)                  |
| `ldapclient`  |                                            | OpenLDAP (pkg-config)                                   |
| `transaction` |                                            | Boost.JSON (meta.json, manifest.json)                   |
| `api`         | Boost (Asio, Beast), OpenSSL::SSL, Threads | Boost.JSON                                              |
| `net`         | Boost (headers)                            | Boost.JSON, OpenSSL::SSL, Threads                       |
| `forwarder`   |                                            | Boost.JSON                                              |
| `client`      | Boost (headers), Boost.JSON                | toml11 (config files)                                   |
| `ftc`         |                                            | Boost.JSON, Boost.ProgramOptions, OpenSSL::SSL, Threads |

### Error model

Every fallible function returns `common::Result<T>` = `std::expected<T, Error>`
([common/error.hpp](src/lib/confide/common/error.hpp)). `CFD_TRY(var, expr)` /
`CFD_TRYV(expr)` work like Rust's `?`: on error they return early with the
same `Error`. Errors bubble up unchanged to the handler, which turns
`Error::code` into an HTTP status with `status_for()`
([api/http.cpp](src/lib/confide/api/http.cpp)):

| ErrCode                        | HTTP                                                        |
| ------------------------------ | ----------------------------------------------------------- |
| validation                     | 400                                                         |
| auth                           | 401                                                         |
| forbidden                      | 403 (handlers send **404** instead, so ids can't be probed) |
| notfound                       | 404                                                         |
| conflict                       | 409 (the router uses it for **405** method not allowed)     |
| gone                           | 410                                                         |
| integrity, unknown_destination | 422                                                         |
| unavailable                    | 503 (also: LDAP unreachable)                                |
| throttled                      | 429 (too many wrong passwords, see §4.3)                    |
| io, internal                   | 500                                                         |

Error body: `{"error":"<code>","detail":"..."}` (`error_body()`).

---

## 2. Startup

[app/main/main.cpp](src/app/main/main.cpp)

```
main(argc, argv)
├── -h/--help -> usage;  -v/--version -> version::kProjectVersionString
├── config::ConfigLoader::from_file(path)          -> config::Config
│     merges auth.users_file + [[user]], auth.groups_file + [[group]]
├── fs::create_directories(log dir)
├── logging::TechLog(FileSink "technical.log")
├── logging::BusinessLog(FileSink "business.log", SystemClock)
├── tlog: "starting" with version; every cfg.warnings() entry as a warning
└── serve(cfg, clock, tlog, blog)
    ├── storage::FileStore::open(storage.root)
    │     creates <root>/transactions, wipes and recreates <root>/tmp
    ├── auth::make_directory(cfg, &tlog)                  -> unique_ptr<IUserDirectory>
    │     auth.provider = "local": LocalDirectory::create(cfg)
    │                              parses every user's password_hash (fails startup if bad)
    │     auth.provider = "ldap":  make_ldap_directory(cfg.auth().ldap)
    │                              (`validation` in a build without WITH_LDAP)
    ├── transaction::TransactionRepository repo(store)
    ├── repo.load()
    │     store.list_transactions()          -> ids of folders
    │     for each id: store.read_document(id, meta) -> decode_meta()
    │     fills the in-memory index_ (unordered_map<id, Transaction>)
    ├── transaction::TransactionService service(repo, store, blog, clock, ServiceOptions{
    │       local_server, default_retention_days, max_retention_days,
    │       check_destination = destination_check(cfg, directory),  // FR-13 lambda
    │       is_recipient = directory.is_member(user, target),       // group targets
    │       on_committed = forward->enqueue(tx.id) if tx.target_server set })
    ├── forwarder::Forwarder forwarding(service, store, tlog, forwarder_options(cfg))
    │     one forwarder::Peer per [[peer]]: https if [tls] enabled, tls.ca to verify
    ├── api::TransactionHandlers handlers(service, blog, tlog)
    ├── api::Router router
    ├── handlers.register_routes(router)                  // see §3
    ├── auth::Authenticator::create(cfg, directory, clock)
    │     SHA-256 of every peer accept_token,
    │     SessionStore{token_ttl_s, token_idle_s}, LoginLimiter{defaults}
    ├── HeaderAuthenticator authenticator(...)            // adapter, see §4.3
    ├── api::AuthHandlers auth_handlers(authenticator, tlog)
    ├── auth_handlers.register_routes(router)             // /auth/token, see §3
    ├── api::ServerOptions::from_config(cfg)              // + make_tls_context() if TLS
    ├── api::HttpServer server(options, router, authenticator, tlog)
    ├── signal_set(SIGINT, SIGTERM).async_wait(-> server.stop())
    ├── server.start()                                    // see §4.1
    ├── retention::RetentionScheduler retention(service, tlog, sweep_interval_s)
    ├── retention.start()      // worker thread: run_once() now, then every interval
    │     run_once(): for id in service.list_expired():   // expires_at <= now, any state
    │                   service.expire(id)                // -> expired, delete folder,
    │                                                     //    blog `expired`
    │                 failures -> tlog.warn, retried next sweep
    ├── forwarding.start()     // queues service.list_outgoing(), worker thread, see §5.10
    ├── no TLS -> tlog.warn("passwords travel unencrypted")
    ├── signal_io.run()        // blocks main thread until a signal
    ├── server.wait()          // joins the server's worker threads
    ├── forwarding.stop()      // cancels a push in progress, joins the worker
    └── retention.stop()       // wakes the worker (condition_variable), joins it
```

`destination_check` (FR-13): a local target must be a user **or a group**
known to the directory (`has_user` / `has_group`); a remote target must be a
configured peer.

---

## 3. Routes

Registered in `TransactionHandlers::register_routes()`
([api/handlers.cpp](src/lib/confide/api/handlers.cpp)). Each `Def` becomes a
`Route{method, pattern, access, handler}`; the handler is a lambda that calls
the member function: `[this, fn](RequestContext& ctx) { return (this->*fn)(ctx); }`.

**User API**: `TransactionHandlers`, access `user`.

| Method | Pattern                            | Handler       | Service call                             |
| ------ | ---------------------------------- | ------------- | ---------------------------------------- |
| POST   | `/transactions`                    | `create`      | `service.create`                         |
| GET    | `/transactions?box=in\|out`        | `list`        | `service.list`                           |
| GET    | `/transactions/{id}`               | `get`         | `service.get`                            |
| POST   | `/transactions/{id}/commit`        | `commit`      | `service.commit`                         |
| GET    | `/transactions/{id}/files`         | `list_files`  | `service.get`                            |
| PUT    | `/transactions/{id}/files/{path*}` | `upload`      | `service.begin_upload` → `PendingUpload` |
| GET    | `/transactions/{id}/files/{path*}` | `download`    | `service.open_download` + `service.get`  |
| DELETE | `/transactions/{id}/files/{path*}` | `remove_file` | `service.remove_file`                    |

**Server-to-server API**: `TransactionHandlers`, access `peer`.

| Method | Pattern                                     | Handler   | Service call          |
| ------ | ------------------------------------------- | --------- | --------------------- |
| POST   | `/internal/transactions`                    | `receive` | `service.receive`     |
| GET    | `/internal/transactions/{id}`               | `get`     | `service.get` ¹       |
| PUT    | `/internal/transactions/{id}/files/{path*}` | `upload`  | (same as user upload) |
| POST   | `/internal/transactions/{id}/commit`        | `commit`  | (same as user commit) |

¹ The pushing peer may read the transaction it pushed.

**Tokens**: `AuthHandlers` (`/auth`) and `AdminHandlers` (`/admin`).

| Method | Pattern        | Access           | Handler  | Service call                 |
| ------ | -------------- | ---------------- | -------- | ---------------------------- |
| POST   | `/auth/token`  | `password`       | `login`  | `auth.issue_token`           |
| DELETE | `/auth/token`  | `user`           | `logout` | `auth.revoke_token`          |
| POST   | `/admin/token` | `admin_password` | `login`  | `sessions.issue_admin_token` |
| DELETE | `/admin/token` | `admin`          | `logout` | `auth.revoke_token`          |

**Admin API**: `AdminHandlers`, access `admin`.

| Method | Pattern                              | Handler       | Service call                 |
| ------ | ------------------------------------ | ------------- | ---------------------------- |
| GET    | `/admin/transactions`                | `list`        | `service.admin_list`         |
| GET    | `/admin/transactions/{id}`           | `get`         | `service.admin_get`          |
| DELETE | `/admin/transactions/{id}`           | `remove`      | `service.admin_delete`       |
| PUT    | `/admin/transactions/{id}/retention` | `retention`   | `service.set_retention`      |
| GET    | `/admin/status`                      | `status`      | see ²                        |
| GET    | `/admin/sessions`                    | `sessions`    | `sessions.sessions`          |
| DELETE | `/admin/sessions/{user}`             | `revoke_user` | `sessions.revoke_user`       |
| GET    | `/admin/log`                         | `log`         | `logging::read_business_log` |

² `service.admin_list`, `list_outgoing` and `sessions.sessions`.

The `/admin/*` routes ([api/admin_handlers.cpp](src/lib/confide/api/admin_handlers.cpp))
are registered by `main` only when `auth.admin_group` is set.

`{name}` matches one path segment, `{name*}` matches the rest including `/`.

`Access` ([api/router.hpp](src/lib/confide/api/router.hpp)) says which credentials
the server accepts before the handler runs:

| Access           | Authorization header                                         |
| ---------------- | ------------------------------------------------------------ |
| `user`           | `Basic base64(user:pass)` **or** `Bearer ftu_<token>`        |
| `password`       | `Basic` only (a token must not buy a new token)              |
| `peer`           | `Bearer <peer accept_token>`; user tokens are refused        |
| `admin`          | `Basic` **or** `Bearer fta_<admin token>`, plus membership ³ |
| `admin_password` | `Basic` only, plus membership ³ (POST /admin/token)          |

³ `is_member(user, auth.admin_group)` is checked on every request; a user who
is not a member gets 403.

User (`ftu_`) and admin (`fta_`) tokens live in one `SessionStore` with a
`Scope`; `verify` only accepts a token of the scope the route asks for, so an
admin token opens no user route and a user token no admin route.

---

## 4. Request lifecycle (common to every request)

### 4.1 Threads and coroutines

[api/server.cpp](src/lib/confide/api/server.cpp)

```
HttpServer::start()
├── make_address(bind), else resolve the host name (first address), acceptor.open/set_option/bind/listen
├── co_spawn(acceptor strand, Impl::accept_loop())
├── N threads, each running ioc.run()        // N = rest.threads or hardware_concurrency
└── asio::thread_pool blocking(M)            // M = rest.blocking_threads or max(2 * cores, 4)

Impl::accept_loop()                           // coroutine, runs forever
└── loop: co_await acceptor.async_accept(make_strand(ioc))
          co_spawn(socket's strand, Impl::serve(socket))   // one coroutine per connection
```

There is one `io_context` shared by all threads. Each connection has its own
**strand**, so one connection's code never runs on two threads at once, but
different connections run in parallel.

All handler code runs on those threads. Service and storage calls are
**synchronous**, so the calls that can block for long are moved to the
`blocking` pool with `co_await offload(pool, fn)` ([api/blocking.hpp](src/lib/confide/api/blocking.hpp)):
authentication (may call LDAP), `begin_upload`, each upload chunk write,
`finish` (fsync + rename), `open_download` and each download chunk read. The
coroutine stays suspended meanwhile and resumes on its own strand, so the
network threads keep accepting and serving other connections while a disk or
the directory server is slow. Handlers get the pool as `ctx.blocking`.
Short calls (create, list, commit) still run inline.

`offload()` must never be awaited with a lock held. A full pool delays only
the requests waiting for it (including their authentication), not the
network threads. `server.wait()` joins the pool after the network threads.

### 4.2 Per connection

```
Impl::serve(socket)
├── beast::tcp_stream stream(socket)
├── track(stream)                           // registered so stop() can close it
├── plain HTTP:  serve_requests(stream)
│   TLS:         ssl::stream tls(stream, ctx)
│                co_await tls.async_handshake(server)
│                serve_requests(tls)
│                co_await tls.async_shutdown()
└── forget(conn)

Impl::serve_requests(stream)                // keep-alive loop
└── loop:
    ├── Parser parser                       // http::request_parser<buffer_body>
    │     header_limit = max_header_bytes, body_limit = max_upload_bytes
    ├── co_await http::async_read_header(stream, buffer, parser)
    │     ── reads ONLY the request line + headers, not the body
    │     eof           -> return (client closed)
    │     header_limit  -> write_response(413) and return
    │     timeout       -> return
    │     other error   -> write_response(400) and return
    ├── SessionExchange ex(stream, buffer, parser, options)
    ├── co_await dispatch(ex)
    └── if ex.must_close(): return          // client said close, error, or body not fully read
```

### 4.3 Dispatch: routing, authentication, handler

```
Impl::dispatch(ex)
├── req = ex.request()                      // parsed header (http::request_header<>)
├── router.match(req.method(), sv(req.target()))
│   ├── split target at '?'
│   ├── split_path(path) + url_decode() each segment
│   ├── for each Entry: match_segments(entry.segments, segments)
│   │     path matches and method matches -> parse_query() -> Match{route, params, query}
│   ├── path matched for another method only -> Error conflict   -> 405
│   └── nothing matched                        -> Error notfound -> 404
├── on error: ex.send(Response::error(...)), return
│
├── source = client_address(req, ex.remote_address())   // done in serve_requests()
│     // canonical IP; via X-Forwarded-For only when the socket peer is in
│     // rest.trusted_proxies (common::client_address, rightmost untrusted hop)
├── switch route.access:                     // all inside offload(blocking, ...)
│     peer     -> auth.authenticate_peer(req)
│     password -> auth.authenticate_password(req, source)
│     user     -> auth.authenticate_user(req, source)
│   │
│   │  HeaderAuthenticator (main.cpp) reads the Authorization header and calls
│   │  auth::Authenticator ([auth/authenticator.cpp]):
│   │
│   ├── authenticate_user(header, source)
│   │     "Bearer ..." -> SessionStore::verify(token)        // see below
│   │     otherwise    -> authenticate_password(header, source)
│   │
│   ├── authenticate_password("Basic base64(user:pass)", source)
│   │     credentials(header, "Basic") -> base64_decode -> split at first ':'
│   │     LoginLimiter::check(user, source)     -> 429 throttled, directory not asked
│   │     directory.verify(user, password)
│   │       LocalDirectory: unknown user -> dummy hash verify (same timing)
│   │                       fingerprint = SHA-256(salt || password)
│   │                       cache hit -> ok; else PasswordHash::verify() (PBKDF2), cache it
│   │       LdapDirectory:  cached bind (SHA-256 fingerprint, cache_ttl_s) -> ok
│   │                       else ldapclient authenticate (bind + group search),
│   │                       caches bind and groups; LDAP down -> 503 unavailable
│   │     ok   -> LoginLimiter::succeeded(user, source)
│   │     auth -> LoginLimiter::failed(user, source)
│   │     -> Caller{name as the directory spells it, is_peer=false}
│   │
│   └── authenticate_peer("Bearer <token>")
│         token starting with "ftu_" -> 401 (user tokens never accepted here)
│         SHA-256(token), constant-time compare against every peer (no early exit)
│         -> Caller{name = peer name, is_peer=true}
│
├── on error: throttled -> tlog.warn(method, target, source, detail)
│             ex.send(error; 401 adds WWW-Authenticate: Basic / Bearer), return
│
├── RequestContext ctx{ex, caller, params, query}
├── try { co_await route.handler(ctx) }      // -> TransactionHandlers::<fn>(ctx)
│   catch (std::exception) { log }
└── if the handler threw or sent nothing: tlog.error + ex.send(500)
```

**User tokens** — `auth::SessionStore`
([auth/session_store.cpp](src/lib/confide/auth/session_store.cpp)), one mutex:

- `issue(user)`: 32 bytes from `RAND_bytes` → token `"ftu_" + 64 hex`.
  Only `SHA-256(token)` is stored as the map key, with `{user, created,
  last_used, expires_at = now + token_ttl_s}`. Expired sessions are swept
  here (no timer); past `max_per_user` (20) the user's oldest session is
  dropped.
- `verify(token)`: must start with `ftu_`; looked up by digest; expired if
  past `expires_at` **or** unused for `token_idle_s` → erased, 401.
  Otherwise `last_used = now` (sliding idle timeout) → user name.
- `revoke(token)`: erases the digest. Unknown tokens are ignored.
- In memory only: a restart logs everybody out.

**Password guessing** — `auth::LoginLimiter`
([auth/login_limiter.cpp](src/lib/confide/auth/login_limiter.cpp)), one mutex.
Three counters per failure, user names lowercased:

| Key             | Free failures | Stops                          |
| --------------- | ------------- | ------------------------------ |
| `p:<user>:<ip>` | 5             | one user mistyping             |
| `s:<ip>`        | 20            | one address trying many names  |
| `u:<user>`      | 50            | many addresses trying one name |

Past the free count, each failure blocks the key for `30 s × 2^n`, capped
at 900 s. `check()` refuses (429, `retry in N s`) while any of the three
keys is blocked, so the directory (and LDAP's own lockout) never sees the
attempt. `succeeded()` clears the pair and user keys but not the address
key. Idle keys are pruned when the table passes 10 000 entries. Only
Basic credentials go through the limiter; tokens do not.

### 4.4 Exchange: how handlers talk to the socket

Handlers never see the socket. They use `api::Exchange`
([api/http.hpp](src/lib/confide/api/http.hpp)), implemented by
`SessionExchange<Stream>` in server.cpp (and by a fake in tests).

- **`request()`**: the parsed header.
- **`remote_address()`**: the client IP (`SessionExchange` only, used by
  `dispatch` for the LoginLimiter).
- **`read_body(buf)`**: sends `100 Continue` if the client asked
  (`send_continue()`), then `co_await http::async_read(stream, buffer,
  parser)` with the parser's body pointed at `buf`. Returns the bytes read,
  0 at the end of the body. The body is never fully in memory.
- **`read_body_string(max)`**: loops `read_body()` into a `std::string`
  (for JSON bodies); rejects more than `max`.
- **`send(Response)`**: `write_response()` builds an
  `http::response<string_body>`, sets `Server`, `Content-Type` and
  keep-alive, then `co_await http::async_write`.
- **`send_file(Download&, sha256)`**: writes the header
  (`application/octet-stream`, `Content-Length`, `X-Checksum-SHA256`) with
  `async_write_header`, then loops `file.read(1 MiB)` (offloaded) →
  `async_write` per chunk.
- **`responded()`**: true once `send` / `send_file` has started.

Keep-alive is kept only if the client wants it **and** the body was fully
read; otherwise the leftover body bytes would be parsed as the next request.

### 4.5 Error path inside a handler

Every handler step that can fail does:

```cpp
if (!x) co_return co_await fail(ctx, x.error());
```

`TransactionHandlers::fail(ctx, err)`:
1. if a response was already started, do nothing;
2. if the status would be 500, write the error with file:line to the tech log;
3. `forbidden` is sent as `404 "no such transaction"`;
4. otherwise `ctx.exchange.send(Response::error(err))`.

---

## 5. Per-endpoint chains

Notation: `→` = calls. All `service_` methods are in
[transaction/service.cpp](src/lib/confide/transaction/service.cpp), `repo_` in
[transaction/repository.cpp](src/lib/confide/transaction/repository.cpp), `store_` in
[storage/storage.cpp](src/lib/confide/storage/storage.cpp).

### Shared building blocks

**Access rules** (service.cpp, anonymous namespace):
- `is_sender`: user (not peer), transaction created here, `caller.name == tx.sender`
- `is_target`: user, transaction is local (`target_server` empty), and
  `caller.name == tx.target_user` **or** `options_.is_recipient(caller.name,
  tx.target_user)` — i.e. the caller is a member of the target group
  (`IUserDirectory::is_member`; local groups or LDAP groups)
- `is_origin_peer`: peer, `caller.name == tx.origin_server`
- `may_write` = sender or origin peer
- `may_read` = sender, origin peer, or target once the state is no longer `open`

**State machine** ([transaction/state_machine.cpp](src/lib/confide/transaction/state_machine.cpp)):

```
open ──► committed ──► delivered
  │          │             │
  └──────────┴─────────────┴──► expired
```
- `require_mutable(state)`: only `open` (else 409, or 410 if expired)
- `require_readable(state)`: `committed` or `delivered`
- `check_transition(from, to)`

**Per-transaction lock:** `service.lock_for(id)` returns a `shared_ptr<mutex>`
from `locks_` (guarded by `locks_mu_`). Every write operation holds it.
The repository also has its own `mu_` around `index_`.

**Persisting a transaction:** `repo.save(tx)` →
`store.write_document(id, meta, encode_meta(tx))` → `begin_write()` (temp
file in `tmp/`) → `Upload::write()` → `Upload::commit()` (fflush, fsync,
rename over `meta.json`) → update `index_`. So `meta.json` is always replaced
atomically.

### 5.1 POST /transactions (create)

```
TransactionHandlers::create(ctx)
├── co_await ctx.exchange.read_body_string(max_json_bytes)
├── decode_create(body)                                 api/json.cpp -> CreateRequest
├── service_.create(caller, req)
│   ├── reject peers, empty target_user, retention_days < 0 or > max_retention_days
│   ├── local target? (target_server empty or == local_server) -> target_server = ""
│   ├── options_.check_destination(target_user, target_server)   // main.cpp lambda
│   │     local: directory.has_user(user) || has_group(user)   remote: cfg.find_peer(server)
│   ├── common::expires_at(clock.now(), days)
│   ├── Transaction{id = TransactionId::generate(), state = open, ...}
│   ├── repo_.insert(tx)
│   │   ├── index_.contains(id) -> conflict
│   │   ├── store_.create_transaction(id)     mkdir transactions/<id>/ and files/
│   │   ├── store_.write_document(id, meta, encode_meta(tx))
│   │   │     on failure: store_.remove_transaction(id)
│   │   └── index_.emplace(id, tx)
│   └── blog_.record(tx_created)
└── ctx.exchange.send(201, encode_transaction(tx))
```

### 5.2 PUT /transactions/{id}/files/{path*} (upload)

```
TransactionHandlers::upload(ctx)
├── id_param(ctx)    -> TransactionId::parse(params["id"])
├── path_param(ctx)  -> RelativePath::parse(params["path"])     // rejects "..", absolute, etc.
├── UploadKey{sha256, length} from X-Checksum-SHA256 + X-Upload-Length   // both required -> 400
│     length > HandlerOptions::max_upload_bytes                          -> 400
├── offset = X-Upload-Offset (default 0); > length -> 400
├── Content-Length known and != length - offset                          -> 400
├── offload: service_.begin_upload(caller, id, path, key, offset)
│   ├── lock(id)
│   ├── repo_.find(id)                 -> 404
│   ├── may_write(caller, tx)          -> 403 (sent as 404)
│   ├── require_mutable(tx.state)      -> 409 / 410
│   ├── claim_upload(id, path)         -> 409 resume_conflict if already running
│   │     (active_uploads_, released when the PendingUpload is dropped or finished)
│   ├── store_.begin_upload(id, path, key, offset)
│   │     paths: partial/<sha256(path)>.part and .key
│   │     offset 0: write .key (fsync), open .part "wb"           // starts over
│   │     offset N: .key == key and size(.part) == N, else 409 resume_conflict;
│   │               re-hash the N bytes into a new hasher, open .part "ab"
│   │     -> storage::Upload (size() = N)
│   ├── return PendingUpload(service, id, caller, slot, upload)
│   └── (lock released here: the body can take minutes)
│
├── loop:                                               // 1 MiB buffer
│   ├── n = co_await ctx.exchange.read_body(buf)        // network -> buf
│   │     error (connection gone) -> offload: pending->suspend()
│   │                                (fflush + fsync; .part and .key stay), log, respond
│   ├── n == 0 -> break
│   └── offload: pending->write(buf[0..n])
│         Upload::write(): past key.length -> 400 (discarded)
│                          fwrite to .part + hasher.update()
│
├── offload: pending->finish()
│   ├── lock(id) again
│   ├── repo_.find(id), require_mutable(state)          // committed meanwhile? -> 409
│   ├── upload_.commit()
│   │     size < key.length -> 400, bytes kept (suspend)
│   │     Upload::finish(): fflush + fsync + fclose
│   │                       hasher.finish(); compare to key.sha256 -> 422 integrity
│   │                       create_directories(parent), check clashes -> 409
│   │                       rename(.part, transactions/<id>/files/<path>), remove .key
│   │     -> StoredFile{path, size, sha256}
│   ├── release the (id, path) slot
│   ├── upsert_file(tx.files, entry)                    // sorted by path, replaces same path
│   ├── repo_.save(tx)                                  // rewrites meta.json
│   └── blog_.record(file_added)
└── ctx.exchange.send(201, encode_file(entry))
```

A `PendingUpload` dropped without `finish()` (the connection broke) calls
`suspend()` from the `Upload` destructor: the bytes stay for a resume.
A failed write, a checksum mismatch or a path clash calls `discard()`,
which deletes `.part` and `.key`. A file in `files/` is therefore always
complete.

### 5.2a GET /transactions/{id}/uploads/{path*} (resume offset, FR-15)

```
TransactionHandlers::upload_offset(ctx)
├── UploadKey from ?sha256=&length=                       // both required -> 400
└── offload: service_.upload_offset(caller, id, path, key)
    ├── lock(id), find, may_write, require_mutable      (same as begin_upload)
    ├── upload_active(id, path)        -> 409 resume_conflict
    └── store_.partial_offset(id, path, key)
          no .part                -> 0
          .key != key             -> delete .part/.key, 0   // content changed
          else                    -> size(.part)
-> 200 {"offset": N}
```

Partial files are removed by `commit()` (`store_.remove_partials(id)`),
`remove_file()` (that path, unless it is being uploaded), deleting the
transaction (the whole folder goes), and the retention sweep:
`service.sweep_partials(partial_ttl)` -> `store_.sweep_partials()` deletes
every `.part` whose mtime is older than `retention.partial_ttl_h`.

The client side (`client::upload_files()`, used by `ftc send` and `add`):
GET the transaction's files and skip those with the same path and SHA-256;
for each other file, hash it, then loop: GET the offset, PUT from there.
A retryable failure (`unavailable`, `resume_conflict`) waits 2 s, 4 s, ...
(max 30 s) and tries again, up to `RetryOptions::retries` failures in a row;
an attempt that got further than the one before resets the count. A 422
rehashes the file once and starts over. `commit_transaction()` retries
too, after asking whether the lost commit went through. ftc's HttpClient
has a 2 min idle timeout, so a dead connection without a reset still ends
in a retry.

### 5.3 DELETE /transactions/{id}/files/{path*}

```
TransactionHandlers::remove_file(ctx)
├── id_param, path_param
├── service_.remove_file(caller, id, path)
│   ├── lock(id); repo_.find; may_write; require_mutable
│   ├── find path in tx.files                     -> 404
│   ├── store_.remove_file(id, path)              unlink + remove empty parent dirs
│   ├── tx.files.erase(...); repo_.save(tx)
│   └── blog_.record(file_removed)
└── ctx.exchange.send(204)
```

### 5.4 POST /transactions/{id}/commit (also /internal/... for peers)

```
TransactionHandlers::commit(ctx)
├── id_param
├── service_.commit(caller, id)
│   ├── lock(id)
│   │   ├── repo_.find; may_write
│   │   ├── check_transition(state, committed)
│   │   ├── for each file: store_.hash_file(id, path)   // re-read and re-hash from disk
│   │   │     size or sha256 differs -> 422 integrity  (NFR-6)
│   │   ├── state = committed, committed_at = now
│   │   ├── repo_.save_manifest(tx)    -> write_document(manifest, encode_manifest(tx))
│   │   ├── repo_.save(tx)             -> meta.json
│   │   └── blog_.record(committed)    // or `received` when a peer commits
│   └── (unlocked) options_.on_committed(tx)   // empty for now; forwarder hook
└── ctx.exchange.send(200, encode_transaction(tx))
```

### 5.5 GET /transactions?box=in|out (list)

```
TransactionHandlers::list(ctx)
├── ctx.query_value("box")  default "in"   -> Box::in / Box::out, else 400
├── service_.list(caller, box)
│   ├── peers get an empty list
│   ├── repo_.find_if(pred)          // copies matching entries out of index_
│   │     out: is_sender
│   │     in:  is_target && state in {committed, delivered}
│   └── sort newest first
└── ctx.exchange.send(200, encode_transaction_list(txs))
```

No disk access: everything comes from the in-memory index. With LDAP,
`is_recipient` may ask the directory for the caller's groups (cached for
`cache_ttl_s`).

### 5.6 GET /transactions/{id} and GET /transactions/{id}/files

```
TransactionHandlers::get / list_files(ctx)
├── id_param
├── service_.get(caller, id)
│   ├── repo_.find(id)       -> 404
│   └── may_read             -> 403 (sent as 404)
└── ctx.exchange.send(200, encode_transaction(tx))  /  encode_files(tx.files)
```

### 5.7 GET /transactions/{id}/files/{path*} (download)

```
TransactionHandlers::download(ctx)
├── id_param, path_param
├── offload: service_.open_download(caller, id, path)
│   ├── repo_.find; may_read
│   ├── require_readable(state)       // open -> 409, expired -> 410
│   ├── tx.find_file(path)            -> 404
│   └── store_.open_read(id, path)
│         stat() + fopen("rb") -> storage::Download{file, size}
├── service_.get(caller, id)          // to get the stored sha256 for the header
├── tx.find_file(path)
├── co_await ctx.exchange.send_file(file, entry.sha256)
│     header: 200, octet-stream, Content-Length, X-Checksum-SHA256
│     loop: offload: file.read(1 MiB) -> async_write chunk
│     on error after the header went out: close the connection (no error response possible)
└── blog_.record(downloaded)          // only after a complete send
```

### 5.8 POST /internal/transactions (peer pushes a transaction)

```
TransactionHandlers::receive(ctx)              // Access::peer, Bearer token already checked
├── co_await ctx.exchange.read_body_string(max_json_bytes)
├── decode_receive(body)                       -> ReceiveRequest{id, sender, target_user, created_at, expires_at}
├── service_.receive(peer, req)
│   ├── must be a peer; sender/target_user required; expires_at > created_at
│   ├── check_destination(target_user, "")    // target must be a local user
│   ├── lock(req.id)
│   ├── Transaction{id = req.id (same id as on the sender server),
│   │               origin_server = peer.name, target_server = "", state = open}
│   └── repo_.insert(tx)                       // 409 if the id already exists
└── ctx.exchange.send(201, encode_transaction(tx))
```

The peer then uploads files with `PUT /internal/transactions/{id}/files/...`
and commits with `POST /internal/transactions/{id}/commit`. These use the same
`upload` and `commit` handlers as above; `may_write` passes because
`is_origin_peer` is true. Commit logs `received` instead of `committed`.

### 5.9 POST /auth/token (login) and DELETE /auth/token (logout)

[api/auth_handlers.cpp](src/lib/confide/api/auth_handlers.cpp)

```
AuthHandlers::login(ctx)                       // Access::password: Basic already checked
├── auth_.issue_token(ctx.caller.name)         // HeaderAuthenticator -> Authenticator
│     -> SessionStore::issue(user)             // see §4.3
├── tlog.info("token issued for <user>")
└── ctx.exchange.send(200, encode_token(token, user, expires_at),
                      Cache-Control: no-store)
      body: {"token":"ftu_...","user":"<canonical name>","expires_at":"<ISO 8601>"}

AuthHandlers::logout(ctx)                      // Access::user
├── auth_.revoke_token(request)                // only acts on a "Bearer ftu_..." header
│     -> SessionStore::revoke(token)
├── tlog.info("token revoked for <user>")
└── ctx.exchange.send(204)
```

Logout with Basic credentials is accepted and does nothing.

### 5.10 Forwarding (sending side, FR-10)

[forwarder/forwarder.cpp](src/lib/confide/forwarder/forwarder.cpp). Not a route: a
worker thread on the sender's server that calls the peer's `/internal` API
(§5.8) with [net::HttpClient](src/lib/confide/net/http_client.hpp).

```
service.commit(alice, id)              // target_server = "siteB"
└── on_committed(tx) -> forwarding.enqueue(id)        // after the lock is released
service.retry_forward(alice, id)       // POST /transactions/{id}/retry, sender only
├── forwarding.status = pending, next_attempt_at = max(now, last_attempt_at + 5 s)
│     (retry_min_interval = the forwarder's first_retry; already pending: unchanged)
└── on_retry(tx) -> forwarding.enqueue(id, next_attempt_at - now)

Forwarder::enqueue(id, delay = 0)
├── id being pushed right now (active_id_)  -> retry_asked_ = true
├── id in the queue, waiting for a retry    -> due = min(due, now + delay) (attempts kept)
└── otherwise                               -> appended, due = now + delay

Forwarder::run()                       // one worker thread, one push at a time
├── wait until the earliest Pending.due (enqueue() and stop() wake it)
├── push(id)
│   ├── service.outgoing(id)           // committed, created here, target_server set
│   ├── peer = options.peers[tx.target_server]       // else `unknown_destination`
│   ├── HttpClient::create(peer.url, {tls.ca, io_timeout = 5 min})
│   │     set_token(peer.token); registered so stop() can cancel() it
│   ├── POST /internal/transactions    encode_receive(id, sender, target_user, times, comment)
│   │     409 = an earlier attempt got this far:
│   │       GET /internal/transactions/{id} -> "open": send the files again
│   │                                        else: only the confirmation got lost
│   ├── for each FileEntry: PUT /internal/transactions/{id}/files/{path}
│   │     after a 409 above: GET .../uploads/{path}?sha256=&length= first and
│   │       seek the file to that offset: only the rest is sent (FR-15)
│   │     body streamed from store.open_read() in 256 KiB chunks,
│   │     X-Checksum-SHA256 = entry.sha256 (the peer checks it, NFR-6),
│   │     X-Upload-Length = entry.size, X-Upload-Offset
│   ├── POST /internal/transactions/{id}/commit     // peer re-hashes, logs `received`
│   └── service.mark_delivered(id)     // committed -> delivered, blog `forwarded`
└── on error:
      cancelled by stop()  -> nothing recorded; queued again on next start
      unavailable / throttled / internal / io / integrity
          -> back into the queue, due in 5 s, 10 s, 20 s ... capped at 10 min
             service.record_forward_failure(id, err, wait)   // status `retrying`
      anything else (unknown user on the peer, wrong peer token, ...)
          -> tlog.error, dropped; stays `committed` until a retry or the next start
             service.record_forward_failure(id, err, nullopt) // `failed`, blog `forward_failed`
      retry_asked_ (enqueue() of this id during the push)
          -> queued once more, due in first_retry: a retry that arrives just
             after the push was recorded as failed is not lost, and asking in
             a loop does not become pushing in a loop
```

`Transaction::forwarding` (`ForwardInfo`, in meta.json) is what the sender
sees of this: status `pending` / `retrying` / `failed`, failed attempts so far
(across restarts), last and next attempt time and the error code of the last
failure. The error's detail (what the peer or the network said) is not kept
there: it goes to the technical log and, for `forward_failed`, the business
log. The API narrows the code further, to `unknown_destination` or
`forwarding_error` (`public_forward_error()` in api/json.cpp), so a sender
learns nothing about the servers' setup. It is not a `State`: the transaction stays `committed`, so
retention, access rules and `list_outgoing()` do not change. The API shows it
as `forwarding` on committed transactions created here for another server
(`"status":"pending"` until an attempt failed); `mark_delivered()` clears it.

`forwarding.start()` queues everything `service.list_outgoing()` returns, so
a push cut short by a restart is redone. Every network operation of the
client has an idle timeout (`io_timeout`) and `stop()` cancels a push in
progress, so shutdown never waits for a stalled peer.

---

## 6. End-to-end sequence (upload example)

```mermaid
sequenceDiagram
    participant C as Client
    participant S as HttpServer (serve_requests / dispatch)
    participant R as Router
    participant A as Authenticator
    participant H as TransactionHandlers::upload
    participant T as TransactionService
    participant P as PendingUpload
    participant F as FileStore / Upload
    participant Repo as TransactionRepository

    C->>S: PUT /transactions/{id}/files/a.txt (headers)
    S->>S: async_read_header()
    S->>R: match(PUT, target)
    R-->>S: Route{upload, user} + params
    S->>A: authenticate_user(Authorization)
    A-->>S: Caller{alice}
    S->>H: route.handler(ctx)
    H->>T: begin_upload(caller, id, path)
    T->>Repo: find(id)
    T->>F: begin_upload(id, path)  (temp file)
    T-->>H: PendingUpload
    loop each 1 MiB chunk
        H->>S: exchange.read_body(buf)
        S->>C: (100 Continue, first time)
        C-->>S: body bytes
        H->>P: write(chunk)
        P->>F: fwrite + sha256.update
    end
    H->>P: finish(expected sha)
    P->>F: commit(): fsync, verify sha, rename
    P->>Repo: save(tx)  (meta.json)
    P-->>H: FileEntry
    H->>S: exchange.send(201 JSON)
    S-->>C: 201 Created
```

---

## 7. Data on disk

```
<storage.root>/
├── tmp/                               meta/manifest temp files, wiped on start
└── transactions/
    └── <transaction-id>/
        ├── meta.json                  full Transaction (codec: encode_meta)
        ├── manifest.json              written once on commit (encode_manifest)
        ├── files/<relative/path>      payload
        └── partial/<h>.part, <h>.key  uploads not finished yet (FR-15, §5.2)
```

The in-memory `TransactionRepository::index_` is the read source for all
queries. `meta.json` is its durable copy, rewritten on every change and read
back only by `repo.load()` at startup.

---

## 8. Shutdown

```
SIGINT/SIGTERM -> signals handler (main.cpp) -> server.stop()
HttpServer::Impl::stop()
├── stopping = true
├── post(acceptor strand): acceptor.close()      -> accept_loop ends
└── for each tracked connection: post(conn strand): stream.close()
      -> pending reads/writes fail, coroutines finish, Upload destructors delete temp files
main: signal_io.run() returns -> server.wait() joins all threads
      -> forwarding.stop() (cancels a push in progress; redone on next start)
      -> retention.stop() (lets a running sweep finish) -> return 0
```

---

## 9. Logs

- **Technical log** (`technical.log`, `logging::TechLog`): startup (with
  version), config warnings, the "TLS is off" warning, accept and TLS
  failures, 500 errors with source location, aborted downloads, throttled
  logins (method, target, client IP), tokens issued / revoked, and LDAP
  diagnostics (refused binds with the server's reason, unreachable server).
  The LDAP reason never reaches the client, which always sees
  `invalid user name or password`.
- **Business log** (`business.log`, `logging::BusinessLog::record(BizEvent)`):
  one event per business action: `tx_created`, `file_added`, `file_removed`,
  `committed`, `received`, `downloaded`, `expired` (retention sweep),
  `forwarded` once the peer confirmed a push (`mark_delivered()`),
  `forward_failed` (`error`, `detail`) when the forwarder gives up on a push
  until a retry or the next start (`record_forward_failure()`), and the
  admin actions `admin_deleted`, `retention_changed` (`days`) and
  `sessions_revoked` (`user`, no `tx`). `GET /admin/log` reads it back with
  `logging::read_business_log()`.
- The retention sweep also writes to the technical log (tag `retention`):
  start/stop, a summary line when a sweep removed something, and a warning
  per failed `expire()`.
- The forwarder (tag `forwarder`): start/stop, how many transactions were
  left from before, one line per delivered transaction (plus how many
  attempts failed before, if any), a warning for a failed attempt with the
  time until the retry, and an error when it gives up. Failed attempts are
  logged for the first one, when the error code changes, and every
  `ForwarderOptions::log_every` (10) attempts, not each one.
- The receiving side of a push (tag `api`): a warning for a bad peer token
  and for every request a peer makes on `/internal/*` that is refused with
  a 4xx (`info` for `conflict`, which is a sender resuming a push).

---

## 10. Client (`ftc`)

[app/cli/](src/app/cli/): [main.cpp](src/app/cli/main.cpp) (global options),
[dispatch.cpp](src/app/cli/dispatch.cpp) (command lookup and argument
parsing), [session.cpp](src/app/cli/session.cpp) (connect, login),
[password.cpp](src/app/cli/password.cpp),
[settings.cpp](src/lib/client/settings.cpp) (config files),
[token_cache.cpp](src/lib/client/token_cache.cpp),
[reply.cpp](src/lib/client/reply.cpp) (JSON replies),
[local_files.cpp](src/lib/client/local_files.cpp) (collecting and hashing files),
[outgoing.cpp](src/lib/client/outgoing.cpp) (create, upload, commit; shared by
`send` and the step-by-step commands) and one file per command group under [commands/](src/app/cli/commands/); plus
the HTTP client [net/http_client.cpp](src/lib/confide/net/http_client.cpp), which the
server's forwarder uses too. A separate executable; it shares only `common`
and `net` with the server.

### 10.1 Global options: config file -> ENV -> command line

`main()` builds `cli::Global` (server, user, ca_file, allow_http) from four
layers of `client::Settings` ([settings.hpp](src/lib/client/settings.hpp)),
lowest priority first. Each layer sets some keys (`std::optional`), and
`overlay(low, high)` replaces the keys `high` sets, with their origin:

```
main()
├── po::command_line_parser -> vm           // -s, -u, --ca-file, --config, --allow-http
├── po::parse_environment   -> env          // FTC_SERVER, FTC_USER, FTC_CA_FILE, FTC_CONFIG
│     (kept apart from vm, so `ftc config` can tell the two apart)
├── file_layer(--config or FTC_CONFIG)
│   ├── set, non-empty -> load_settings_file(path)        // must exist
│   ├── set, empty     -> no file at all                   // used by the integration tests
│   └── unset          -> for path in default_settings_files():
│                           load_settings_file_if_exists(path), overlay in order
│         POSIX:   FTC_SYSTEM_CONFIG (/etc/ftc/ftc.toml, CMake cache var)
│                  $XDG_CONFIG_HOME/ftc/ftc.toml (~/.config if unset or relative)
│         Windows: %PROGRAMDATA%\ftc\ftc.toml, %APPDATA%\ftc\ftc.toml
│     error (unreadable, bad TOML, wrong type) -> "ftc: <file>: ..." exit 2
│     warnings (unknown keys, allow_http, password) -> stderr, key ignored
├── s = overlay(overlay(files, layer(env)), layer(vm))
└── Global: an empty value from any layer = the default
      server  -> none ("no server: ..." when a command needs one)
      user    -> system_user()        // passwd entry of the uid / GetUserNameW
      ca_file -> nullopt = system CAs
      allow_http: command line only; FTC_PASSWORD: env only (password.cpp)
      Global::from (origins) + Global::config_files: for `ftc config`
```

- `parse_settings()` uses toml11 like the server's config parser, but the
  client keeps its own copy: `config-static` would pull in server logging.
  Only top-level `server`, `user` and `ca_file`; a relative `ca_file` is
  resolved against the file's folder.
- `ftc config` ([commands/config.cpp](src/app/cli/commands/config.cpp))
  prints each value with its origin (`--server`, `env FTC_SERVER`, a file
  path, `default`) and the files read; `--get KEY` prints just the value.
  No server access. The Nautilus dialogs use `ftc config --get server/user`.
- Packaging: `confide-client` installs `config/ftc.example.toml` as
  `/etc/ftc/ftc.toml` (0644, deb conffile, rpm `%config(noreplace)`). Not in
  `/etc/confide`, which is `0750 root:confide` for the server.

### 10.2 Connecting

```
main -> run_command() -> Command::run(global, vm)   // kSend, kGet, ...
└── connect(global)                                // every command except login/logout/recent/config
    ├── open_session(global)
    │   ├── server and user required (see 10.1)
    │   ├── ServerUrl::parse(server)               // http[s]://host[:port], port 8080 by default
    │   ├── http:// without --allow-http -> refuse (before any password is asked)
    │   ├── TokenCache::for_server(url, user)
    │   │     $XDG_STATE_HOME/ftc/tokens/<user>@<host>_<port>  (~/.local/state if unset)
    │   └── HttpClient::create(url, {ca_file})            // no io_timeout
    ├── cache.load()
    │     folder 0700 / file 0600; readable or replaceable by others -> refuse
    │     token found -> client.set_token(token)        // "Authorization: Bearer ftu_..."
    │     none        -> login(): read_password()       // FTC_PASSWORD, tty without echo, or stdin
    │                    client.login() = POST /auth/token with Basic
    │                    OPENSSL_cleanse(password); cache.save(token)  (temp file + rename)
    └── if a password can be asked (FTC_PASSWORD or stdin is a tty):
          client.on_expired(relogin = login() again)

HttpClient::<request>
└── with_relogin(attempt)
      attempt(); on `auth` (401) and relogin set -> new token, attempt() once more
```

- `ftc send` = `create_transaction` + `upload_files` + `commit_transaction`
  (outgoing.cpp). `ftc create` / `add` / `commit` run one of them each;
  `ftc rm` is `DELETE /transactions/{id}/files/{path}`. Files are collected
  (`collect_files`) and IDs/paths parsed before `connect()`, so bad input
  fails without a password prompt.
- `ftc login`: always asks for the password and replaces the cached token.
- `ftc logout`: `DELETE /auth/token` with the cached token, then deletes the
  file even if the server could not be told (warns unless the server said
  401, i.e. the token was already gone).
- One TCP/TLS connection per request; no keep-alive state in the client.
- TLS ([http_client.cpp](src/lib/confide/net/http_client.cpp) `create()`,
  [client_impl.hpp](src/lib/confide/net/client/client_impl.hpp)
  `exchange_once()`): one `ssl::context(tls_client)` per `HttpClient` with
  `verify_peer`, loaded from `ca_file` or the system default paths; per
  connection SNI (`SSL_set_tlsext_host_name`) and
  `ssl::host_name_verification(url.host)`. No minimum protocol version or
  cipher list is set: the system OpenSSL policy decides.
