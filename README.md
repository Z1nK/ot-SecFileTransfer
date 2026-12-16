# Secure Transaction-Based File Transfer Service (C++)

`confide` is a C++23 server that sends files between users as **immutable transactions**.
The sender creates a transaction, uploads files into it and commits it. After the commit
nothing in it can change, and the target user can download the files.

- REST API over HTTP or HTTPS (Boost.Beast/Asio, thread pool, streamed bodies in 1 MB chunks)
- SHA-256 for every file, checked on upload and on commit
- Users from the config file, passwords stored as PBKDF2-HMAC-SHA256 hashes, HTTP Basic auth
- Path traversal (`../`, absolute paths) is rejected
- Two logs: `business.log` (who sent what to whom, JSON lines) and `technical.log`

See [Requirements.md](Requirements.md) and [Architecture.md](Architecture.md) for the design,
and [dev_info.md](dev_info.md) for how to add features.

### Status

| Works now | Not done yet |
|-----------|--------------|
| create / upload / delete / commit / list / download over REST | |
| resume of an interrupted upload (FR-15): the server keeps what arrived, `ftc` reconnects and sends only the rest | |
| forwarding to a peer (`bob@siteB`): pushed after commit, retried with backoff while the peer is down, `delivered` once it confirmed | |
| TLS on/off | |
| retention: expired transactions are deleted every `sweep_interval_s` | |
| Basic auth and user tokens (`ftc login`), login throttling, access rules, path checks | |
| business and technical logs, log rotation | |
| `ftc` client: `login`, `logout`, `send`, `inbox`, `outbox`, `show`, `files`, `get`, `retry` | |
| unit tests, a two-server end-to-end test, a benchmark with a memory check | |

## 1. Build

### Requirements

