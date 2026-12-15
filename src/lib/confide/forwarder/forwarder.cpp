#include "forwarder/forwarder.hpp"

#include "api/json.hpp"
#include "net/wire.hpp"

#include <boost/beast/http/verb.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <format>
#include <string_view>
#include <utility>

namespace confide::forwarder {

namespace {

namespace json = boost::json;
using http_verb = boost::beast::http::verb;

using common::ErrCode;
using common::Error;

constexpr std::string_view kTag = "forwarder";
constexpr std::string_view kInternal = "/internal/transactions";

std::unexpected<Error> fail(ErrCode code, std::string detail) {
  return std::unexpected(Error::make(code, std::move(detail)));
}

std::string describe(const Error& err) {
  return std::format("[{}] {}", common::to_string(err.code), err.detail);
}

// "state" of a transaction as the peer's API encodes it.
Result<std::string> state_of(std::string_view body) {
  boost::system::error_code ec;
  const json::value v = json::parse(body, ec);
  const auto* obj = ec ? nullptr : v.if_object();
  const auto* state = obj == nullptr ? nullptr : obj->if_contains("state");
  if (state == nullptr || !state->is_string()) {
    return fail(ErrCode::internal, "peer sent a transaction without a state");
  }
  return std::string{state->get_string()};
}

// {"offset": N} from GET .../uploads/{path}.
Result<std::uint64_t> offset_of(std::string_view body) {
  boost::system::error_code ec;
  const json::value v = json::parse(body, ec);
  const auto* obj = ec ? nullptr : v.if_object();
  const auto* offset = obj == nullptr ? nullptr : obj->if_contains("offset");
  if (offset == nullptr) {
    return fail(ErrCode::internal, "peer sent no upload offset");
  }
  const auto n = offset->to_number<std::uint64_t>(ec);
  if (ec) {
    return fail(ErrCode::internal, "peer sent a bad upload offset");
  }
  return n;
}

}  // namespace

Forwarder::Forwarder(transaction::TransactionService& service, const storage::FileStore& store,
                     logging::TechLog& tlog, ForwarderOptions options)
    : service_(service), store_(store), tlog_(tlog), options_(std::move(options)) {}

Forwarder::~Forwarder() {
  stop();
}

bool Forwarder::is_transient(ErrCode code) {
  switch (code) {
  case ErrCode::unavailable:
  case ErrCode::throttled:
  case ErrCode::resume_conflict:
  case ErrCode::internal:
  case ErrCode::io:
  case ErrCode::integrity:
    return true;
  default:
    return false;
  }
}

void Forwarder::enqueue(const common::TransactionId& id, std::chrono::milliseconds delay) {
  {
    const std::scoped_lock lock(mu_);
    if (active_id_ == id) {
      // Being pushed right now. The worker may already have recorded this
      // push as failed, so the request is kept: run() queues the transaction
      // again if the push does not deliver it.
      retry_asked_ = true;
      return;
    }
    const auto due = std::chrono::steady_clock::now()
                     + std::max(delay, std::chrono::milliseconds{0});
    if (auto it = std::ranges::find(queue_, id, &Pending::id); it != queue_.end()) {
      // Waiting for a retry: go sooner. `attempts` stays, so a failure after
      // this continues the backoff instead of starting it over.
      it->due = std::min(it->due, due);
    } else {
      queue_.push_back(Pending{.id = id, .attempts = 0, .due = due, .logged = std::nullopt});
    }
  }
  cv_.notify_all();  // the worker may sleep until a later due time
}

void Forwarder::start() {
  if (worker_.joinable()) {
    return;
  }
  const auto waiting = service_.list_outgoing();
  for (const auto& id : waiting) {
    enqueue(id);
  }
  if (!waiting.empty()) {
    tlog_.info(kTag, "{} transaction(s) from before still to forward", waiting.size());
  }
  {
    const std::scoped_lock lock(mu_);
    stop_ = false;
  }
  worker_ = std::thread([this] { run(); });
}

void Forwarder::stop() {
  {
    const std::scoped_lock lock(mu_);
    stop_ = true;
    if (active_ != nullptr) {
      active_->cancel();
    }
  }
  cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
}

std::size_t Forwarder::queued() const {
  const std::scoped_lock lock(mu_);
  return queue_.size();
}

const Peer* Forwarder::find_peer(std::string_view name) const {
  const auto it = std::ranges::find(options_.peers, name, &Peer::name);
  return it == options_.peers.end() ? nullptr : &*it;
}

std::chrono::milliseconds Forwarder::backoff(std::uint32_t attempts) const {
  auto wait = options_.first_retry;
  for (std::uint32_t i = 1; i < attempts && wait < options_.max_retry; ++i) {
    wait *= 2;
  }
  return std::min(wait, options_.max_retry);
}

bool Forwarder::should_log(const Pending& item, ErrCode code) const {
  const auto every = std::max<std::uint32_t>(options_.log_every, 1);
  return item.attempts == 1 || item.logged != code || item.attempts % every == 0;
}

bool Forwarder::is_stopping() const {
  const std::scoped_lock lock(mu_);
  return stop_;
}

void Forwarder::record(const common::TransactionId& id, const Error& err,
                       std::optional<std::chrono::milliseconds> retry_in) {
  if (auto saved = service_.record_forward_failure(id, err, retry_in); !saved) {
    tlog_.warn(kTag, "{}: could not save the forwarding status: {}", id.str(),
               describe(saved.error()));
  }
}

std::vector<Hop> Forwarder::hops_for(const Peer& peer) const {
  if (!peer.via.empty()) {
    return peer.via;
  }
  return {Hop{.name = peer.name, .url = peer.url, .ca = peer.ca, .server_name = peer.server_name}};
}

Result<net::HttpClient> Forwarder::client_for(const Peer& peer, const Hop& hop) const {
  net::ClientOptions opts{
      .ca_file = hop.ca ? hop.ca : options_.ca_file,
      .io_timeout = options_.io_timeout,
      .user_agent = "confide-forwarder",
      .client_cert = options_.client_cert,
      .client_key = options_.client_key,
      .server_name = hop.server_name,
  };
  if (!peer.via.empty()) {
    opts.extra_headers = {
        {std::string{net::kDestinationHeader}, peer.name},
        {std::string{net::kRelayHeader}, std::string{net::kRelayVersion}},
    };
  }
  CFD_TRY(client, net::HttpClient::create(hop.url, std::move(opts)));
  client.set_token(peer.token);
  return client;
}

Result<void> Forwarder::set_active(net::HttpClient* client) {
  const std::scoped_lock lock(mu_);
  if (client != nullptr && stop_) {
    return fail(ErrCode::unavailable, "forwarder is stopping");
  }
  active_ = client;
  return {};
}

Result<void> Forwarder::push(const common::TransactionId& id) {
  CFD_TRY(tx, service_.outgoing(id));
  const auto* peer = find_peer(tx.target_server);
  if (peer == nullptr) {
    return fail(ErrCode::unknown_destination,
                std::format("server '{}' is not a configured peer", tx.target_server));
  }

  // stop() cancels the registered client.
  struct Unregister {
    Forwarder& self;
    ~Unregister() { (void)self.set_active(nullptr); }
  } const unregister{*this};

  const auto receive_body = api::encode_receive(transaction::ReceiveRequest{
      .id = tx.id,
      .sender = tx.sender,
      .target_user = tx.target_user,
      .created_at = tx.created_at,
      .expires_at = tx.expires_at,
      .comment = tx.comment,
  });

  // The first request picks the hop: an edge that is down, or has no way
  // on, gets `unavailable`, and the next one is tried. POST is safe to send
  // again: a second one gets `conflict`, handled below.
  const auto hops = hops_for(*peer);
  std::optional<net::HttpClient> chosen;
  const Hop* used = nullptr;
  Result<std::string> created = fail(ErrCode::internal, "no hop");
  for (const auto& hop : hops) {
    CFD_TRY(client, client_for(*peer, hop));
    CFD_TRYV(set_active(nullptr));  // the old client is about to go
    chosen.emplace(std::move(client));
    CFD_TRYV(set_active(&*chosen));
    created = chosen->call(http_verb::post, kInternal, receive_body);
    used = &hop;
    if (created || created.error().code != ErrCode::unavailable || is_stopping()
        || &hop == &hops.back()) {
      break;
    }
    tlog_.info(kTag, "{}: edge {} unavailable ({}), trying {}", id.str(), hop.name,
               created.error().detail, (&hop + 1)->name);
  }
  auto& client = *chosen;
  const bool through_edge = !peer->via.empty();

  const std::string target = std::string{kInternal} + "/" + id.str();
  bool committed_there = false;
  if (!created) {
    if (created.error().code != ErrCode::conflict) {
      return std::unexpected(created.error());
    }
    // An earlier attempt got this far: open there = send the files again
    // (they replace what arrived), committed there = only the
    // confirmation got lost.
    CFD_TRY(body, client.call(http_verb::get, target));
    CFD_TRY(state, state_of(body));
    committed_there = state != "open";
  }

  if (!committed_there) {
    for (const auto& file : tx.files) {
      const auto encoded = net::url_encode_path(file.path.str());
      // After an earlier attempt the peer may hold part of the file (FR-15):
      // send only the rest. A fresh push has nothing there to ask about.
      std::uint64_t offset = 0;
      if (!created) {
        CFD_TRY(reply, client.call(http_verb::get,
                                   std::format("{}/uploads/{}?sha256={}&length={}", target,
                                               encoded, file.sha256.to_hex(), file.size)));
        CFD_TRY(at, offset_of(reply));
        offset = at;
      }
      CFD_TRY(source, store_.open_read(id, file.path));
      CFD_TRYV(source.seek(offset));
      if (offset != 0) {
        tlog_.info(kTag, "{} {}: resuming at byte {} of {}", id.str(), file.path.str(), offset,
                   file.size);
      }
      auto sent = client.upload(
          target + "/files/" + encoded,
          net::BodySource{
              .size = file.size - offset,
              .read = [&source](std::span<std::byte> buf) { return source.read(buf); },
          },
          net::UploadRange{.sha256 = file.sha256, .length = file.size, .offset = offset});
      if (!sent) {
        return std::unexpected(Error::make(
            sent.error().code, std::format("{}: {}", file.path.str(), sent.error().detail)));
      }
    }
    CFD_TRYV(client.call(http_verb::post, target + "/commit"));
  }

  CFD_TRYV(service_.mark_delivered(id, through_edge ? used->name : std::string{}));
  tlog_.info(kTag, "{} delivered to {}@{}{}: {} file(s), {} bytes", id.str(), tx.target_user,
             peer->name, through_edge ? " via " + used->name : std::string{}, tx.files.size(),
             tx.total_bytes());
  return {};
}

void Forwarder::run() {
  tlog_.info(kTag, "started, {} peer(s)", options_.peers.size());
  std::unique_lock lock(mu_);
  while (!stop_) {
    if (queue_.empty()) {
      cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
      continue;
    }
    const auto next = std::ranges::min_element(queue_, {}, &Pending::due);
    if (const auto due = next->due; due > std::chrono::steady_clock::now()) {
      // Also woken by enqueue() and stop().
      cv_.wait_until(lock, due);
      continue;
    }
    auto item = *next;
    queue_.erase(next);
    active_id_ = item.id;
    retry_asked_ = false;
    lock.unlock();

    const auto res = push(item.id);
    bool requeue = false;
    if (!res) {
      const auto& err = res.error();
      if (is_stopping()) {
        // Cancelled by stop(): not a failure of the peer. The next start
        // picks the transaction up again.
      } else if (is_transient(err.code)) {
        ++item.attempts;
        const auto wait = backoff(item.attempts);
        item.due = std::chrono::steady_clock::now() + wait;
        if (should_log(item, err.code)) {
          item.logged = err.code;
          tlog_.warn(kTag, "{} attempt {} failed, retry in {}s: {}", item.id.str(), item.attempts,
                     std::chrono::duration_cast<std::chrono::seconds>(wait).count(),
                     describe(err));
        }
        record(item.id, err, wait);
        requeue = true;
      } else {
        tlog_.error(kTag, "{} not forwarded, waits for a retry or the next start: {}",
                    item.id.str(), describe(err));
        record(item.id, err, std::nullopt);
      }
    } else if (item.attempts > 0) {
      tlog_.info(kTag, "{} delivered after {} failed attempt(s)", item.id.str(), item.attempts);
    }

    lock.lock();
    active_id_.reset();
    if (!res && std::exchange(retry_asked_, false)) {
      // A retry was asked for during this push, perhaps just after it was
      // recorded as failed: one more attempt, but not at once, so asking
      // over and over cannot turn into pushing over and over.
      const auto soon = std::chrono::steady_clock::now() + options_.first_retry;
      item.due = requeue ? std::min(item.due, soon) : soon;
      requeue = true;
    }
    if (requeue && !stop_) {
      // No duplicate: enqueue() did not queue it while it was active.
      queue_.push_back(std::move(item));
    }
  }
  tlog_.info(kTag, "stopped");
}

}  // namespace confide::forwarder
