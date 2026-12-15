#include "edge/management.hpp"

#include "common/time.hpp"
#include "net/tls_trust.hpp"
#include "net/wire.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <openssl/crypto.h>

#include <format>
#include <optional>
#include <thread>

namespace confide::edge {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace json = boost::json;
using tcp = asio::ip::tcp;
using common::ErrCode;
using common::Error;

namespace {

constexpr auto kTok = asio::as_tuple(asio::use_awaitable);
constexpr std::string_view kTag = "management";
constexpr auto kExpiryWarning = std::chrono::days{30};

std::string iso(std::chrono::system_clock::time_point t) {
  return common::format_iso8601(std::chrono::floor<std::chrono::seconds>(t));
}

json::object counters(const Counters& c) {
  return json::object{
      {"requests", c.requests}, {"bytes", c.bytes}, {"errors", c.errors}, {"denied", c.denied}};
}

bool token_ok(std::string_view header, const std::string& token) {
  constexpr std::string_view kBearer = "Bearer ";
  if (!header.starts_with(kBearer)) {
    return false;
  }
  header.remove_prefix(kBearer.size());
  return header.size() == token.size()
         && CRYPTO_memcmp(header.data(), token.data(), token.size()) == 0;
}

}  // namespace

std::vector<CertExpiry> check_certificates(const EdgeConfig& cfg, logging::TechLog& tlog) {
  std::vector<std::pair<std::string, std::filesystem::path>> files{
      {"own certificate", cfg.tls.cert}};
  for (const auto& n : cfg.neighbors) {
    files.emplace_back("CA of " + n.name, n.ca);
  }
  std::vector<CertExpiry> out;
  const auto now = std::chrono::system_clock::now();
  for (const auto& [what, path] : files) {
    auto t = net::certificate_not_after(path);
    if (!t) {
      tlog.warn(kTag, "{} {}: {}", what, path.string(), t.error().detail);
      continue;
    }
    if (*t < now) {
      tlog.error(kTag, "{} {} expired on {}", what, path.string(), iso(*t));
    } else if (*t - now < kExpiryWarning) {
      tlog.warn(kTag, "{} {} expires on {}, in {} day(s)", what, path.string(), iso(*t),
                std::chrono::duration_cast<std::chrono::days>(*t - now).count());
    }
    out.push_back({.what = what, .path = path, .not_after = *t});
  }
  return out;
}

struct ManagementServer::Impl {
  Impl(const EdgeConfig& c, std::shared_ptr<ChunkPool> p, const Router& r, const EdgeStats& s,
       AuditLog& a, logging::TechLog& t, std::string v)
      : cfg(c), pool(std::move(p)), router(r), stats(s), audit(a), tlog(t), version(std::move(v)) {}

  asio::awaitable<void> accept_loop();
  asio::awaitable<void> serve(tcp::socket socket);
  asio::awaitable<void> every(std::chrono::seconds period, std::function<void()> job);
  std::string status() const;

  asio::io_context ioc;
  const EdgeConfig& cfg;
  std::shared_ptr<ChunkPool> pool;
  const Router& router;
  const EdgeStats& stats;
  AuditLog& audit;
  logging::TechLog& tlog;
  std::string version;
  std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
  mutable std::mutex mu;
  std::vector<CertExpiry> certs;  // guarded by mu
  std::optional<tcp::acceptor> acceptor;
  std::uint16_t bound_port = 0;
  std::thread thread;
  bool stopped = false;
};

std::string ManagementServer::Impl::status() const {
  json::object o;
  o["name"] = cfg.name;
  o["version"] = version;
  o["uptime_s"] = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::steady_clock::now() - started)
                      .count();
  const auto p = pool->stats();
  o["pool"] = json::object{
      {"bytes_total", std::uint64_t{p.total_chunks} * p.chunk_bytes},
      {"bytes_used", std::uint64_t{p.total_chunks - p.free_chunks} * p.chunk_bytes},
      {"chunk_bytes", p.chunk_bytes},
      {"chunks_total", p.total_chunks},
      {"chunks_free", p.free_chunks},
      {"streams", p.streams},
      {"max_streams", cfg.buffer.max_streams},
      {"waiting", p.waiting},
      {"locked", p.locked},
  };
  const auto snap = stats.snapshot();
  json::array streams;
  for (const auto& s : snap.streams) {
    streams.push_back(json::object{{"id", s.id},
                                   {"from", s.from},
                                   {"dest", s.dest},
                                   {"next", s.next},
                                   {"queued_bytes", s.queued_bytes},
                                   {"cap_bytes", s.cap_bytes},
                                   {"relayed_bytes", s.relayed_bytes},
                                   {"drain_rate", s.drain_rate}});
  }
  o["streams"] = std::move(streams);

