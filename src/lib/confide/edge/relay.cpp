#include "edge/relay.hpp"

#include "common/name.hpp"
#include "net/tls_trust.hpp"
#include "net/wire.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/asio/ssl.hpp>

#include <openssl/ssl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// GCC false positive, as in api/server/serve.cpp: temporaries of co_await
// results live in the coroutine frame and GCC cannot prove them
// initialised when the frame is torn down. This file is coroutines almost
// throughout, so the warning is off for all of it.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif

namespace confide::edge {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
using tcp = asio::ip::tcp;
using common::ErrCode;
using common::Error;
using namespace asio::experimental::awaitable_operators;  // NOLINT(google-build-using-namespace)

namespace {

constexpr auto kTok = asio::as_tuple(asio::use_awaitable);
constexpr std::string_view kTag = "relay";

using Stream = beast::ssl_stream<beast::tcp_stream>;

constexpr std::uint32_t kHeaderLimit = 16 * 1024;
constexpr std::uint64_t kMaxJsonBody = 64 * 1024;          // POST /internal/transactions
constexpr std::uint64_t kMaxReplyBytes = 16ULL << 20;      // like net::HttpClient
constexpr auto kIdleTimeout = std::chrono::seconds{60};     // between requests, and handshakes
constexpr auto kHandshakeTimeout = std::chrono::seconds{30};
// After refusing a request whose body is unread: how much of it is read and
// dropped so the sender, still writing, gets to read the answer. Closing
// with unread bytes resets the connection, and the answer is lost with it.
constexpr std::uint64_t kDrainBytes = std::uint64_t{8} << 20;
constexpr auto kDrainTime = std::chrono::seconds{2};

std::string_view sv(beast::string_view s) {
  return {s.data(), s.size()};
}

// Which /internal endpoint a request is for (§3).
enum class Endpoint : std::uint8_t { create, get, upload_offset, upload, commit };

struct Match {
  Endpoint endpoint;
  std::string tx;    // {id}, for logs; empty if not a plain id
  std::string path;  // {path*}, for logs with log_paths
};

bool plain_id(std::string_view s) {
  return !s.empty() && s.size() <= 64 && std::ranges::all_of(s, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'
           || c == '_' || c == '.';
  });
}

// `notfound` for any other path, `conflict` (405) for a known path with
// another method, as the server's Router answers.
Result<Match> match(http::verb method, std::string_view target) {
  target = target.substr(0, target.find('?'));
  std::vector<std::string_view> seg;
  if (!target.starts_with('/')) {
    return std::unexpected(Error::make(ErrCode::notfound, "no such endpoint"));
  }
  target.remove_prefix(1);
  while (!target.empty()) {
    const auto slash = target.find('/');
    seg.push_back(target.substr(0, slash));
    if (slash == std::string_view::npos) {
      break;
    }
    target.remove_prefix(slash + 1);
  }
  const auto want = [&](http::verb v, Endpoint e, std::string tx,
                        std::string path = {}) -> Result<Match> {
    if (method != v) {
      return std::unexpected(Error::make(ErrCode::conflict, "method not allowed"));
    }
    return Match{.endpoint = e, .tx = std::move(tx), .path = std::move(path)};
  };
  if (seg.size() < 2 || seg[0] != "internal" || seg[1] != "transactions") {
    return std::unexpected(Error::make(ErrCode::notfound, "no such endpoint"));
  }
  if (seg.size() == 2) {
    return want(http::verb::post, Endpoint::create, {});
  }
  const std::string tx = plain_id(seg[2]) ? std::string{seg[2]} : std::string{};
  if (seg[2].empty()) {
    return std::unexpected(Error::make(ErrCode::notfound, "no such endpoint"));
  }
  if (seg.size() == 3) {
    return want(http::verb::get, Endpoint::get, tx);
  }
  if (seg.size() == 4 && seg[3] == "commit") {
    return want(http::verb::post, Endpoint::commit, tx);
  }
  if (seg.size() >= 5 && (seg[3] == "files" || seg[3] == "uploads")) {
    std::string path;
    for (std::size_t i = 4; i < seg.size(); ++i) {
      path += (i == 4 ? "" : "/") + std::string{seg[i]};
    }
    return seg[3] == "files" ? want(http::verb::put, Endpoint::upload, tx, path)
                             : want(http::verb::get, Endpoint::upload_offset, tx, path);
  }
  return std::unexpected(Error::make(ErrCode::notfound, "no such endpoint"));
}

// A condition variable for two coroutines on one strand: the waiter checks
// its condition, then waits; notify() wakes it. No lost wake-up, since
// nothing runs between the check and the wait.
class Signal {
public:
  explicit Signal(const asio::any_io_executor& ex) : timer_(ex) {}
  asio::awaitable<void> wait() {
    timer_.expires_at(asio::steady_timer::time_point::max());
    co_await timer_.async_wait(kTok);
  }
  void notify() { timer_.cancel(); }

private:
  asio::steady_timer timer_;
};

// Drain rate, moving average, for the per-stream cap (§6.4).
class DrainMeter {
public:
  void add(std::uint64_t bytes, std::chrono::steady_clock::duration took) {
    const double s = std::chrono::duration<double>(took).count();
    if (s <= 0 || bytes == 0) {
      return;
    }
    const double now = static_cast<double>(bytes) / s;
    rate_ = rate_ == 0 ? now : 0.8 * rate_ + 0.2 * now;
  }
  double rate() const { return rate_; }

private:
  double rate_ = 0;
};

}  // namespace

