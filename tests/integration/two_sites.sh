#!/usr/bin/env bash
# End-to-end test (NFR-9, Definition of Done 2-3): two confide-server
# instances on this machine with TLS, driven by ftc.
#
#   1. alice@siteA sends a folder to carol on the same server; carol gets it.
#   2. alice@siteA sends a folder to bob@siteB; the forwarder pushes it,
#      it turns `delivered` on siteA and bob gets the same bytes on siteB.
#   3. A committed transaction rejects new files.
#   4. Unknown destinations are refused up front.
#   5. With siteB down, a transaction waits `committed`, its sender sees
#      `retrying` and why, and `ftc retry` delivers it once siteB is back.
#   5b. A push siteB refuses (unknown user) shows `failed` to the sender, is
#      in both servers' logs, and is tried again on `ftc retry`.
#   6. Step by step: create, add, rm, commit.
#   6b. An upload cut off part-way keeps its bytes; `ftc add` continues it.
#   7. Admin: root (group "admins" on siteA) lists, changes retention, reads
#      the business log, ends sessions and deletes; others are refused.
#   8. ftc settings from a config file, overridden by FTC_SERVER and -s;
#      a broken file stops ftc.
#
#   two_sites.sh <bin folder> [work folder]
#
# The work folder is deleted on success and kept (with logs) on failure.

set -euo pipefail

BIN=$(cd "${1:?usage: $0 <bin folder> [work folder]}" && pwd)
WORK=${2:-$(mktemp -d "${TMPDIR:-/tmp}/confide-it.XXXXXX")}
mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)
source "$(dirname "$0")/lib.sh"

ok=false
finish() {
  stop_all
  if $ok; then
    rm -rf "$WORK"
  else
    dump_logs
    log "work folder kept: $WORK"
  fi
}
trap finish EXIT

make_cert
site_init siteA alice carol root
site_init siteB bob
SITE_ADMINS[siteA]=root
site_config siteA siteB
site_config siteB siteA
site_start siteA
site_start siteB
log "siteA on ${SITE_PORT[siteA]}, siteB on ${SITE_PORT[siteB]}"

# A folder with nesting, an empty file, odd names and a few MB of random data.
src=$WORK/src/report
mkdir -p "$src/sub/deeper"
echo "hello" >"$src/a.txt"
: >"$src/empty.bin"
echo "spaces and #" >"$src/sub/my file #1.txt"
head -c $((5 * 1024 * 1024)) /dev/urandom >"$src/sub/deeper/random.bin"

# --- 1. Local transfer -------------------------------------------------------
log "1. alice -> carol@siteA"
id=$(ftc_as alice siteA send --to carol --comment "local" "$src" | sent_id)
[[ -n $id ]] || die "no transaction id from ftc send"
[[ $(show_field alice siteA "$id" state) == committed ]] || die "local transaction not committed"
local_id=$id
ftc_as carol siteA inbox | grep -q "$id" || die "carol's inbox misses $id"
ftc_as carol siteA get "$id" "$WORK/carol" >/dev/null
diff -r "$WORK/src/report" "$WORK/carol/report" || die "carol's copy differs"

# --- 2. Forwarded transfer ---------------------------------------------------
log "2. alice -> bob@siteB"
id=$(ftc_as alice siteA send --to bob@siteB --comment "remote" "$src" | sent_id)
[[ -n $id ]] || die "no transaction id from ftc send"
is_delivered() { [[ $(show_field alice siteA "$1" state) == delivered ]]; }
wait_for 30 is_delivered "$id" || die "$id not delivered to siteB"
ftc_as bob siteB inbox | grep -q "$id" || die "bob's inbox misses $id"
[[ $(show_field bob siteB "$id" sender) == alice ]] || die "wrong sender on siteB"
[[ $(show_field bob siteB "$id" comment) == remote ]] || die "comment lost on the way"
ftc_as bob siteB get "$id" "$WORK/bob" >/dev/null
diff -r "$WORK/src/report" "$WORK/bob/report" || die "bob's copy differs"
grep -q '"event":"forwarded"' "$WORK/siteA/logs/business.log" || die "no forwarded event on siteA"
grep -q '"event":"received"' "$WORK/siteB/logs/business.log" || die "no received event on siteB"