  std::vector<CertExpiry> certs_copy;
  {
    const std::scoped_lock lock(mu);
    certs_copy = certs;
  }
  json::array neighbors;
  for (const auto& n : cfg.neighbors) {
    json::object j{{"name", n.name}, {"down", router.is_down(n.name)}};
    if (!n.host.empty()) {
      j["host"] = n.host;
      j["port"] = n.port;
    }
    json::array send_to;
    if (n.send_any) {
      send_to.emplace_back("*");
    }
    for (const auto& d : n.send_to) {
      send_to.emplace_back(d);
    }
    j["send_to"] = std::move(send_to);
    if (auto it = snap.by_neighbor.find(n.name); it != snap.by_neighbor.end()) {
      j["as_upstream"] = counters(it->second);
    }
    if (auto it = snap.by_next_hop.find(n.name); it != snap.by_next_hop.end()) {
      j["as_next_hop"] = counters(it->second);
    }
    for (const auto& c : certs_copy) {
      if (c.what == "CA of " + n.name) {
        j["ca_expires"] = iso(c.not_after);
      }
    }
    neighbors.push_back(std::move(j));
  }
  o["neighbors"] = std::move(neighbors);
  json::object routes;
  for (const auto& r : cfg.routes) {
    json::object j{{"next", json::value_from(r.next)}};
    if (auto it = snap.by_destination.find(r.destination); it != snap.by_destination.end()) {
      j["counters"] = counters(it->second);
    }
    routes[r.destination] = std::move(j);
  }
  o["routes"] = std::move(routes);
  json::object dests;
  for (const auto& [d, c] : snap.by_destination) {
    dests[d] = counters(c);
  }
  o["destinations"] = std::move(dests);
  o["refused_connections"] = snap.refused_connections;
  for (const auto& c : certs_copy) {
    if (c.what == "own certificate") {
      o["certificate_expires"] = iso(c.not_after);
    }
  }
  return json::serialize(o);
}

asio::awaitable<void> ManagementServer::Impl::serve(tcp::socket socket) {
  beast::tcp_stream stream{std::move(socket)};
  beast::flat_buffer buf;
  http::request<http::string_body> req;
  stream.expires_after(std::chrono::seconds{10});
  auto [ec, n] = co_await http::async_read(stream, buf, req, kTok);
  if (ec) {
    co_return;
  }
  http::response<http::string_body> res{http::status::ok, req.version()};
  res.set(http::field::server, "confide-edge");
  res.set(http::field::content_type, "application/json");
  res.keep_alive(false);
  const auto target = std::string_view{req.target().data(), req.target().size()};
  const auto auth = std::string_view{req[http::field::authorization].data(),
                                     req[http::field::authorization].size()};
  if (target != "/status") {
    res.result(http::status::not_found);
    res.body() = net::error_body(Error::make(ErrCode::notfound, "no such endpoint"));
  } else if (req.method() != http::verb::get) {
    res.result(http::status::method_not_allowed);
    res.body() = net::error_body(Error::make(ErrCode::conflict, "method not allowed"));
  } else if (!cfg.management.token.empty() && !token_ok(auth, cfg.management.token)) {
    res.result(http::status::unauthorized);
    res.set(http::field::www_authenticate, R"(Bearer realm="confide-edge")");
    res.body() = net::error_body(Error::make(ErrCode::auth, "management token required"));
  } else {
    res.body() = status();
  }
  res.prepare_payload();
  co_await http::async_write(stream, res, kTok);
  stream.socket().shutdown(tcp::socket::shutdown_send, ec);
}