// --- Impl ---------------------------------------------------------------------

struct RelayServer::Impl {
  Impl(const EdgeConfig& c, std::shared_ptr<ChunkPool> p, Router& r, AuditLog& a, EdgeStats& s,
       logging::TechLog& t)
      : cfg(c), pool(std::move(p)), router(r), audit(a), stats(s), tlog(t) {}

  // One upstream connection and what it relayed, for the audit line.
  struct Conn {
    asio::any_io_executor strand;
    beast::tcp_stream* up = nullptr;    // null once finished
    beast::tcp_stream* down = nullptr;  // current downstream, if any
  };

  struct Downstream {
    std::string neighbor;
    std::unique_ptr<Stream> stream;
  };

  // The state shared by a request's body reader and writer.
  struct Pipe {
    explicit Pipe(const asio::any_io_executor& ex) : data_ready(ex), space_ready(ex) {}
    struct Item {
      Chunk chunk;
      std::size_t filled;
    };
    std::deque<Item> queue;
    std::uint64_t queued = 0;  // chunk memory held in `queue`
    bool reader_done = false;
    bool paused = false;
    std::optional<Error> upstream_error;    // upstream broke: nobody to answer
    std::optional<Error> downstream_error;  // next hop broke: answer 503
    std::uint64_t relayed = 0;
    Signal data_ready;
    Signal space_ready;
    bool failed() const { return upstream_error || downstream_error; }
  };

  Result<void> init();
  asio::awaitable<void> accept_loop();
  asio::awaitable<void> session(tcp::socket socket);

  // One request; returns whether the upstream connection may be kept.
  asio::awaitable<bool> handle(Stream& up, beast::flat_buffer& up_buf,
                               http::request_parser<http::buffer_body>& parser,
                               const std::string& from, const std::string& ip,
                               std::optional<Downstream>& down, Conn& conn, RelayRecord& rec);

  asio::awaitable<Result<Downstream>> connect(const NeighborCfg& n);
  asio::awaitable<void> pipe_body(Stream& up, beast::flat_buffer& up_buf,
                                  http::request_parser<http::buffer_body>& parser, Stream& down,
                                  http::request<http::buffer_body>& dreq, Lease& lease,
                                  Pipe& pipe, EdgeStats::Slot& slot);
  std::uint64_t cap_bytes(const DrainMeter& meter) const;

  asio::awaitable<void> send_error(Stream& up, unsigned version, const Error& err, bool keep);
  static asio::awaitable<void> drain_body(Stream& up, beast::flat_buffer& up_buf,
                                          http::request_parser<http::buffer_body>& parser);

  std::shared_ptr<Conn> track(beast::tcp_stream& up);
  void forget(const std::shared_ptr<Conn>& c);
  void stop();

  // Declared first, destroyed last.
  asio::io_context ioc;
  const EdgeConfig& cfg;
  std::shared_ptr<ChunkPool> pool;
  Router& router;
  AuditLog& audit;
  EdgeStats& stats;
  logging::TechLog& tlog;

  std::shared_ptr<const net::NeighborTrust> trust;
  std::shared_ptr<ssl::context> server_ctx;
  std::map<std::string, std::shared_ptr<ssl::context>, std::less<>> client_ctx;  // by neighbour

