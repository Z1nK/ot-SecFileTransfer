# Its own user: a compromised edge must not reach the server's secrets. No
# home and nothing writable: the edge keeps nothing on disk.
getent group confide-edge >/dev/null || groupadd --system confide-edge
getent passwd confide-edge >/dev/null || useradd --system --gid confide-edge \
  --home-dir /nonexistent --no-create-home --shell /sbin/nologin \
  --comment "Confide edge relay" confide-edge
exit 0
