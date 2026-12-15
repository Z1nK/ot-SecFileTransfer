#pragma once
#include "common/error.hpp"
#include "common/id.hpp"
#include "logging/tech_log.hpp"
#include "net/http_client.hpp"
#include "storage/storage.hpp"
#include "transaction/service.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace confide::forwarder {

using common::Result;

// Where a push connects to: the peer itself, or an edge on the way to it.
struct Hop {
  std::string name;  // the edge's name; the peer's for a direct push
  net::ServerUrl url;
  // CA that must have signed its certificate; ForwarderOptions::ca_file
  // (or the system CAs) if unset.
  std::optional<std::filesystem::path> ca{};
  // Name its certificate must carry; the URL's host if empty.
  std::string server_name{};
};

// A server we push to, from a [[peer]] block.
struct Peer {
  std::string name;
  net::ServerUrl url;  // unused when `via` is set
  std::string token;   // the token we present to it (PeerCfg::token)
  // Direct push with mTLS: the peer's CA and cert_name (PeerCfg::ca).
  std::optional<std::filesystem::path> ca{};
  std::string server_name{};
  // Edges to push through, in order (edge_arch.md §4.3); empty = direct.
  std::vector<Hop> via{};
};

struct ForwarderOptions {
  std::vector<Peer> peers;
  std::optional<std::filesystem::path> ca_file{};  // verifies https peers; system CAs if unset
  // Client certificate presented on every push ([peer_listener] cert/key):
  // edges and mTLS peers require one (edge_arch.md §5.2).
  std::optional<std::filesystem::path> client_cert{};
  std::optional<std::filesystem::path> client_key{};
  // Longest a single connect, read or write may stall. Generous, because
  // the peer re-hashes every file before it answers the commit.
  std::chrono::milliseconds io_timeout{std::chrono::minutes{5}};
  // Wait before the first retry; doubles per failed attempt up to max_retry.
  std::chrono::milliseconds first_retry{std::chrono::seconds{5}};
  std::chrono::milliseconds max_retry{std::chrono::minutes{10}};
  // A failed attempt is logged when it is the first, when its error code
  // differs from the last one logged, and every this many attempts, so a
  // peer that stays down does not fill the log. 1 logs every attempt.
  std::uint32_t log_every{10};
};

// FR-10, one-hop forwarding (Architecture §7): pushes each committed
// transaction for a user on another server to that server, then marks it
// `delivered`. A push is three steps on the peer's /internal API:
//
//   POST /internal/transactions                      metadata, same id
//   PUT  /internal/transactions/{id}/files/{path*}   each file, streamed
//   POST /internal/transactions/{id}/commit
//
// Every failed attempt is recorded in the transaction's ForwardInfo
// (TransactionService::record_forward_failure), which the sender sees.
// A failed push leaves the transaction `committed` and is retried with
// exponential backoff while the error may go away by itself (network,
// peer overloaded or failing: `unavailable`, `throttled`, `internal`,
// `io`, `integrity`). Any other error (unknown user on the peer, wrong
// peer token, ...) is logged, recorded as `forward_failed` in the business
// log, and the transaction waits for a retry (`ftc retry`, once fixed) or
// the next start, since fixing it usually means changing a config. A retry
// first asks the peer how far the earlier push got, so files are sent again
// only into a transaction that is still open there.
//
// Through edges (Peer::via), every request also carries
// X-Confide-Destination (the peer's name) and X-Confide-Relay; the peer
// token still goes end to end. If the first request of a push finds an
// edge `unavailable` (down, or no way on from there), the next edge is
// tried; the push then stays on the edge that answered.
//
// One worker thread pushes one transaction at a time. Thread-safe.
class Forwarder {
public:
  Forwarder(transaction::TransactionService& service, const storage::FileStore& store,
            logging::TechLog& tlog, ForwarderOptions options);
  ~Forwarder();  // stop()

  Forwarder(const Forwarder&) = delete;
  Forwarder& operator=(const Forwarder&) = delete;
  Forwarder(Forwarder&&) = delete;
  Forwarder& operator=(Forwarder&&) = delete;

  // Queues a transaction for pushing after `delay` (now by default). If it
  // is queued already, waiting for a retry, its wait is cut down to that; if
  // it is being pushed right now and that push fails, it is tried once more
  // after first_retry. Wired to TransactionService's on_committed (remote
  // targets) and on_retry hooks.
  void enqueue(const common::TransactionId& id,
               std::chrono::milliseconds delay = std::chrono::milliseconds{0});

  // Queues every transaction still waiting from before
  // (TransactionService::list_outgoing()) and starts the worker thread.
  // Does nothing if it is already running.
  void start();

  // Aborts a push in progress, which is retried on the next start, and
  // waits for the worker. Safe to call more than once.
  void stop();

  // One push attempt on the calling thread. Used by the worker and by tests.
  Result<void> push(const common::TransactionId& id);

  // Whether an error from push() may go away on a later attempt.
  static bool is_transient(common::ErrCode code);

  // Transactions queued and not being pushed right now.
  std::size_t queued() const;

private:
  struct Pending {
    common::TransactionId id;
    std::uint32_t attempts = 0;
    std::chrono::steady_clock::time_point due;
    std::optional<common::ErrCode> logged;  // code of the last failure logged
  };

  // Whether failed attempt `item.attempts` with `code` goes to the log.
  bool should_log(const Pending& item, common::ErrCode code) const;
  bool is_stopping() const;
  // record_forward_failure(), with a warning if it could not be saved.
  void record(const common::TransactionId& id, const common::Error& err,
              std::optional<std::chrono::milliseconds> retry_in);

  void run();
  std::chrono::milliseconds backoff(std::uint32_t attempts) const;
  const Peer* find_peer(std::string_view name) const;
  // Where `peer` is pushed to, in the order to try.
  std::vector<Hop> hops_for(const Peer& peer) const;
  // A client for one hop of `peer`, with token and relay headers.
  Result<net::HttpClient> client_for(const Peer& peer, const Hop& hop) const;
  // Makes `client` the one stop() cancels (nullptr: none); `unavailable`
  // if stopping.
  Result<void> set_active(net::HttpClient* client);

  transaction::TransactionService& service_;
  const storage::FileStore& store_;
  logging::TechLog& tlog_;
  ForwarderOptions options_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Pending> queue_;
  bool stop_ = false;
  net::HttpClient* active_ = nullptr;  // client of the push in progress, for stop()
  std::optional<common::TransactionId> active_id_;  // transaction being pushed
  bool retry_asked_ = false;  // enqueue(active_id_) came in during that push
  std::thread worker_;
};

}  // namespace confide::forwarder