  std::optional<tcp::acceptor> acceptor;
  std::atomic<std::uint16_t> bound_port{0};
  std::mutex mu;
  bool started = false;
  bool stopping = false;
  std::vector<std::thread> threads;
  std::vector<std::shared_ptr<Conn>> conns;
};

Result<void> RelayServer::Impl::init() {
  std::vector<net::TrustedNeighbor> list;
  for (const auto& n : cfg.neighbors) {
    list.push_back({.name = n.name, .ca = n.ca, .cert_name = n.cert_name});
  }
  CFD_TRY(t, net::NeighborTrust::create(std::move(list)));
  trust = std::move(t);
  CFD_TRY(ctx, net::make_server_context(cfg.tls.cert, cfg.tls.key));
  CFD_TRYV(trust->require_client_certificates(*ctx));
  server_ctx = std::move(ctx);
  for (const auto& n : cfg.neighbors) {
    if (n.host.empty()) {
      continue;
    }
    CFD_TRY(c, net::make_client_context(n.ca, cfg.tls.cert, cfg.tls.key));
    client_ctx[n.name] = std::shared_ptr<ssl::context>(std::move(c));
  }
  return {};
}

// --- Connections ----------------------------------------------------------------

std::shared_ptr<RelayServer::Impl::Conn> RelayServer::Impl::track(beast::tcp_stream& up) {
  const std::scoped_lock lock(mu);
  if (stopping) {
    return nullptr;
  }
  auto c = std::make_shared<Conn>(Conn{.strand = up.get_executor(), .up = &up, .down = nullptr});
  conns.push_back(c);
  return c;
}

void RelayServer::Impl::forget(const std::shared_ptr<Conn>& c) {
  c->up = nullptr;
  c->down = nullptr;
  const std::scoped_lock lock(mu);
  std::erase(conns, c);
}

void RelayServer::Impl::stop() {
  std::vector<std::shared_ptr<Conn>> open;
  {
    const std::scoped_lock lock(mu);
    if (stopping) {
      return;
    }
    stopping = true;
    open = conns;
  }
  if (acceptor) {
    asio::post(acceptor->get_executor(), [this] {
      boost::system::error_code ec;
      acceptor->close(ec);
    });
  }
  for (auto& c : open) {
    asio::post(c->strand, [c] {
      if (c->up != nullptr) {
        c->up->close();
      }
      if (c->down != nullptr) {
        c->down->close();
      }
    });
  }
}

asio::awaitable<void> RelayServer::Impl::accept_loop() {
  while (acceptor->is_open()) {
    auto [ec, socket] = co_await acceptor->async_accept(asio::make_strand(ioc), kTok);
    if (ec == asio::error::operation_aborted || !acceptor->is_open()) {
      co_return;
    }
    if (ec) {
      tlog.warn(kTag, "accept failed: {}", ec.message());
      continue;
    }
    auto ex = socket.get_executor();
    asio::co_spawn(ex, session(std::move(socket)), asio::detached);
  }
}