- Linux (tested on Ubuntu 26.04 / WSL2)
- g++ 15 (C++23)
- CMake 3.21+ and Ninja
- [vcpkg](https://github.com/microsoft/vcpkg) with `VCPKG_ROOT` set. It installs `toml11` and `gtest` from [vcpkg.json](vcpkg.json).
- Boost 1.83+ (`json` and `program_options` components, plus header-only Asio/Beast) and OpenSSL, from the system

On Ubuntu:

```bash
sudo apt install g++ cmake ninja-build libboost-all-dev libssl-dev
git clone https://github.com/microsoft/vcpkg.git ~/vcpkg && ~/vcpkg/bootstrap-vcpkg.sh
export VCPKG_ROOT=~/vcpkg        # add to your shell profile
```

### Configure and build

The presets in [CMakePresets.json](CMakePresets.json) set the vcpkg toolchain and Ninja.

```bash
cmake --preset x64-debug-linux           # or x64-release-linux
cmake --build --preset x64-debug-linux
```

Both presets use the same directory `build/`. Binaries go to `build/bin/`:

| Binary | What it is |
|--------|------------|
| `confide-server` | the server |
| `confide-passwd` | prints a password hash for the config |
| `ftc` | command-line client (`ftc --help`) |
| `*_tests` | unit tests (one per module) |
| `example-*` | small examples, not needed to run the server |

To build without tests, add `-DWITH_GOOGLE_TEST=OFF` to the configure command; without the
examples, `-DWITH_EXAMPLES=OFF`.

LDAP login (`auth.provider = "ldap"`, see [server.example.toml](config/server.example.toml)) is
optional: add `-DWITH_LDAP=ON` and install OpenLDAP (`sudo apt install libldap-dev`). A test
directory runs with `docker compose -f docker/docker-compose.yml up -d`; its tests run with
`CONFIDE_LDAP_TEST_URI=ldap://localhost:1389 ctest --test-dir build -R Ldap`.

Optional: `cmake --install build` copies `confide-server` and `confide-passwd` to
`install/bin/`, and `cd build && cpack` makes a `.deb` package. The install also writes the
config to `/etc/confide`; add `-DCONFIDE_CONFIG_DIR=etc/confide` to the configure command to
keep it under `install/` instead.

To build the `.rpm` packages for Rocky/Alma Linux 8 and 9 with Docker only, run
`docker/builders/build-rpm.sh [8|9|all]`. The packages go to `dist/elN/`. See
[Building RPMs with Docker](dev_info.md#building-rpms-with-docker).

### Installing the package

The `confide-server` package (`.deb` or `.rpm`) installs:

| Path | |
|---|---|
| `/usr/bin/confide-server` | the server |
| `/etc/confide/server.toml` | config, a copy of [server.example.toml](config/server.example.toml); kept on upgrade if edited |
| `/usr/lib/systemd/system/confide-server.service` | systemd unit, the same on Ubuntu and RHEL |

It also adds a `confide` system user, which runs the server. `/var/lib/confide` (storage) and
`/var/log/confide` (logs) are created by systemd when the service starts. The service is not
started or enabled on install, because the config has to be edited first:

```bash
sudo editor /etc/confide/server.toml          # instance name, TLS cert/key, peers
# users file next to it, readable by the server only:
sudo install -m 600 -o confide -g confide /dev/null /etc/confide/users
read -rs PW && printf '%s\n' "$PW" | confide-passwd --user alice | sudo tee -a /etc/confide/users
sudo systemctl enable --now confide-server
journalctl -u confide-server                  # startup errors; the rest is in /var/log/confide
```

The TLS key and any other file named in the config must also be readable by the `confide`
user (for secrets: owner `confide`, mode 600). A different `storage.root` or `log.dir` must be made writable with
`sudo systemctl edit confide-server` (`ReadWritePaths=...`).

## 2. Configure

The server reads one TOML file. Start from [config/server.example.toml](config/server.example.toml).
Relative paths in the file are resolved against the directory of the config file.

### Password hashes

Plaintext passwords are not allowed in the config. Make a hash with `confide-passwd`.
It reads the password from the first line of stdin, so the password does not end up
in the shell history or in `ps`:

```bash
read -rs PW && printf '%s\n' "$PW" | build/bin/confide-passwd
# pbkdf2-sha256$600000$...$...
```

`--iterations N` changes the PBKDF2 cost (lower values are only for local tests).

### Users file

Users are kept in a separate file, like `/etc/passwd`: one `name:password_hash` per line.
The config points to it with `auth.users_file`. Blank lines and lines starting with `#` are
ignored. A bad line stops the server from starting, with the file and line number in the
message. Start from [config/users.example](config/users.example).

```
# name:password_hash
alice:pbkdf2-sha256$600000$...$...
bob:pbkdf2-sha256$600000$...$...
```

`confide-passwd --user NAME` prints the whole line, so you can append it directly:

```bash
read -rs PW && printf '%s\n' "$PW" | build/bin/confide-passwd --user alice >> users
chmod 600 users
```

The server warns in the technical log if other users can read the file. Users can also be
put in the main config as `[[user]]` blocks; both sources are merged, and the same name in
both is an error. The file is read once at startup: restart the server after a change.

### Groups file

Groups are optional and kept in a file like `/etc/group`, without the password and GID
fields: one `name:member,member,...` per line. The config points to it with
`auth.groups_file`. Blank lines and `#` comments are ignored, spaces around members are
allowed, and a group may have no members. Start from
[config/groups.example](config/groups.example).

```
# name:member,member,...
devs:alice,bob
ops:carol
```

A group is a receiver like a user: `ftc send --to devs` or, from another server,
`--to devs@siteA`. It is still one transaction with one copy of the files. Every member
sees it in their inbox once it is committed and can download it, and only the sender can
change it. Membership is checked on each request, so a new member also sees older group
transactions and a removed member loses access.

Users and groups share one namespace: a group with a user's name is an error, and so is a
member that is not a configured user. Groups can also be put in the main config as
`[[group]]` blocks (`name`, `members = ["alice", "bob"]`). The file is read once at
startup: restart the server after a change.

### Settings

Only `instance_name`, `[storage].root` and, with TLS on, `tls.cert` / `tls.key` are required.
Everything else has a default. Unknown keys give a warning in the technical log.

| Key | Default | Meaning |
|-----|---------|---------|
| `instance_name` | — | name of this server, `[A-Za-z0-9._-]`; the `siteA` in `bob@siteA` |
| `storage.root` | — | data folder; holds `tmp/`, `transactions/` and (by default) `logs/` |
| `rest.bind` | `0.0.0.0` | listen address: IP (`0.0.0.0`, `::`, `10.1.2.3`) or host name, resolved once at startup |
| `rest.port` | `8080` | listen port |
| `rest.threads` | `0` | worker threads, `0` = number of CPU cores |
| `rest.blocking_threads` | `0` | threads for disk writes/reads and password checks (LDAP), so a slow disk or directory doesn't stall the network threads; about the number of uploads/downloads you expect at once. `0` = 2 × CPU cores, at least 4 |
| `rest.request_timeout_ms` | `30000` | request timeout |
| `rest.max_upload_bytes` | `0` | largest single file a client (or peer) may upload, in bytes; a larger one is refused with 400 before any of it is read. `0` = no limit: any user can then fill the disk |
| `rest.trusted_proxies` | `[]` | reverse proxies (IPs or CIDR blocks, `["10.0.0.5", "fd00::/8"]`) whose `X-Forwarded-For` names the client, for login throttling and logs. Empty = the header is ignored. See [Behind a reverse proxy](#behind-a-reverse-proxy) |
| `tls.enabled` | `true` | HTTPS on/off. `false` sends passwords and files in clear text: local testing only |
| `tls.cert`, `tls.key` | — | PEM certificate and key, required when TLS is on |
| `tls.ca` | system CAs | CA bundle to verify peer servers |
| `auth.users_file` | — | file with one `name:password_hash` per line (see [Users file](#users-file)) |
| `[[user]]` `name`, `password_hash` | — | one block per local user, in addition to `users_file` |
| `auth.groups_file` | — | file with one `name:member,member,...` per line (see [Groups file](#groups-file)) |
| `[[group]]` `name`, `members` | — | one block per group, in addition to `groups_file` |
| `auth.token_ttl_s`, `auth.token_idle_s` | `3600`, `900` | user token lifetime from login, and how long it may go unused |
| `auth.admin_group` | — | members may use the admin API (see [Administration](#administration)); unset = no admin API |
| `auth.admin_token_ttl_s`, `auth.admin_token_idle_s` | user values | the same for admin tokens, e.g. shorter |
| `log.level` | `info` | `trace`, `debug`, `info`, `warn`, `error` |
| `log.dir` | `<storage.root>/logs` | folder for `technical.log` and `business.log` |
| `log.rotate_bytes` | `67108864` | rotate a log at this size, `0` = never |
| `retention.default_days` | `30` | retention when the client does not set one (must be > 0) |
| `retention.max_days` | `365` | upper limit for `retention_days` |
| `retention.sweep_interval_s` | `3600` | how often to look for expired transactions |
| `retention.partial_ttl_h` | `24` | an interrupted upload keeps its bytes for a resume; the sweep deletes them once nothing arrived for this many hours |
| `[[peer]]` `name`, `host`, `port` | port `8080` | another server that transactions can be sent to |
| `[[peer]]` `token` | — | secret this server sends to the peer |
| `[[peer]]` `accept_token` | — | secret the peer must send to us (`Authorization: Bearer ...`) |

Peer tokens are shared secrets you make yourself, two per pair of servers (one per
direction), e.g. with `openssl rand -hex 32`. siteA's `token` for siteB is siteB's
`accept_token` for siteA, and the other way round. The config refuses a token shorter
than 32 characters, one with spaces or control characters, one starting with `ftu_` or
`fta_` (the prefixes of user and admin tokens), and any secret used twice, in the same block or across
peers: the `accept_token` alone tells the server which peer is calling. The server
keeps only their SHA-256 in memory and compares in constant time.

Peers are called over https when `[tls] enabled = true` (the same switch as our own
API) and verified with `tls.ca`, so both servers must use TLS or both not. The peer's
certificate must name `host`. Each pair of servers shares two tokens, one per direction:
siteA's `token` is siteB's `accept_token` for siteA, and the other way round.

After a commit to `bob@siteB`, siteA pushes the transaction to siteB in the
background and marks it `delivered`. If siteB can't be reached, siteA retries after
5 s, 10 s, 20 s ... up to every 10 minutes, and again after a restart. Errors that a
retry can't fix (no user `bob` on siteB, wrong token) are logged in both servers'
`technical.log` and as `forward_failed` in siteA's `business.log`; the transaction
then stays `committed` until `ftc retry ID` or the next start.

Until it is delivered, the sender sees how forwarding goes: `ftc outbox` shows
`pending`, `retrying` or `failed` instead of `committed`, with a line saying why,
and `ftc show ID` has the details (`forwarding.status`, `.attempts`,
`.last_attempt_at`, `.next_attempt_at`, `.error`). The sender is told one of two
reasons only: `unknown_destination` (no such user on that server) or
`forwarding_error` (anything else). What exactly went wrong between the servers
(peer down, wrong token, TLS, ...) is in `technical.log` and `business.log`, for
the administrator:

```
ID                                    STATE      TO                        FILES         BYTES  CREATED               COMMENT
3f2a1b4c-5d6e-4f70-8a9b-0c1d2e3f4a5b  failed     nobody@siteB                  1             6  2026-11-12T10:00:00Z
3f2a1b4c-5d6e-4f70-8a9b-0c1d2e3f4a5b: not delivered: no such user on that server; once fixed: ftc retry 3f2a1b4c-5d6e-4f70-8a9b-0c1d2e3f4a5b
```

`ftc retry ID` asks for another attempt: after `failed` once the cause is
fixed, or to skip the wait while `retrying`. The server tries no sooner than 5 s
after the last failed attempt, however often it is asked.

### Minimal local config

A config for testing on one machine, without TLS:

```toml
instance_name = "siteA"

[storage]
root = "./data"

[rest]
bind = "127.0.0.1"
port = 8080

[tls]
enabled = false

[auth]
users_file = "users"
```

and next to it a `users` file with lines from `confide-passwd --user alice` and
`confide-passwd --user bob`.

### TLS

For a test certificate:

```bash
openssl req -x509 -newkey rsa:2048 -nodes -days 365 -subj "/CN=localhost" \
  -keyout key.pem -out cert.pem
```

```toml
[tls]
enabled = true
cert = "cert.pem"
key = "key.pem"
```

Then call the server with `curl --cacert cert.pem https://localhost:8080/...`.

## 3. Run

```bash
build/bin/confide-server path/to/server.toml
```

The server creates the storage and log folders if they don't exist, writes
`<instance> listening on <addr>:<port> (http|https)` to `technical.log`, and stops cleanly on
`Ctrl+C` (SIGINT) or SIGTERM. Startup errors (bad config, port in use, bad password hash)
are printed to stderr and the exit code is `1`. Transactions are kept on disk and loaded
again after a restart.

## 4. Use the API

User requests carry either HTTP Basic auth (`curl -u user:password`) or a user token
(`Authorization: Bearer ftu_...`) from `POST /auth/token`. Errors come back as
`{"error": "<code>", "detail": "..."}`.

| Method | Path | Purpose |
|--------|------|---------|
| `POST` | `/auth/token` | log in: Basic auth only (a token can't get a new token); answers `{"token": "ftu_...", "user": "alice", "expires_at": "..."}` |
| `DELETE` | `/auth/token` | log out: the Bearer token of the request stops working |
| `POST` | `/transactions` | create; body `{"target_user": "bob", "target_server": "", "retention_days": 30, "comment": "Q3 reports"}` (only `target_user` is required; `comment` is at most 256 characters, no control characters) |
| `GET` | `/transactions?box=in\|out` | my incoming (default) or outgoing transactions |
| `GET` | `/transactions/{id}` | one transaction and its state; a committed one for another server also has `forwarding` (`status` = `pending`/`retrying`/`failed`, `attempts`, times, last `error` = `unknown_destination` or `forwarding_error`) |
| `PUT` | `/transactions/{id}/files/{path}` | upload a file (raw body). Required headers: `X-Checksum-SHA256: <hex>` and `X-Upload-Length: <bytes>` of the whole file. `X-Upload-Offset: N` (default 0) continues an interrupted upload: the body is then the bytes from N to the end |
| `GET` | `/transactions/{id}/uploads/{path}?sha256=<hex>&length=<bytes>` | where to continue an interrupted upload of this content: `{"offset":N}`, `0` if there is nothing to continue |
| `DELETE` | `/transactions/{id}/files/{path}` | remove a file (only while `open`) |
| `POST` | `/transactions/{id}/commit` | lock the transaction |
| `DELETE` | `/transactions/{id}` | delete my own transaction with its files, only while `open` (409 once committed) |
| `POST` | `/transactions/{id}/retry` | forward my committed transaction to its target server again, at least 5 s after the last failed attempt (409 if it is local or already delivered) |
| `GET` | `/transactions/{id}/files` | list files with size and sha256 |
| `GET` | `/transactions/{id}/files/{path}` | download a file; the response has `X-Checksum-SHA256` |
| `POST`/`PUT` | `/internal/transactions/...` | server-to-server, peer Bearer token only |

| HTTP status | Error code | When |
|-------------|------------|------|
| 400 | `validation` | bad JSON, bad id, bad path (`..`, absolute) |
| 401 | `auth` | wrong or missing credentials |
| 403 | `forbidden` | not your transaction; admin route called by a user who is not in `auth.admin_group` |
| 404 | `notfound` | no such transaction or file |
| 409 | `conflict` | change to a committed transaction |
| 409 | `resume_conflict` | the file is being uploaded right now, or `X-Upload-Offset` is not where the stored bytes end: ask for the offset again and retry |
| 422 | `integrity` / `unknown_destination` | checksum mismatch / unknown target user or server |
| 429 | `throttled` | too many wrong passwords for this user or from this address; wait and retry |

Tokens live `auth.token_ttl_s` (default 3600) from login and are dropped after
`auth.token_idle_s` (default 900) without use. They are kept in memory only, so a server
restart logs everybody out. After 5 wrong passwords for one user from one address (20
from one address, 50 for one user), the server stops checking passwords for that key
for 30 s, doubling up to 15 min; with LDAP this keeps the server from being used to run
accounts into the directory's own lockout.

### Behind a reverse proxy

Behind a proxy every request comes from the proxy's address, so the per-address limit
above (20 wrong passwords) would block all users at once. List the proxy in
`rest.trusted_proxies` and have it set `X-Forwarded-For` (nginx:
`proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;`). The header is read
only on connections from a listed proxy. Its entries are taken right to left, skipping
listed proxies, and the first other address is the client. Entries further left were
written by the client and are ignored. A listed proxy that sends no header (health
check) counts as the client itself; the server logs this once. Only list proxies you
run, and make the server's port reachable through them only.

### Full flow with curl

alice sends a file to bob on the same server:

```bash
U=http://127.0.0.1:8080

# 1. alice creates a transaction for bob
curl -u alice:alice-pw -X POST $U/transactions -d '{"target_user":"bob"}'
# {"id":"b3c18f72-...","state":"open",...}
ID=b3c18f72-...

# 2. alice uploads files; the path after /files/ is kept as the file's folder path
curl -u alice:alice-pw -X PUT \
  -H "X-Checksum-SHA256: $(sha256sum a.txt | cut -d' ' -f1)" \
  -H "X-Upload-Length: $(stat -c %s a.txt)" \
  --data-binary @a.txt $U/transactions/$ID/files/report/a.txt

# 3. alice commits
curl -u alice:alice-pw -X POST $U/transactions/$ID/commit
# {"id":"...","state":"committed",...}

# 4. bob lists incoming transactions and their files
curl -u bob:bob-pw "$U/transactions?box=in"
curl -u bob:bob-pw $U/transactions/$ID/files

# 5. bob downloads
curl -u bob:bob-pw -o a.txt $U/transactions/$ID/files/report/a.txt
```

Use `--data-binary` (not `-d`) for uploads, so curl does not change the file.

### Same flow with ftc

`ftc send` does steps 1–3 in one command: it creates the transaction, uploads every file
with its SHA-256 and commits. `ftc get` downloads all files of a transaction and checks
each SHA-256 before it keeps the file.

The server comes from `-s` / `FTC_SERVER`, the user from `-u` / `FTC_USER`, or from a
config file (see [Client configuration](#client-configuration) below). The first
command (or `ftc login`) asks for the password on the terminal without echo, trades it
for a token and saves the token in
`$XDG_STATE_HOME/ftc/tokens/<user>@<host>_<port>` (default `~/.local/state/...`, folder
0700, file 0600; ftc refuses a token file that other users can read). Later commands send
only the token. When it expires, ftc asks for the password again; in a script (stdin not a
terminal) it fails and tells you to run `ftc login`. `ftc logout` ends the session on the
server and deletes the file. `FTC_PASSWORD` still works instead of typing (development
only: other processes of the same user can read the environment).

ftc refuses a plain `http://` server, since the password and token would travel
unencrypted. For local testing against a server with `[tls] enabled = false`, add
`--allow-http`, as below.

```bash
export FTC_SERVER=http://127.0.0.1:8080

# 0. log in once; the token is used by the next commands
build/bin/ftc --allow-http -u alice login
# password for alice:
# logged in as alice until 2026-10-13T21:00:00Z

# 1-3. alice sends the folder report/ (holds a.txt) to bob; a folder keeps its
#      name, so the file arrives as report/a.txt
build/bin/ftc --allow-http -u alice send --to bob report/
# created b3c18f72-... for bob
#   report/a.txt
# committed b3c18f72-... (1 files)
ID=b3c18f72-...

# 4. bob lists incoming transactions and their files (asks bob's password once)
build/bin/ftc --allow-http -u bob inbox
build/bin/ftc --allow-http -u bob show $ID
build/bin/ftc --allow-http -u bob files $ID

# 5. bob downloads into ./downloads (creates ./downloads/report/a.txt)
build/bin/ftc --allow-http -u bob get $ID downloads
```

The same transaction can be built step by step instead of with `send`; it stays `open`
(listed in `ftc outbox`, not yet visible to the receiver) until `commit`:

```bash
build/bin/ftc --allow-http -u alice create --to bob --comment "Q3 reports"
# created b3c18f72-... for bob
ID=b3c18f72-...
build/bin/ftc --allow-http -u alice add $ID report/      # uploads report/a.txt, report/b.txt
build/bin/ftc --allow-http -u alice add $ID notes.txt    # uploads notes.txt
build/bin/ftc --allow-http -u alice rm $ID report/b.txt  # path as in 'ftc files', not a local path
build/bin/ftc --allow-http -u alice files $ID
build/bin/ftc --allow-http -u alice commit $ID
# committed b3c18f72-... (2 files, 1234 bytes)
```

Notes:

- `--to bob@siteB` sends to a user on another server, `--retention DAYS` sets `retention_days`.
- `--comment "Q3 reports"` (`-m`) attaches a short note, shown in the COMMENT column of `inbox`/`outbox`.
- `ftc outbox` lists the transactions you sent. One on its way to another server shows
  `pending`, `retrying` or `failed` as its state until it is `delivered`.
- `ftc retry ID` tries again shortly to forward a transaction you sent to another server.
- `get` does not overwrite existing files unless you add `--force`.
- If the connection breaks, `send`, `add` and `commit` try again, up to `--retries N` times in a
  row (default 5, waiting 2 s, 4 s, 8 s, ... up to 30 s). An upload continues where it
  stopped: only the rest of the file is sent. A connection where nothing moves for 2 minutes
  counts as broken.
- If `send` gives up, it prints the id of the transaction it left `open`; finish it with
  `ftc add ID PATH...` (files already there are skipped, a cut-off file is continued) and
  `ftc commit ID`, or remove it with `ftc delete ID`.
- `ftc delete ID` deletes a transaction you created, with its files, while it is still `open`;
  after `commit` it fails with `conflict` (only an admin can delete it then).
- `add` replaces a file already in the transaction under the same path. `add` and `rm` only
  work while the transaction is `open`; after `commit` they fail with `conflict`.
- With TLS, use an `https://` URL and `--ca-file cert.pem` (or `FTC_CA_FILE`) for a self-signed certificate.

### Client configuration

ftc takes the server, the user and the CA bundle from the first of these that has the setting:

| Priority | Source | Server | User | CA bundle |
|---|---|---|---|---|
| 1 | command line | `-s URL` | `-u NAME` | `--ca-file PATH` |
| 2 | environment | `FTC_SERVER` | `FTC_USER` | `FTC_CA_FILE` |
| 3 | user config | `server` | `user` | `ca_file` in `~/.config/ftc/ftc.toml` (`$XDG_CONFIG_HOME/ftc/ftc.toml`) |
| 4 | system config | `server` | `user` | `ca_file` in `/etc/ftc/ftc.toml` |
| — | default | none | your OS login name | system CAs |

Every config file is optional, and each one may set only some of the keys:

```toml
# /etc/ftc/ftc.toml, installed (all commented out) by the confide-client package
server = "https://ftc.example.org:8443"
ca_file = "/etc/ftc/ca.pem"     # a relative path is relative to this file's folder
```

- An empty value at a higher level (`FTC_CA_FILE=`, `ca_file = ""`) brings back the default.
- `--config PATH` / `FTC_CONFIG=PATH` reads only that file instead of the user and system files
  (it must exist); `FTC_CONFIG=` reads none.
- A file that can't be read or isn't valid TOML stops ftc (exit code 2) with a message naming the
  file. Unknown keys are ignored with a warning.
- The password is never read from a file. `--allow-http` is command line only, so a config
  file can't quietly turn off TLS.
- `ftc config` shows the values in use and where each comes from; `ftc config --get server`
  prints one value, for scripts.
- On Windows the files are `%PROGRAMDATA%\ftc\ftc.toml` and `%APPDATA%\ftc\ftc.toml`.
- The package keeps `/etc/ftc/ftc.toml` on upgrade once you edit it (a deb conffile,
  `%config(noreplace)` in the rpm).

### Administration

Set `auth.admin_group` to a group: its members are the admins of this server. With
`provider = "local"` it must be a group of the groups file or a `[[group]]` block; with
LDAP it is a group in `group_base_dn`, so anyone who can change that group in the
directory can make admins here. Without `admin_group` the `/admin/...` routes don't
exist (404).

```toml
[auth]
groups_file = "groups"     # holds e.g.  admins:root
admin_group = "admins"
admin_token_ttl_s = 900    # optional; admin tokens default to the user token times
```

Admins see the metadata of every transaction (sender, target, state, sizes, file names
and checksums) but never file contents. Changes are written to the business log with
the admin as `actor`. The admin group is not a recipient: `ftc send --to admins` is
refused.

The admin API has its own token, from `POST /admin/token` (`fta_...`). It is accepted on
`/admin/...` only, and user tokens are not accepted there, so `ftc login` alone never
gives admin rights. Group membership is checked on every request: someone removed from
the group loses admin rights at once (with LDAP, after `ldap.cache_ttl_s`), even with
a valid admin token.

| Method | Path | Purpose |
|--------|------|---------|
| `POST` | `/admin/token` | admin log in, Basic auth only; same answer as `/auth/token` |
| `DELETE` | `/admin/token` | admin log out |
| `GET` | `/admin/transactions?user=&state=&from=&to=` | all transactions; `user` matches sender or target, `from`/`to` (ISO 8601) bound the creation time |
| `GET` | `/admin/transactions/{id}` | one transaction with its file list |
| `DELETE` | `/admin/transactions/{id}` | delete it with its files, in any state |
| `PUT` | `/admin/transactions/{id}/retention` | body `{"days": N}`: expires N days after creation (1..`retention.max_days`) |
| `GET` | `/admin/status` | version, uptime, peers, transactions per state, forward queue, sessions |
| `GET` | `/admin/sessions` | live sessions: user, scope (`user`/`admin`), login, last use, expiry |
| `DELETE` | `/admin/sessions/{user}` | end every session of a user |
| `GET` | `/admin/log?from=&to=&limit=` | business log lines with `from <= ts < to` (no `to`: up to now, inclusive), oldest first, at most `limit` (default 1000, max 10000), as `application/x-ndjson` |

The same with ftc:

```sh
ftc -u root admin login                      # asks root's password, saves the admin token
ftc -u root admin status
ftc -u root admin list --who bob --state committed --from 7d
ftc -u root admin show ID
ftc -u root admin retention ID 60
ftc -u root admin delete ID                  # asks first; --yes in scripts
ftc -u root admin sessions
ftc -u root admin kick bob                   # bob must log in again
ftc -u root admin log --from 2026-10-01 --to 2026-10-02
ftc -u root admin log --from 2h --limit 50
ftc -u root admin logout
```

Times are `YYYY-MM-DD`, `YYYY-MM-DDTHH:MM:SSZ` (UTC), `now`, or an age such as `30m`,
`2h`, `7d`, `1w`. The log query reads `business.log` and the one rotated file
`business.log.1`; older lines are gone once the log has rotated twice.

## 5. Check

### Tests

```bash
ctest --preset x64-debug-linux              # unit and end-to-end tests
ctest --preset x64-debug-linux -L integration   # only the end-to-end test
```

or one module: `build/bin/transaction_tests`, `build/bin/api_tests`, and so on
(all GoogleTest, so `--gtest_filter=...` works).

The end-to-end test [tests/integration/two_sites.sh](tests/integration/two_sites.sh)
starts two servers with TLS on this machine and runs `ftc` against them: a local
transfer, a transfer forwarded from siteA to siteB, the immutability and unknown
destination checks, and a transfer that waits while siteB is down. It needs
`openssl` and `curl`, and keeps its folder with the logs if it fails:

```bash
tests/integration/two_sites.sh build/bin
```

[tests/integration/ldap_admin.sh](tests/integration/ldap_admin.sh) tests the admin
interface with LDAP users against the directory of `docker/docker-compose.yml`: admin
rights from the LDAP group `admins`, refusals for other users, and group changes in
LDAP taking effect on running sessions (through `docker exec` into the container,
`LDAP_CONTAINER`, default `ldap-test`; skipped without docker access). It puts the
group back as the seed has it, also after a failure. Without `CONFIDE_LDAP_TEST_URI`
it is reported as skipped:

```bash
docker compose -f docker/docker-compose.yml up -d
CONFIDE_LDAP_TEST_URI=ldap://localhost:1389 ctest --preset x64-debug-linux -L ldap
CONFIDE_LDAP_TEST_URI=ldap://localhost:1389 tests/integration/ldap_admin.sh build/bin
```

### Benchmark and memory

[tests/bench/bench.sh](tests/bench/bench.sh) sends 1000 small files and one large
file (2 GiB by default) through two servers with TLS, forwarding the large one, and
prints times, throughput and the peak memory of both servers and `ftc`. It fails if a
download differs from what was sent, or if a process peaks above 100 MiB (NFR-4).
Use a Release build, and a `TMPDIR` with four times the file size free:

```bash
TMPDIR=/var/tmp tests/bench/bench.sh build/bin            # 2048 MiB, 1000 files
tests/bench/bench.sh build/bin 256 200                    # quicker
```

### Manual checks

With the server running and the flow above done, these should hold:

| Check | Command | Expected |
|-------|---------|----------|
| committed is immutable | `curl -u alice:alice-pw -X PUT -H "X-Checksum-SHA256: $(sha256sum a.txt \| cut -d' ' -f1)" -H "X-Upload-Length: $(stat -c %s a.txt)" --data-binary @a.txt $U/transactions/$ID/files/b.txt` | `409` `conflict` |
| wrong password | `curl -u bob:wrong $U/transactions` | `401` `auth` |
| path traversal | `curl -u alice:alice-pw -X PUT --data-binary @a.txt "$U/transactions/$ID/files/..%2Fx"` | `400` `validation` |
| missing headers | upload without `X-Checksum-SHA256` or `X-Upload-Length` | `400` `validation` |
| bad checksum | upload with `-H "X-Checksum-SHA256: 0000...0000"` (64 zeros) | `422` `integrity` |
| other user's transaction | a third user requests `$U/transactions/$ID` | `404` (the server does not reveal that it exists) |
| downloaded file is intact | `sha256sum a.txt` | same as `X-Checksum-SHA256` from the download |

### What is on disk

```
<storage.root>/
├── tmp/                         # meta.json/manifest.json being written, cleaned on restart
├── transactions/<id>/
│   ├── meta.json                # sender, target, state, times
│   ├── manifest.json            # after commit: files, sizes, sha256
│   ├── files/<relative/path>    # the files
│   └── partial/                 # uploads not finished yet; kept across restarts,
│                                # deleted on commit or after retention.partial_ttl_h
└── logs/
    ├── business.log             # tx_created, file_added, committed, downloaded, ...
    └── technical.log
```

`business.log` after the flow above:

```json
{"v":1,"ts":"...","event":"tx_created","tx":"b3c18f72-...","actor":"alice","from":"alice","to":"bob"}
{"v":1,"ts":"...","event":"file_added","tx":"b3c18f72-...","actor":"alice","from":"alice","to":"bob","file":"report/a.txt","size":6,"sha256":"5891b5..."}
{"v":1,"ts":"...","event":"committed","tx":"b3c18f72-...","actor":"alice","from":"alice","to":"bob","files":1,"bytes":6}
{"v":1,"ts":"...","event":"downloaded","tx":"b3c18f72-...","actor":"bob","from":"alice","to":"bob","file":"report/a.txt","size":6,"sha256":"5891b5..."}
```

## Project layout

```
src/app/main/      confide-server entry point
src/app/passwd/    confide-passwd
src/app/cli/       ftc
src/lib/confide/   common, config, logging, storage, auth, transaction, retention,
                   net (HTTP client, shared by ftc and forwarder), api, forwarder
src/lib/client/    client library for the front ends (ftc, future GUI): token
                   cache, local files, JSON replies, outgoing transactions
tests/unit/        GoogleTest unit tests, one folder per module
tests/integration/ end-to-end test with two servers
tests/bench/       benchmark and memory check
config/            example server config
```