# --- 3. Committed is immutable -----------------------------------------------
log "3. commit makes a transaction immutable"
token=$(cat "$WORK"/ftc-state/ftc/tokens/alice@localhost_"${SITE_PORT[siteA]}")
code=$(curl -s -o /dev/null -w '%{http_code}' --cacert "$WORK/cert.pem" \
  -H "Authorization: Bearer $token" -X PUT --data-binary "late" \
  -H "X-Checksum-SHA256: $(printf late | sha256sum | cut -d' ' -f1)" -H "X-Upload-Length: 4" \
  "https://localhost:${SITE_PORT[siteA]}/transactions/$id/files/late.txt")
[[ $code == 409 ]] || die "upload into a committed transaction gave HTTP $code, want 409"

# --- 4. Unknown destinations -------------------------------------------------
log "4. unknown destinations are refused"
if ftc_as alice siteA send --to nobody "$src/a.txt" 2>"$WORK/err.txt"; then
  die "send to an unknown user succeeded"
fi
grep -q unknown_destination "$WORK/err.txt" || die "unexpected error: $(cat "$WORK/err.txt")"
if ftc_as alice siteA send --to bob@siteZ "$src/a.txt" 2>"$WORK/err.txt"; then
  die "send to an unknown server succeeded"
fi
grep -q unknown_destination "$WORK/err.txt" || die "unexpected error: $(cat "$WORK/err.txt")"

# Only the sends that worked are remembered, most recent first.
recent=$(ftc_as alice siteA recent | paste -sd ' ')
[[ $recent == "bob@siteB carol" ]] || die "ftc recent gave '$recent', want 'bob@siteB carol'"

# --- 5. Peer down, then back -------------------------------------------------
log "5. siteB down: transaction waits, then is delivered"
site_stop siteB
id=$(ftc_as alice siteA send --to bob@siteB "$src/a.txt" | sent_id)
is_retrying() { [[ $(show_field alice siteA "$1" forwarding.status) == retrying ]]; }
wait_for 10 is_retrying "$id" || die "$id should show 'retrying' while siteB is down"
[[ $(show_field alice siteA "$id" state) == committed ]] || die "$id should wait while siteB is down"
# The sender is told that forwarding failed, not what is wrong between the servers.
[[ $(show_field alice siteA "$id" forwarding.error) == forwarding_error ]] || die "$id: wrong error"
[[ -z $(show_field alice siteA "$id" forwarding.detail) ]] || die "$id: error detail shown to the sender"
ftc_as alice siteA outbox >"$WORK/outbox.txt"
grep -q "^$id  retrying " "$WORK/outbox.txt" || die "outbox does not show $id as retrying"
grep -q "^$id: forwarding error" "$WORK/outbox.txt" || die "outbox does not say why"
if grep -Eqi "connect|refused|127\.0\.0\.1|unavailable" "$WORK/outbox.txt"; then
  die "outbox shows the technical error to the sender"
fi
grep -q "\[unavailable\]" "$WORK/siteA/logs/technical.log" || die "technical error not in siteA's log"
site_start siteB
# Without the retry, the next attempt comes 5 s after the first.
ftc_as alice siteA retry "$id" | grep -q "^retrying $id" || die "ftc retry failed"
wait_for 40 is_delivered "$id" || die "$id not delivered after siteB came back"
[[ -z $(show_field alice siteA "$id" forwarding.status) ]] || die "$id delivered but still shows a status"
ftc_as bob siteB get "$id" "$WORK/bob2" >/dev/null
diff "$src/a.txt" "$WORK/bob2/a.txt" || die "late copy differs"