asio::awaitable<void> RelayServer::Impl::session(tcp::socket socket) {
  boost::system::error_code ep_ec;
  const auto ep = socket.remote_endpoint(ep_ec);
  const std::string ip = ep_ec ? std::string{"?"} : ep.address().to_string();

  Stream up{beast::tcp_stream{std::move(socket)}, *server_ctx};
  const auto conn = track(beast::get_lowest_layer(up));
  if (!conn) {
    co_return;
  }

  const auto started_at = std::chrono::steady_clock::now();
  RelayRecord rec;
  std::optional<Downstream> down;
  try {
    // Before any byte of HTTP: a refused certificate ends here (§5.1).
    beast::get_lowest_layer(up).expires_after(kHandshakeTimeout);
    auto [hec] = co_await up.async_handshake(ssl::stream_base::server, kTok);
    std::string from;
    if (hec) {
      stats.count_refused_connection();
      audit.denied({.source = ip, .from_ip = ip, .reason = "TLS handshake: " + hec.message()});
    } else if (auto who = trust->identify(up.native_handle()); !who) {
      stats.count_refused_connection();
      audit.denied({.source = ip, .from_ip = ip, .reason = who.error().detail});
    } else {
      from = who->neighbor;
      rec.from = from;
      beast::flat_buffer buf;
      for (;;) {
        http::request_parser<http::buffer_body> parser;
        parser.header_limit(kHeaderLimit);
        parser.body_limit(boost::none);
        beast::get_lowest_layer(up).expires_after(kIdleTimeout);
        auto [ec, n] = co_await http::async_read_header(up, buf, parser, kTok);
        if (ec == http::error::end_of_stream || ec == asio::error::eof
            || ec == beast::error::timeout || ec == asio::error::operation_aborted
            || ec == ssl::error::stream_truncated) {
          break;
        }
        if (ec) {
          audit.denied({.source = from, .from_ip = ip, .from = from,
                        .reason = "bad request: " + ec.message()});
          co_await send_error(up, 11, Error::make(ErrCode::validation, ec.message()), false);
          break;
        }
        const bool keep = co_await handle(up, buf, parser, from, ip, down, *conn, rec);
        if (!keep) {
          break;
        }
      }
      beast::get_lowest_layer(up).expires_after(std::chrono::seconds{5});
      co_await up.async_shutdown(kTok);
    }
  } catch (const std::exception& e) {
    tlog.error(kTag, "connection from {} aborted: {}", ip, e.what());
    rec.result = "internal";
  }
  if (down) {
    beast::get_lowest_layer(*down->stream).close();
  }
  if (rec.requests > 0) {
    rec.ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - started_at)
                 .count();
    if (rec.result.empty()) {
      rec.result = "ok";
    }
    audit.relayed(rec);
  }
  forget(conn);
}

// --- One request -------------------------------------------------------------------

asio::awaitable<void> RelayServer::Impl::drain_body(
    Stream& up, beast::flat_buffer& up_buf, http::request_parser<http::buffer_body>& parser) {
  std::array<char, 64 * 1024> scratch{};
  auto& body = parser.get().body();
  const auto until = std::chrono::steady_clock::now() + kDrainTime;
  std::uint64_t dropped = 0;
  while (!parser.is_done() && dropped < kDrainBytes && std::chrono::steady_clock::now() < until) {
    body.data = scratch.data();
    body.size = scratch.size();
    beast::get_lowest_layer(up).expires_at(until);
    auto [ec, n] = co_await http::async_read(up, up_buf, parser, kTok);
    dropped += scratch.size() - body.size;
    if (ec && ec != http::error::need_buffer) {
      break;
    }
  }
}

asio::awaitable<void> RelayServer::Impl::send_error(Stream& up, unsigned version, const Error& err,
                                                    bool keep) {
  http::response<http::string_body> res{net::status_for(err.code), version};
  if (err.code == ErrCode::conflict && err.detail == "method not allowed") {
    res.result(http::status::method_not_allowed);
  }
  res.set(http::field::server, "confide-edge");
  res.set(http::field::content_type, "application/json");
  res.body() = net::error_body(err);
  res.keep_alive(keep);
  res.prepare_payload();
  beast::get_lowest_layer(up).expires_after(kIdleTimeout);
  co_await http::async_write(up, res, kTok);
}

asio::awaitable<Result<RelayServer::Impl::Downstream>> RelayServer::Impl::connect(
    const NeighborCfg& n) {
  const auto ex = co_await asio::this_coro::executor;
  tcp::resolver resolver(ex);
  auto [rec, endpoints] =
      co_await resolver.async_resolve(n.host, std::to_string(n.port), kTok);
  if (rec) {
    co_return std::unexpected(Error::make(
        ErrCode::unavailable, std::format("resolve {}: {}", n.host, rec.message())));
  }
  auto stream = std::make_unique<Stream>(ex, *client_ctx.at(n.name));
  // SNI, and the certificate must carry the neighbour's cert_name and be
  // signed by its CA (the context trusts only that one).
  if (SSL_set_tlsext_host_name(stream->native_handle(), n.cert_name.c_str()) != 1) {
    co_return std::unexpected(Error::make(ErrCode::internal, "cannot set SNI"));
  }
  stream->set_verify_callback(ssl::host_name_verification(n.cert_name));
  auto& tcp_layer = beast::get_lowest_layer(*stream);
  tcp_layer.expires_after(std::chrono::seconds{cfg.buffer.stall_s});
  auto [cec, ep] = co_await tcp_layer.async_connect(endpoints, kTok);
  if (cec) {
    co_return std::unexpected(Error::make(
        ErrCode::unavailable, std::format("connect {}:{}: {}", n.host, n.port, cec.message())));
  }
  tcp_layer.expires_after(kHandshakeTimeout);
  auto [hec] = co_await stream->async_handshake(ssl::stream_base::client, kTok);
  if (hec) {
    co_return std::unexpected(Error::make(
        ErrCode::unavailable, std::format("TLS with {}: {}", n.name, hec.message())));
  }
  co_return Downstream{.neighbor = n.name, .stream = std::move(stream)};
}