// GCC false positive on the structured binding of a co_await result, as in
// api/server/serve.cpp.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
asio::awaitable<void> ManagementServer::Impl::accept_loop() {
  while (acceptor->is_open()) {
    auto [ec, socket] = co_await acceptor->async_accept(kTok);
    if (ec == asio::error::operation_aborted || !acceptor->is_open()) {
      co_return;
    }
    if (!ec) {
      asio::co_spawn(ioc, serve(std::move(socket)), asio::detached);
    }
  }
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

asio::awaitable<void> ManagementServer::Impl::every(std::chrono::seconds period,
                                                    std::function<void()> job) {
  asio::steady_timer timer(ioc);
  for (;;) {
    timer.expires_after(period);
    auto [ec] = co_await timer.async_wait(kTok);
    if (ec) {
      co_return;
    }
    job();
  }
}

ManagementServer::ManagementServer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

ManagementServer::~ManagementServer() {
  stop();
  wait();
}

Result<std::unique_ptr<ManagementServer>> ManagementServer::create(
    const EdgeConfig& cfg, std::shared_ptr<ChunkPool> pool, const Router& router,
    const EdgeStats& stats, AuditLog& audit, logging::TechLog& tlog, std::string version) {
  return std::unique_ptr<ManagementServer>(new ManagementServer(std::make_unique<Impl>(
      cfg, std::move(pool), router, stats, audit, tlog, std::move(version))));
}

Result<void> ManagementServer::start() {
  auto& im = *impl_;
  {
    auto certs = check_certificates(im.cfg, im.tlog);
    const std::scoped_lock lock(im.mu);
    im.certs = std::move(certs);
  }
  if (im.cfg.management.enabled) {
    boost::system::error_code ec;
    const auto addr = asio::ip::make_address(im.cfg.management.bind, ec);
    if (ec) {
      return std::unexpected(Error::make(
          ErrCode::validation,
          std::format("management.bind '{}': {}", im.cfg.management.bind, ec.message())));
    }
    const tcp::endpoint ep{addr, im.cfg.management.port};
    im.acceptor.emplace(im.ioc);
    im.acceptor->open(ep.protocol(), ec);
    if (!ec) {
      im.acceptor->set_option(asio::socket_base::reuse_address(true), ec);
      im.acceptor->bind(ep, ec);
    }
    if (!ec) {
      im.acceptor->listen(16, ec);
    }
    if (ec) {
      return std::unexpected(Error::make(
          ErrCode::io, std::format("management listen on {}:{}: {}", im.cfg.management.bind,
                                   im.cfg.management.port, ec.message())));
    }
    im.bound_port = im.acceptor->local_endpoint().port();
    asio::co_spawn(im.ioc, im.accept_loop(), asio::detached);
  }
  asio::co_spawn(im.ioc, im.every(std::chrono::seconds{60}, [&im] { im.audit.flush(); }),
                 asio::detached);
  asio::co_spawn(im.ioc, im.every(std::chrono::hours{24}, [&im] {
                   auto certs = check_certificates(im.cfg, im.tlog);
                   const std::scoped_lock lock(im.mu);
                   im.certs = std::move(certs);
                 }),
                 asio::detached);
  im.thread = std::thread([&im] { im.ioc.run(); });
  return {};
}

void ManagementServer::stop() {
  auto& im = *impl_;
  if (im.stopped) {
    return;
  }
  im.stopped = true;
  im.ioc.stop();  // timers and requests: nothing to finish gracefully
}

void ManagementServer::wait() {
  if (impl_->thread.joinable()) {
    impl_->thread.join();
  }
}

std::uint16_t ManagementServer::port() const {
  return impl_->bound_port;
}

std::string ManagementServer::status_json() const {
  return impl_->status();
}

}  // namespace confide::edge