# --- 5b. Refused by the peer, then retried ---------------------------------
log "5b. unknown user on siteB: failed, shown to the sender, retried"
id=$(ftc_as alice siteA send --to nobody@siteB "$src/a.txt" | sent_id)
is_failed() { [[ $(show_field alice siteA "$1" forwarding.status) == failed ]]; }
wait_for 10 is_failed "$id" || die "$id should show 'failed'"
[[ $(show_field alice siteA "$id" forwarding.error) == unknown_destination ]] || die "$id: wrong error"
ftc_as alice siteA outbox >"$WORK/outbox.txt"
grep -q "^$id  failed " "$WORK/outbox.txt" || die "outbox does not show $id as failed"
grep -q "^$id: not delivered: no such user on that server; once fixed: ftc retry $id" "$WORK/outbox.txt" \
  || die "outbox does not say why $id failed"
grep -q "\"event\":\"forward_failed\",\"tx\":\"$id\"" "$WORK/siteA/logs/business.log" \
  || die "no forward_failed for $id in siteA's business log"
grep -q "from peer siteA: unknown_destination" "$WORK/siteB/logs/technical.log" \
  || die "siteB did not log the refused push"
ftc_as alice siteA retry "$id" >/dev/null || die "ftc retry $id failed"
two_attempts() { [[ $(show_field alice siteA "$1" forwarding.attempts) == 2 ]] && is_failed "$1"; }
# Not at once: the server waits 5 s after the failed attempt.
wait_for 20 two_attempts "$id" || die "$id was not tried again"
# Only what waits to be forwarded can be retried.
if ftc_as alice siteA retry "$local_id" 2>"$WORK/err.txt"; then
  die "retry of a local transaction succeeded"
fi
grep -q conflict "$WORK/err.txt" || die "unexpected error: $(cat "$WORK/err.txt")"

# --- 6. Step by step: create, add, rm, commit ------------------------------
log "6. alice -> carol@siteA step by step"
id=$(ftc_as alice siteA create --to carol --comment "steps" | sent_id)
[[ -n $id ]] || die "no transaction id from ftc create"
[[ $(show_field alice siteA "$id" state) == open ]] || die "$id should be open after create"
ftc_as alice siteA outbox | grep -q "$id" || die "alice's outbox misses open $id"
ftc_as carol siteA inbox | grep -q "$id" && die "carol sees $id before commit"
ftc_as alice siteA add "$id" "$src" >/dev/null
ftc_as alice siteA add "$id" "$src/a.txt" >/dev/null  # sent as a.txt, next to report/
ftc_as alice siteA files "$id" | grep -q ' a.txt$' || die "a.txt not added to $id"
ftc_as alice siteA rm "$id" a.txt >/dev/null
ftc_as alice siteA files "$id" | grep -q ' a.txt$' && die "a.txt still in $id after rm"
if ftc_as alice siteA rm "$id" a.txt 2>"$WORK/err.txt"; then
  die "rm of a missing file succeeded"
fi
grep -q notfound "$WORK/err.txt" || die "unexpected error: $(cat "$WORK/err.txt")"
ftc_as alice siteA commit "$id" | grep -q "^committed $id" || die "commit of $id failed"
# Committed: the sender can no longer delete it.
if ftc_as alice siteA delete "$id" 2>"$WORK/err.txt"; then
  die "delete of committed $id succeeded"
fi
grep -q conflict "$WORK/err.txt" || die "unexpected error: $(cat "$WORK/err.txt")"

# An open one: only its sender deletes it, and then it is gone.
open_id=$(ftc_as alice siteA create --to carol | sent_id)
ftc_as alice siteA add "$open_id" "$src/a.txt" >/dev/null
if ftc_as carol siteA delete "$open_id" 2>"$WORK/err.txt"; then
  die "carol deleted alice's open $open_id"