std::uint64_t RelayServer::Impl::cap_bytes(const DrainMeter& meter) const {
  const auto& b = cfg.buffer;
  std::uint64_t cap = b.initial_conn_bytes;
  if (meter.rate() > 0) {
    cap = static_cast<std::uint64_t>(meter.rate() * b.max_drain_s);
  }
  const std::uint64_t floor = std::uint64_t{b.min_stream_chunks} * b.chunk_bytes;
  return std::clamp<std::uint64_t>(cap, floor, b.per_conn_bytes);
}

asio::awaitable<void> RelayServer::Impl::pipe_body(Stream& up, beast::flat_buffer& up_buf,
                                                   http::request_parser<http::buffer_body>& parser,
                                                   Stream& down,
                                                   http::request<http::buffer_body>& dreq,
                                                   Lease& lease, Pipe& pipe,
                                                   EdgeStats::Slot& slot) {
  DrainMeter meter;
  const auto& b = cfg.buffer;
  const auto chunk = b.chunk_bytes;
  // At least one chunk may always be queued, or nothing would move.
  const auto high = [&] {
    return std::max<std::uint64_t>(static_cast<std::uint64_t>(cap_bytes(meter) * b.high_mark),
                                   chunk);
  };
  const auto low = [&] {
    return static_cast<std::uint64_t>(cap_bytes(meter) * b.low_mark);
  };
  const auto abort_both = [&] {
    lease.cancel();
    beast::get_lowest_layer(up).cancel();
    beast::get_lowest_layer(down).cancel();
    pipe.data_ready.notify();
    pipe.space_ready.notify();
  };

  auto reader = [&]() -> asio::awaitable<void> {
    auto& body = parser.get().body();
    while (!parser.is_done() && !pipe.failed()) {
      if (pipe.queued + chunk > high()) {
        pipe.paused = true;
      }
      while (pipe.paused && !pipe.failed()) {
        co_await pipe.space_ready.wait();
      }
      if (pipe.failed()) {
        break;
      }
      auto [tec, c] = co_await lease.async_take(kTok);
      if (tec) {
        break;  // cancelled: the writer failed
      }
      std::size_t filled = 0;
      boost::system::error_code ec;
      while (filled < c.size && !parser.is_done()) {
        body.data = c.data + filled;
        body.size = c.size - filled;
        beast::get_lowest_layer(up).expires_after(std::chrono::seconds{b.sender_io_timeout_s});
        auto [rec, n] = co_await http::async_read(up, up_buf, parser, kTok);
        filled = c.size - body.size;
        if (rec == http::error::need_buffer) {
          rec = {};
        }
        if (rec) {
          ec = rec;
          break;
        }
      }
      if (ec) {
        lease.give_back(c);
        pipe.upstream_error = Error::make(ErrCode::unavailable, "upstream: " + ec.message());
        abort_both();
        break;
      }
      pipe.queue.push_back({.chunk = c, .filled = filled});
      pipe.queued += c.size;
      pipe.data_ready.notify();
    }
    pipe.reader_done = true;
    pipe.data_ready.notify();
  };

  auto writer = [&]() -> asio::awaitable<void> {
    http::request_serializer<http::buffer_body> sr{dreq};
    auto& tcp_down = beast::get_lowest_layer(down);
    const auto fail_down = [&](const boost::system::error_code& ec) {
      pipe.downstream_error =
          Error::make(ErrCode::unavailable,
                      ec == beast::error::timeout
                          ? std::format("next hop made no progress for {} s", b.stall_s)
                          : "next hop: " + ec.message());
      abort_both();
    };
    tcp_down.expires_after(std::chrono::seconds{b.stall_s});
    if (auto [ec, n] = co_await http::async_write_header(down, sr, kTok); ec) {
      fail_down(ec);
      co_return;
    }
    for (;;) {
      while (pipe.queue.empty() && !pipe.reader_done && !pipe.failed()) {
        co_await pipe.data_ready.wait();
      }
      if (pipe.failed()) {
        co_return;
      }
      if (pipe.queue.empty()) {
        break;  // reader done
      }
      auto item = pipe.queue.front();
      pipe.queue.pop_front();
      dreq.body().data = item.chunk.data;
      dreq.body().size = item.filled;
      dreq.body().more = true;
      const auto t0 = std::chrono::steady_clock::now();
      // One write sends the whole chunk, then reports need_buffer (the
      // buffer_body writer does not clear body().size). A chunk is at most
      // a few MiB: it must get through within stall_s.
      tcp_down.expires_after(std::chrono::seconds{b.stall_s});
      auto [ec, n] = co_await http::async_write(down, sr, kTok);
      if (ec == http::error::need_buffer) {
        ec = {};
      }
      lease.give_back(item.chunk);
      pipe.queued -= item.chunk.size;
      if (ec) {
        fail_down(ec);
        co_return;
      }
      meter.add(item.filled, std::chrono::steady_clock::now() - t0);
      pipe.relayed += item.filled;
      slot.update(pipe.queued, cap_bytes(meter), pipe.relayed, meter.rate());
      if (pipe.paused && pipe.queued <= low()) {
        pipe.paused = false;
        pipe.space_ready.notify();
      }
    }
    dreq.body().data = nullptr;
    dreq.body().size = 0;
    dreq.body().more = false;
    tcp_down.expires_after(std::chrono::seconds{b.stall_s});
    if (auto [ec, n] = co_await http::async_write(down, sr, kTok); ec) {
      fail_down(ec);
    }
  };

  co_await (reader() && writer());
}

asio::awaitable<bool> RelayServer::Impl::handle(Stream& up, beast::flat_buffer& up_buf,
                                                http::request_parser<http::buffer_body>& parser,
                                                const std::string& from, const std::string& ip,
                                                std::optional<Downstream>& down, Conn& conn,
                                                RelayRecord& rec) {
  const auto& req = parser.get();
  const unsigned version = req.version();
  const bool has_body = parser.chunked() || parser.content_length().value_or(0) > 0;
  // An answer before the body was read ends the connection: its unread
  // bytes would be taken for the next request.
  const bool keep_if_refused = !has_body && req.keep_alive();
  const std::string dest{sv(req[net::kDestinationHeader])};

  const auto refuse = [&](Error err, bool security) -> asio::awaitable<bool> {
    if (security) {
      audit.denied({.source = from, .from_ip = ip, .from = from, .dest = dest,
                    .reason = err.detail});
    }
    stats.count(from, dest, {}, Counters{.requests = 0, .bytes = 0, .errors = 0, .denied = 1});
    co_await send_error(up, version, err, keep_if_refused);
    if (has_body) {
      co_await drain_body(up, up_buf, parser);
    }
    co_return keep_if_refused;
  };

  // 1. Only the server-to-server API (§3).
  auto m = match(req.method(), sv(req.target()));
  if (!m) {
    co_return co_await refuse(m.error(), false);
  }
  // 2. Relay headers (§4.1).
  if (const auto v = sv(req[net::kRelayHeader]); v != net::kRelayVersion) {
    co_return co_await refuse(
        Error::make(ErrCode::validation,
                    v.empty() ? std::format("{} is missing", net::kRelayHeader)
                              : std::format("{}: version '{}' is not supported (this edge knows {})",
                                            net::kRelayHeader, v, net::kRelayVersion)),
        true);
  }
  if (!common::is_valid_name(dest)) {
    co_return co_await refuse(
        Error::make(ErrCode::validation,
                    std::format("{} is missing or not a server name", net::kDestinationHeader)),
        true);
  }
  // 3. Policy before anything else crosses (§5.4), then loops (§4.2).
  if (auto ok = router.check_policy(from, dest); !ok) {
    co_return co_await refuse(ok.error(), true);
  }
  const std::string via_in{sv(req[net::kViaHeader])};
  if (auto ok = router.check_via(via_in); !ok) {
    co_return co_await refuse(ok.error(), true);
  }
  if (m->endpoint == Endpoint::create && parser.content_length().value_or(0) > kMaxJsonBody) {
    co_return co_await refuse(Error::make(ErrCode::validation, "request body too large"), true);
  }
  auto hops = router.next_hops(dest);
  if (!hops) {
    co_return co_await refuse(hops.error(), hops.error().code == ErrCode::unknown_destination);
  }

  // 4. A share of the buffer for the body (§6.2).
  std::unique_ptr<Lease> lease;
  if (has_body) {
    auto admitted = pool->admit();
    if (!admitted) {
      tlog.info(kTag, "{} -> {}: {}", from, dest, admitted.error().detail);
      co_return co_await refuse(admitted.error(), false);
    }
    lease = std::move(*admitted);
  }

  // 5. Next hop: keep the open one if it is still first choice, else
  // connect, failing over on connect / TLS errors (§4.2).
  if (down && down->neighbor != (*hops)[0]->name) {
    beast::get_lowest_layer(*down->stream).close();
    down.reset();
  }
  if (!down) {
    std::string tried;
    for (const auto* n : *hops) {
      auto d = co_await connect(*n);
      if (d) {
        router.mark_up(n->name);
        down = std::move(*d);
        break;
      }
      router.mark_down(n->name);
      tlog.warn(kTag, "next hop {} down for {} s: {}", n->name, cfg.hop_down_s, d.error().detail);
      tried += (tried.empty() ? "" : "; ") + d.error().detail;
    }
    if (!down) {
      stats.count(from, dest, {}, Counters{.requests = 0, .bytes = 0, .errors = 1, .denied = 0});
      co_await send_error(
          up, version,
          Error::make(ErrCode::unavailable, std::format("no next hop to {} reachable", dest)),
          keep_if_refused);
      if (has_body) {
        co_await drain_body(up, up_buf, parser);
      }
      rec.result = common::to_string(ErrCode::unavailable);
      co_return keep_if_refused;
    }
  }
  conn.down = &beast::get_lowest_layer(*down->stream);
  Stream& ds = *down->stream;

  // 6. The request as received, plus our name in Via and the next hop's Host.
  http::request<http::buffer_body> dreq{req.base()};
  const auto via_out = router.append_via(via_in);
  dreq.set(net::kViaHeader, via_out);
  const auto* next = cfg.find_neighbor(down->neighbor);
  dreq.set(http::field::host, std::format("{}:{}", next->host, next->port));

  rec.dest = dest;
  rec.next = down->neighbor;
  rec.via = Router::split_via(via_out);
  if (rec.tx.empty()) {
    rec.tx = m->tx;
  }
  ++rec.requests;

  Pipe pipe{co_await asio::this_coro::executor};
  if (has_body) {
    auto slot = stats.open_stream(from, dest, down->neighbor);
    co_await pipe_body(up, up_buf, parser, ds, dreq, *lease, pipe, *slot);
  } else {
    dreq.body().data = nullptr;
    dreq.body().more = false;
    beast::get_lowest_layer(ds).expires_after(std::chrono::seconds{cfg.buffer.stall_s});
    if (auto [ec, n] = co_await http::async_write(ds, dreq, kTok); ec) {
      pipe.downstream_error = Error::make(ErrCode::unavailable, "next hop: " + ec.message());
    }
  }
  lease.reset();  // the buffer share goes as soon as the body is through

  if (m->endpoint == Endpoint::upload) {
    ++rec.files;
    if (audit.log_paths()) {
      rec.paths.push_back(m->path);
    }
  }
  rec.bytes += pipe.relayed;

  if (pipe.upstream_error) {
    // The sender is gone or broke off: nobody to answer.
    tlog.info(kTag, "{} -> {}: {}", from, dest, pipe.upstream_error->detail);
    rec.result = common::to_string(ErrCode::unavailable);
    stats.count(from, dest, down->neighbor, {.requests = 1, .bytes = pipe.relayed, .errors = 1});
    down.reset();
    conn.down = nullptr;
    co_return false;
  }

  // 7. The answer, unchanged (E-7). The destination may take its time: it
  // re-hashes every file on commit.
  std::optional<http::response<http::string_body>> res;
  if (!pipe.downstream_error) {
    beast::flat_buffer down_buf;
    http::response_parser<http::string_body> rp;
    rp.body_limit(kMaxReplyBytes);
    beast::get_lowest_layer(ds).expires_after(
        std::chrono::seconds{cfg.buffer.sender_io_timeout_s});
    auto [ec, n] = co_await http::async_read(ds, down_buf, rp, kTok);
    if (ec) {
      pipe.downstream_error = Error::make(ErrCode::unavailable,
                                          std::format("next hop {}: {}", down->neighbor,
                                                      ec == beast::error::timeout
                                                          ? std::string{"no answer in time"}
                                                          : ec.message()));
    } else {
      res = rp.release();
    }
  }

  if (pipe.downstream_error) {
    tlog.warn(kTag, "{} -> {} via {}: {}", from, dest, down->neighbor,
              pipe.downstream_error->detail);
    rec.result = common::to_string(ErrCode::unavailable);
    stats.count(from, dest, down->neighbor, {.requests = 1, .bytes = pipe.relayed, .errors = 1});
    down.reset();
    conn.down = nullptr;
    // The body may be unread; the connection can't be reused.
    co_await send_error(up, version, *pipe.downstream_error, false);
    co_return false;
  }

  const bool ok = http::to_status_class(res->result()) == http::status_class::successful;
  if (!ok) {
    rec.result = std::format("http {}", res->result_int());
  }
  stats.count(from, dest, down->neighbor,
              {.requests = 1, .bytes = pipe.relayed, .errors = ok ? 0U : 1U});
  const bool down_keep = res->keep_alive();
  const bool keep = req.keep_alive() && parser.is_done();
  res->keep_alive(keep);
  beast::get_lowest_layer(up).expires_after(kIdleTimeout);
  auto [wec, wn] = co_await http::async_write(up, *res, kTok);
  if (!down_keep) {
    down.reset();
    conn.down = nullptr;
  }
  co_return keep && !wec;
}