fi
grep -q notfound "$WORK/err.txt" || die "unexpected error: $(cat "$WORK/err.txt")"
ftc_as alice siteA delete "$open_id" | grep -q "^deleted $open_id" || die "delete of $open_id failed"
ftc_as alice siteA outbox | grep -q "$open_id" && die "deleted $open_id still in alice's outbox"
[[ ! -e $WORK/siteA/data/transactions/$open_id ]] || die "files of $open_id still on disk"
[[ $(show_field alice siteA "$id" state) == committed ]] || die "$id not committed"
if ftc_as alice siteA add "$id" "$src/a.txt" 2>"$WORK/err.txt"; then
  die "add into a committed transaction succeeded"
fi
grep -q conflict "$WORK/err.txt" || die "unexpected error: $(cat "$WORK/err.txt")"
ftc_as carol siteA get "$id" "$WORK/carol-steps" >/dev/null
diff -r "$WORK/src/report" "$WORK/carol-steps/report" || die "carol's step-by-step copy differs"
[[ ! -e $WORK/carol-steps/a.txt ]] || die "removed a.txt was delivered"

# --- 6b. Resume of an interrupted upload (FR-15) ------------------------------
log "6b. an upload cut off part-way is continued by ftc add"
big=$WORK/big.bin
head -c $((8 * 1024 * 1024)) /dev/urandom >"$big"
big_sha=$(sha256sum "$big" | cut -d' ' -f1)
big_len=$(stat -c %s "$big")
big_id=$(ftc_as alice siteA create --to carol | sent_id)
site_a="https://localhost:${SITE_PORT[siteA]}"
# At 1 MB/s for 3 s, curl gives up part of the way: the server keeps the
# 1 MiB chunks it received whole.
curl -s -o /dev/null --cacert "$WORK/cert.pem" -H "Authorization: Bearer $token" \
  -H "X-Checksum-SHA256: $big_sha" -H "X-Upload-Length: $big_len" \
  -H "Expect:" --limit-rate 1M --max-time 3 -T "$big" "$site_a/transactions/$big_id/files/big.bin" || true
offset_of_big() {
  curl -s --cacert "$WORK/cert.pem" -H "Authorization: Bearer $token" \
    "$site_a/transactions/$big_id/uploads/big.bin?sha256=$big_sha&length=$big_len" |
    sed -n 's/.*"offset":\([0-9]*\).*/\1/p'
}
# 409 while the server has not seen the connection end yet.
has_partial() { local o; o=$(offset_of_big); [[ -n $o ]] && ((o > 0 && o < big_len)); }
wait_for 10 has_partial || die "no partial upload kept for $big_id"
kept=$(offset_of_big)
ftc_as alice siteA add "$big_id" "$big" >/dev/null
grep -q "$big_id big.bin: resuming at byte $kept of $big_len" "$WORK/siteA/logs/technical.log" \
  || die "ftc add did not continue at byte $kept"
ftc_as alice siteA commit "$big_id" >/dev/null
[[ ! -e $WORK/siteA/data/transactions/$big_id/partial ]] || die "partial files of $big_id left after commit"
ftc_as carol siteA get "$big_id" "$WORK/carol-big" >/dev/null
cmp "$big" "$WORK/carol-big/big.bin" || die "resumed copy differs"

# --- 7. Admin ------------------------------------------------------------------
log "7. admin interface on siteA"
ftc_as root siteA admin login | grep -q "admin session for root" || die "admin login failed"
ftc_as root siteA admin list | grep -q "$id" || die "admin list misses $id"
ftc_as root siteA admin list --who carol --state committed | grep -q "$id" \
  || die "admin list filter misses $id"
ftc_as root siteA admin show "$id" | grep -q "a.txt\|random.bin" || die "admin show has no files"
ftc_as root siteA admin retention "$id" 5 | grep -q "now expires at" || die "retention change failed"
ftc_as root siteA admin status | grep -q "instance *siteA" || die "admin status lacks the instance"
# To a file first: grep -q would stop reading early and fail ftc with SIGPIPE.
ftc_as root siteA admin log --from 1h >"$WORK/admin-log.txt"
grep -q '"event":"tx_created"' "$WORK/admin-log.txt" || die "admin log has no tx_created"