// --- RelayServer --------------------------------------------------------------------

RelayServer::RelayServer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

RelayServer::~RelayServer() {
  stop();
  wait();
}

Result<std::unique_ptr<RelayServer>> RelayServer::create(const EdgeConfig& cfg,
                                                         std::shared_ptr<ChunkPool> pool,
                                                         Router& router, AuditLog& audit,
                                                         EdgeStats& stats,
                                                         logging::TechLog& tlog) {
  auto impl = std::make_unique<Impl>(cfg, std::move(pool), router, audit, stats, tlog);
  CFD_TRYV(impl->init());
  return std::unique_ptr<RelayServer>(new RelayServer(std::move(impl)));
}

Result<void> RelayServer::start() {
  auto& im = *impl_;
  {
    const std::scoped_lock lock(im.mu);
    if (im.started || im.stopping) {
      return std::unexpected(Error::make(ErrCode::internal, "relay already started or stopped"));
    }
    im.started = true;
  }
  boost::system::error_code ec;
  const auto addr = asio::ip::make_address(im.cfg.listener.bind, ec);
  if (ec) {
    return std::unexpected(Error::make(
        ErrCode::validation, std::format("listener.bind '{}': {}", im.cfg.listener.bind,
                                         ec.message())));
  }
  const tcp::endpoint ep{addr, im.cfg.listener.port};
  im.acceptor.emplace(im.ioc);
  im.acceptor->open(ep.protocol(), ec);
  if (!ec) {
    im.acceptor->set_option(asio::socket_base::reuse_address(true), ec);
    im.acceptor->bind(ep, ec);
  }
  if (!ec) {
    im.acceptor->listen(asio::socket_base::max_listen_connections, ec);
  }
  if (ec) {
    return std::unexpected(Error::make(
        ErrCode::io, std::format("listen on {}:{}: {}", im.cfg.listener.bind,
                                 im.cfg.listener.port, ec.message())));
  }
  im.bound_port = im.acceptor->local_endpoint().port();
  asio::co_spawn(im.acceptor->get_executor(), im.accept_loop(), asio::detached);
  const auto n = im.cfg.listener.threads != 0 ? im.cfg.listener.threads
                                              : std::max(1U, std::thread::hardware_concurrency());
  for (std::uint32_t i = 0; i < n; ++i) {
    im.threads.emplace_back([&im] {
      for (;;) {
        try {
          im.ioc.run();
          return;
        } catch (const std::exception& e) {
          im.tlog.error(kTag, "worker: {}", e.what());
        }
      }
    });
  }
  return {};
}

void RelayServer::stop() {
  impl_->stop();
}

void RelayServer::wait() {
  for (auto& t : impl_->threads) {
    if (t.joinable()) {
      t.join();
    }
  }
}

std::uint16_t RelayServer::port() const {
  return impl_->bound_port;
}

}  // namespace confide::edge