# Not an admin: 403, with or without a user token.
if ftc_as carol siteA admin list 2>"$WORK/err.txt"; then
  die "carol used the admin API"
fi
grep -q forbidden "$WORK/err.txt" || die "unexpected error: $(cat "$WORK/err.txt")"
ftc_as root siteA login >/dev/null  # root's user token, next to the admin token
token=$(cat "$WORK"/ftc-state/ftc/tokens/root@localhost_"${SITE_PORT[siteA]}")
code=$(curl -s -o /dev/null -w '%{http_code}' --cacert "$WORK/cert.pem" \
  -H "Authorization: Bearer $token" "https://localhost:${SITE_PORT[siteA]}/admin/status")
[[ $code == 401 ]] || die "a user token on /admin gave HTTP $code, want 401"

# The admin group is no recipient.
if ftc_as alice siteA send --to admins "$src/a.txt" 2>"$WORK/err.txt"; then
  die "send to the admin group succeeded"
fi
grep -q unknown_destination "$WORK/err.txt" || die "unexpected error: $(cat "$WORK/err.txt")"

ftc_as root siteA admin sessions | grep -q "^carol " || die "carol has no session to end"
ftc_as root siteA admin kick carol | grep -q "ended [1-9]" || die "kick ended no session"
ftc_as root siteA admin sessions | grep -q "^carol " && die "carol still has a session"

ftc_as root siteA admin delete "$id" --yes | grep -q "deleted $id" || die "admin delete failed"
ftc_as root siteA admin list | grep -q "$id" && die "$id still listed after delete"
for ev in retention_changed sessions_revoked admin_deleted; do
  grep -q "\"event\":\"$ev\".*\"actor\":\"root\"" "$WORK/siteA/logs/business.log" \
    || die "no $ev by root in the business log"
done
# The admin API does not exist where no admin group is configured.
code=$(curl -s -o /dev/null -w '%{http_code}' --cacert "$WORK/cert.pem" \
  -u bob:pw-bob "https://localhost:${SITE_PORT[siteB]}/admin/status")
[[ $code == 404 ]] || die "/admin on siteB gave HTTP $code, want 404"
ftc_as root siteA admin logout | grep -q "admin session ended" || die "admin logout failed"

# --- 8. Config file ----------------------------------------------------------
# Server, user and CA from the file alone (ca_file relative to it); then a
# wrong server in the file, which FTC_SERVER and -s override, in that order.
cfg=$WORK/ftc.toml
good=https://localhost:${SITE_PORT[siteA]}
bad=https://localhost:1
printf 'server = "%s"\nuser = "alice"\nca_file = "cert.pem"\n' "$good" >"$cfg"
unset FTC_SERVER FTC_USER FTC_CA_FILE
ftc_cfg() { FTC_PASSWORD=pw-alice XDG_STATE_HOME="$WORK/ftc-state" FTC_CONFIG="$cfg" "$BIN/ftc" "$@"; }
ftc_cfg outbox >/dev/null || die "ftc with only a config file failed"
[[ $(ftc_cfg config --get ca_file) == "$WORK/cert.pem" ]] \
  || die "ca_file not resolved against the config file"
printf 'server = "%s"\nuser = "alice"\nca_file = "cert.pem"\n' "$bad" >"$cfg"
ftc_cfg outbox >/dev/null 2>&1 && die "ftc did not use the server from the config file"
FTC_SERVER=$good ftc_cfg outbox >/dev/null || die "FTC_SERVER did not override the config file"
FTC_SERVER=$bad ftc_cfg -s "$good" outbox >/dev/null || die "-s did not override FTC_SERVER"
echo "server =" >"$cfg"
rc=0
ftc_cfg -s "$good" outbox >/dev/null 2>"$WORK/err.txt" || rc=$?
[[ $rc == 2 ]] || die "a broken config file gave exit code $rc, want 2"
grep -q "ftc.toml" "$WORK/err.txt" || die "the error does not name the config file: $(cat "$WORK/err.txt")"

ok=true
log "PASS"
