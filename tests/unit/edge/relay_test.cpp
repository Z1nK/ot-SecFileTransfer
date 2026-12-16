// siteA (HttpClient) -> edge1 (RelayServer) -> siteB (the server's own
// HttpServer with fake /internal handlers), every hop over mTLS with the
// test PKI: org1 signs siteA and edge1, org2 signs siteB.

#include "edge/management.hpp"
#include "edge/relay.hpp"

#include <api/http.hpp>
#include <api/router.hpp>
#include <api/server.hpp>
#include <common/sha256.hpp>
#include <net/http_client.hpp>
#include <net/tls_trust.hpp>
#include <test_pki.hpp>

#include <gtest/gtest.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace asio = boost::asio;
namespace fs = std::filesystem;
namespace http = boost::beast::http;
using namespace std::chrono_literals;
using confide::api::Access;
using confide::api::RequestContext;
using confide::api::Response;
using confide::common::ErrCode;
using confide::common::Error;
using confide::common::Result;
using confide::net::HttpClient;
using confide::net::ServerUrl;
using confide::test::CertFiles;
using confide::test::TestPki;
using confide::transaction::Caller;

constexpr std::string_view kToken = "tok-a-to-b-0123456789abcdef0123";

class Lines final : public confide::logging::ILogSink {
public:
  void write(confide::logging::LogLevel, std::string_view line) override {
    const std::scoped_lock lock(mu_);
    lines_.emplace_back(line);
  }
  bool contains(std::string_view text) const {
    const std::scoped_lock lock(mu_);
    return std::ranges::any_of(lines_, [&](const auto& l) { return l.contains(text); });
  }
  // For lines written after the answer went out, such as the audit line
  // at the end of a connection.
  bool eventually_contains(std::string_view text) const {
    for (int i = 0; i < 500; ++i) {
      if (contains(text)) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return false;
  }
  std::string dump() const {
    const std::scoped_lock lock(mu_);
    std::string out;
    for (const auto& l : lines_) {
      out += l;
      out += '\n';
    }
    return out;
  }

private:
  mutable std::mutex mu_;
  std::vector<std::string> lines_;
};

// Forwards to a Lines owned by the test, so the test can read what was logged.
class LinesRef final : public confide::logging::ILogSink {
public:
  explicit LinesRef(Lines& l) : l_(l) {}
  void write(confide::logging::LogLevel lvl, std::string_view line) override { l_.write(lvl, line); }

private:
  Lines& l_;
};

class PeerAuth final : public confide::api::IAuthenticator {
public:
  Result<Caller> authenticate_user(const confide::api::RequestHeader&,
                                   std::string_view) const override {
    return std::unexpected(Error::make(ErrCode::auth, "no users"));
  }
  Result<Caller> authenticate_password(const confide::api::RequestHeader&,
                                       std::string_view) const override {
    return std::unexpected(Error::make(ErrCode::auth, "no users"));
  }
  Result<Caller> authenticate_peer(const confide::api::RequestHeader& req) const override {
    if (req[http::field::authorization] == std::string{"Bearer "} + std::string{kToken}) {
      return Caller{.name = "siteA", .is_peer = true};
    }
    return std::unexpected(Error::make(ErrCode::auth, "bad peer token"));
  }
  Result<confide::api::IssuedToken> issue_token(std::string_view) const override {
    return std::unexpected(Error::make(ErrCode::internal, "unused"));
  }
  void revoke_token(const confide::api::RequestHeader&) const override {}
};

// What siteB saw of one request.
struct Seen {
  std::string method;
  std::string target;
  std::string via;
  std::string dest;
  std::uint64_t size = 0;
  std::string sha256;
};

// Byte i of a test body.
std::byte pattern(std::uint64_t i) {
  return static_cast<std::byte>((i * 31 + 7) & 0xff);
}

std::string pattern_sha(std::uint64_t size) {
  auto sha = confide::common::Sha256::create().value();
  std::vector<std::byte> buf(64 * 1024);
  for (std::uint64_t off = 0; off < size; off += buf.size()) {
    const auto n = std::min<std::uint64_t>(buf.size(), size - off);
    for (std::uint64_t i = 0; i < n; ++i) {
      buf[i] = pattern(off + i);
    }
    EXPECT_TRUE(sha.update(confide::common::ByteSpan{buf.data(), n}));
  }
  return sha.finish().value().to_hex();
}

// A next hop that is down: accepts and closes at once, so the TLS
// handshake fails right away. (A closed port is not reliable: under load,
// a connect to it was seen to succeed and hang.)
class DeadHop {
public:
  DeadHop() {
    // bind(0) may pick a port that outgoing connections of parallel tests
    // use, and listen() then fails: try another.
    for (int attempt = 0;; ++attempt) {
      try {
        acceptor_ = asio::ip::tcp::acceptor{io_, {asio::ip::make_address("127.0.0.1"), 0}};
        break;
      } catch (const boost::system::system_error&) {
        if (attempt == 10) {
          throw;
        }
      }
    }
    port_ = acceptor_.local_endpoint().port();
    accept();
    thread_ = std::thread([this] { io_.run(); });
  }
  ~DeadHop() {
    asio::post(io_, [this] { acceptor_.close(); });
    thread_.join();
  }
  DeadHop(const DeadHop&) = delete;
  DeadHop& operator=(const DeadHop&) = delete;
  DeadHop(DeadHop&&) = delete;
  DeadHop& operator=(DeadHop&&) = delete;

  std::uint16_t port() const { return port_; }

private:
  void accept() {
    acceptor_.async_accept([this](boost::system::error_code ec, asio::ip::tcp::socket s) {
      if (ec) {
        return;  // closed
      }
      s.close();
      accept();
    });
  }

  asio::io_context io_;
  asio::ip::tcp::acceptor acceptor_{io_};
  std::uint16_t port_ = 0;
  std::thread thread_;
};

class EdgeRelayTest : public ::testing::Test {
protected:
  void SetUp() override {
    tlog_.set_level(confide::logging::LogLevel::debug);  // shown on failure
    dir_ = fs::temp_directory_path() / ("confide-edge-" + std::to_string(std::random_device{}()));
    fs::create_directories(dir_);
    pki_.emplace(dir_);
    org1_ = pki_->make_ca("org1-ca");
    org2_ = pki_->make_ca("org2-ca");
    sitea_ = pki_->make_cert("sitea", "org1-ca", "sitea.org1.test");
    edge1_ = pki_->make_cert("edge1", "org1-ca", "edge1.org1.test");
    siteb_ = pki_->make_cert("siteb", "org2-ca", "siteb.org2.test");
    start_site_b();
  }

  void TearDown() override {
    management_.reset();
    relay_.reset();
    site_b_.reset();
    if (HasFailure()) {  // every server stopped: all lines are in
      std::cerr << "--- technical log\n" << tech_lines_.dump() << "--- audit log\n"
                << audit_lines_.dump();
    }
    pki_.reset();
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  // --- siteB ---------------------------------------------------------------

  void record(const RequestContext& ctx, std::uint64_t size = 0, std::string sha = {}) {
    const auto& r = ctx.exchange.request();
    const std::scoped_lock lock(mu_);
    seen_.push_back(Seen{.method = std::string{r.method_string()},
                         .target = std::string{r.target()},
                         .via = std::string{r["X-Confide-Via"]},
                         .dest = std::string{r["X-Confide-Destination"]},
                         .size = size,
                         .sha256 = std::move(sha)});
  }

  std::vector<Seen> seen() {
    const std::scoped_lock lock(mu_);
    return seen_;
  }

  void start_site_b() {
    using confide::api::Route;
    auto add = [&](http::verb v, std::string pattern, confide::api::Handler h) {
      ASSERT_TRUE(router_.add(Route{
          .method = v, .pattern = std::move(pattern), .access = Access::peer, .handler = h}));
    };
    add(http::verb::post, "/internal/transactions",
        [this](RequestContext& ctx) -> asio::awaitable<void> {
          auto body = co_await ctx.exchange.read_body_string(64 * 1024);
          record(ctx, body ? body->size() : 0);
          co_await ctx.exchange.send(Response::json(http::status::created, R"({"id":"t1"})"));
        });
    add(http::verb::get, "/internal/transactions/{id}",
        [this](RequestContext& ctx) -> asio::awaitable<void> {
          record(ctx);
          co_await ctx.exchange.send(Response::json(http::status::ok, R"({"state":"open"})"));
        });
    add(http::verb::post, "/internal/transactions/{id}/commit",
        [this](RequestContext& ctx) -> asio::awaitable<void> {
          record(ctx);
          co_await ctx.exchange.send(
              Response::error(Error::make(ErrCode::integrity, "a.txt: checksum mismatch")));
        });
    add(http::verb::put, "/internal/transactions/{id}/files/{path*}",
        [this](RequestContext& ctx) -> asio::awaitable<void> {
          auto sha = confide::common::Sha256::create().value();
          std::vector<std::byte> buf(64 * 1024);
          std::uint64_t total = 0;
          asio::steady_timer timer(co_await asio::this_coro::executor);
          for (;;) {
            auto n = co_await ctx.exchange.read_body(buf);
            if (!n) {
              co_return;  // connection gone
            }
            if (*n == 0) {
              break;
            }
            (void)sha.update(confide::common::ByteSpan{buf.data(), *n});
            total += *n;
            if (slow_per_read_.count() > 0) {
              timer.expires_after(slow_per_read_);
              co_await timer.async_wait(asio::use_awaitable);
            }
            if (stall_after_first_read_.count() > 0 && total == *n) {
              timer.expires_after(stall_after_first_read_);
              co_await timer.async_wait(asio::use_awaitable);
            }
          }
          auto hex = sha.finish().value().to_hex();
          record(ctx, total, hex);
          co_await ctx.exchange.send(Response::json(
              http::status::created, boost::json::serialize(boost::json::object{
                                         {"size", total}, {"sha256", hex}})));
        });

    auto trust = confide::net::NeighborTrust::create(
        {{.name = "edge1", .ca = org1_.cert, .cert_name = "edge1.org1.test"}});
    ASSERT_TRUE(trust);
    auto tls = confide::net::make_server_context(siteb_.cert, siteb_.key);
    ASSERT_TRUE(tls);
    ASSERT_TRUE((*trust)->require_client_certificates(**tls));
    site_b_ = std::make_unique<confide::api::HttpServer>(
        confide::api::ServerOptions{.bind = "127.0.0.1", .port = 0, .threads = 2, .tls = *tls,
                                    .client_trust = *trust},
        router_, auth_, tlog_);
    ASSERT_TRUE(site_b_->start());
  }

  // --- edge1 ---------------------------------------------------------------

  struct EdgeOptions {
    std::string next = R"("siteB")";
    std::string send_to = R"("siteB")";
    std::uint32_t stall_s = 30;
    std::string per_conn = "1MiB";
  };

  void start_edge() { start_edge(EdgeOptions{}); }

  void start_edge(const EdgeOptions& o) {
    const auto toml = std::format(R"(
name = "edge1"
[listener]
bind = "127.0.0.1"
threads = 2
[tls]
cert = "{}"
key = "{}"
[management]
bind = "127.0.0.1"
[buffer]
max_bytes = "4MiB"
per_conn_bytes = "{}"
chunk_bytes = "64KiB"
min_stream_chunks = 2
max_streams = 8
initial_conn_bytes = "256KiB"
stall_s = {}
sender_io_timeout_s = 60
allow_unlocked = true
[[neighbor]]
name = "siteA"
ca = "{}"
cert_name = "sitea.org1.test"
send_to = [{}]
[[neighbor]]
name = "siteB"
host = "127.0.0.1"
port = {}
ca = "{}"
cert_name = "siteb.org2.test"
[[neighbor]]
name = "dead"
host = "127.0.0.1"
port = {}
ca = "{}"
cert_name = "dead.org2.test"
[[route]]
destination = "siteB"
next = [{}]
)",
                                  edge1_.cert.string(), edge1_.key.string(), o.per_conn,
                                  o.stall_s, org1_.cert.string(), o.send_to, site_b_->port(),
                                  org2_.cert.string(), dead_.port(), org2_.cert.string(), o.next);
    auto cfg = confide::edge::parse_config(toml);
    ASSERT_TRUE(cfg) << cfg.error().detail;
    cfg_ = std::move(*cfg);
    cfg_.listener.port = 0;
    cfg_.management.port = 0;
    cfg_.management.token = "status-token-0123456789";
    auto pool = confide::edge::ChunkPool::create({.max_bytes = cfg_.buffer.max_bytes,
                                                  .chunk_bytes = cfg_.buffer.chunk_bytes,
                                                  .min_stream_chunks = cfg_.buffer.min_stream_chunks,
                                                  .max_streams = cfg_.buffer.max_streams,
                                                  .lock = false});
    ASSERT_TRUE(pool);
    pool_ = *pool;
    router_edge_.emplace(cfg_);
    audit_.emplace(std::make_unique<LinesRef>(audit_lines_), false);
    auto relay = confide::edge::RelayServer::create(cfg_, pool_, *router_edge_, *audit_, stats_,
                                                    tlog_);
    ASSERT_TRUE(relay) << relay.error().detail;
    relay_ = std::move(*relay);
    ASSERT_TRUE(relay_->start());
    auto mgmt = confide::edge::ManagementServer::create(cfg_, pool_, *router_edge_, stats_,
                                                        *audit_, tlog_, "test");
    ASSERT_TRUE(mgmt);
    management_ = std::move(*mgmt);
    ASSERT_TRUE(management_->start());
  }

  // --- siteA ---------------------------------------------------------------

  HttpClient client(std::string dest = "siteB",
                    std::vector<std::pair<std::string, std::string>> extra = {},
                    std::optional<CertFiles> cert = std::nullopt, bool relay_header = true) {
    const auto c = cert.value_or(sitea_);
    std::vector<std::pair<std::string, std::string>> headers{{"X-Confide-Destination", dest}};
    if (relay_header) {
      headers.emplace_back("X-Confide-Relay", "1");
    }
    headers.insert(headers.end(), extra.begin(), extra.end());
    auto h = HttpClient::create(
        ServerUrl{.tls = true, .host = "127.0.0.1", .port = std::to_string(relay_->port())},
        {.ca_file = org1_.cert,
         .io_timeout = 20s,
         .client_cert = c.cert,
         .client_key = c.key,
         .server_name = "edge1.org1.test",
         .extra_headers = std::move(headers)});
    EXPECT_TRUE(h) << h.error().detail;
    h->set_token(kToken);
    return std::move(*h);
  }

  static Result<std::string> put(HttpClient& c, std::uint64_t size) {
    auto sha = confide::common::Sha256Digest::from_hex(pattern_sha(size)).value();
    std::uint64_t pos = 0;
    return c.upload("/internal/transactions/t1/files/dir/a.bin",
                    confide::net::BodySource{
                        .size = size,
                        .read = [&pos, size](std::span<std::byte> buf) -> Result<std::size_t> {
                          const auto n = std::min<std::uint64_t>(buf.size(), size - pos);
                          for (std::uint64_t i = 0; i < n; ++i) {
                            buf[i] = pattern(pos + i);
                          }
                          pos += n;
                          return static_cast<std::size_t>(n);
                        }},
                    confide::net::UploadRange{.sha256 = sha, .length = size, .offset = 0});
  }

  // Every chunk back in the pool within 5 s (the stream was cleaned up).
  bool eventually_freed() const {
    for (int i = 0; i < 500; ++i) {
      const auto st = pool_->stats();
      if (st.free_chunks == st.total_chunks && st.streams == 0) {
        return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

  fs::path dir_;
  DeadHop dead_;
  std::optional<TestPki> pki_;
  CertFiles org1_, org2_, sitea_, edge1_, siteb_;
  Lines tech_lines_;
  Lines audit_lines_;
  confide::logging::TechLog tlog_{std::make_unique<LinesRef>(tech_lines_)};
  PeerAuth auth_;
  confide::api::Router router_;
  std::unique_ptr<confide::api::HttpServer> site_b_;
  std::mutex mu_;
  std::vector<Seen> seen_;
  std::chrono::milliseconds slow_per_read_{0};
  std::chrono::milliseconds stall_after_first_read_{0};

  confide::edge::EdgeConfig cfg_;
  std::shared_ptr<confide::edge::ChunkPool> pool_;
  std::optional<confide::edge::Router> router_edge_;
  std::optional<confide::edge::AuditLog> audit_;
  confide::edge::EdgeStats stats_;
  std::unique_ptr<confide::edge::RelayServer> relay_;
  std::unique_ptr<confide::edge::ManagementServer> management_;
};

}  // namespace

TEST_F(EdgeRelayTest, RelaysAStreamedPutByteForByte) {
  start_edge();
  auto c = client();
  constexpr std::uint64_t kSize = 5'000'000;
  auto reply = put(c, kSize);
  ASSERT_TRUE(reply) << reply.error().detail;
  EXPECT_NE(reply->find(pattern_sha(kSize)), std::string::npos);  // siteB's answer, as is
  const auto s = seen();
  ASSERT_EQ(s.size(), 1U);
  EXPECT_EQ(s[0].size, kSize);
  EXPECT_EQ(s[0].sha256, pattern_sha(kSize));
  EXPECT_EQ(s[0].via, "edge1");
  EXPECT_EQ(s[0].dest, "siteB");
  EXPECT_EQ(pool_->stats().free_chunks, pool_->stats().total_chunks);  // all back
  EXPECT_TRUE(audit_lines_.eventually_contains(R"("event":"relayed")"));
  EXPECT_TRUE(audit_lines_.contains(R"("tx":"t1")"));
  EXPECT_TRUE(audit_lines_.contains(R"("bytes":5000000)"));
}

TEST_F(EdgeRelayTest, RelaysJsonRequestsAndKeepsTheirAnswers) {
  start_edge();
  auto c = client();
  auto created = c.call(http::verb::post, "/internal/transactions", R"({"id":"t1"})");
  ASSERT_TRUE(created) << created.error().detail;
  EXPECT_EQ(*created, R"({"id":"t1"})");
  auto got = c.call(http::verb::get, "/internal/transactions/t1");
  ASSERT_TRUE(got);
  EXPECT_EQ(*got, R"({"state":"open"})");
}

TEST_F(EdgeRelayTest, ErrorAnswersPassThroughUnchanged) {
  start_edge();
  auto c = client();
  auto res = c.call(http::verb::post, "/internal/transactions/t1/commit");
  ASSERT_FALSE(res);
  EXPECT_EQ(res.error().code, ErrCode::integrity);
  EXPECT_EQ(res.error().detail, "a.txt: checksum mismatch");
}

TEST_F(EdgeRelayTest, SendToRefusesBeforeAnythingCrosses) {
  start_edge({.send_to = R"("siteC")"});
  auto c = client();
  auto res = put(c, 100'000);
  ASSERT_FALSE(res);
  EXPECT_EQ(res.error().code, ErrCode::forbidden);
  EXPECT_TRUE(seen().empty());
  EXPECT_TRUE(audit_lines_.contains(R"("event":"denied")"));
  EXPECT_TRUE(audit_lines_.contains("siteA may not send to siteB through edge1"));
}

TEST_F(EdgeRelayTest, UnroutedDestination) {
  start_edge({.send_to = R"("siteB", "siteC")"});
  auto c = client("siteC");
  auto res = c.call(http::verb::get, "/internal/transactions/t1");
  ASSERT_FALSE(res);
  EXPECT_EQ(res.error().code, ErrCode::unknown_destination);
}

TEST_F(EdgeRelayTest, RoutingLoopIsRefused) {
  start_edge();
  auto c = client("siteB", {{"X-Confide-Via", "edge0, edge1"}});
  auto res = c.call(http::verb::get, "/internal/transactions/t1");
  ASSERT_FALSE(res);
  EXPECT_EQ(res.error().code, ErrCode::unknown_destination);
  EXPECT_NE(res.error().detail.find("routing loop"), std::string::npos);
  EXPECT_TRUE(seen().empty());
}

TEST_F(EdgeRelayTest, RelayHeadersAreRequired) {
  start_edge();
  auto no_relay = client("siteB", {}, std::nullopt, false);
  EXPECT_EQ(no_relay.call(http::verb::get, "/internal/transactions/t1").error().code,
            ErrCode::validation);
  auto no_dest = client("");
  EXPECT_EQ(no_dest.call(http::verb::get, "/internal/transactions/t1").error().code,
            ErrCode::validation);
}

TEST_F(EdgeRelayTest, OnlyTheInternalApi) {
  start_edge();
  auto c = client();
  EXPECT_EQ(c.call(http::verb::get, "/transactions").error().code, ErrCode::notfound);
  EXPECT_EQ(c.call(http::verb::get, "/status").error().code, ErrCode::notfound);
  EXPECT_EQ(c.call(http::verb::delete_, "/internal/transactions/t1").error().code,
            ErrCode::conflict);  // 405, as the server's router answers
}

TEST_F(EdgeRelayTest, FailsOverToTheNextHop) {
  start_edge({.next = R"("dead", "siteB")"});
  auto c = client();
  auto res = c.call(http::verb::get, "/internal/transactions/t1");
  ASSERT_TRUE(res) << res.error().detail;
  EXPECT_TRUE(router_edge_->is_down("dead"));
  EXPECT_TRUE(tech_lines_.contains("next hop dead down"));
}

TEST_F(EdgeRelayTest, EveryHopDownIsUnavailable) {
  start_edge({.next = R"("dead")"});
  auto c = client();
  auto res = c.call(http::verb::get, "/internal/transactions/t1");
  ASSERT_FALSE(res);
  EXPECT_EQ(res.error().code, ErrCode::unavailable);
  // Marked down: the next request is refused at once, still transient.
  EXPECT_EQ(c.call(http::verb::get, "/internal/transactions/t1").error().code,
            ErrCode::unavailable);
}

TEST_F(EdgeRelayTest, ForgedCertificateIsRefusedInTheHandshake) {
  start_edge();
  auto forged = pki_->make_cert("forged", "org2-ca", "sitea.org1.test");
  auto c = client("siteB", {}, forged);
  auto res = c.call(http::verb::get, "/internal/transactions/t1");
  ASSERT_FALSE(res);
  EXPECT_TRUE(seen().empty());
  EXPECT_TRUE(audit_lines_.contains(R"("event":"denied")"));
}

// §6.4: a slow next hop fills the stream's share of the buffer and no more;
// the sender is slowed down by TCP, and everything still arrives.
TEST_F(EdgeRelayTest, SlowNextHopFillsTheBufferButNoMore) {
  slow_per_read_ = 2ms;  // 64 KiB per 2 ms: ~30 MB/s at most
  start_edge({.per_conn = "512KiB"});
  std::atomic<bool> done{false};
  std::atomic<std::uint32_t> max_used{0};
  std::thread sampler([&] {
    while (!done) {
      const auto st = pool_->stats();
      const auto used = st.total_chunks - st.free_chunks;
      std::uint32_t prev = max_used;
      while (used > prev && !max_used.compare_exchange_weak(prev, used)) {
      }
      std::this_thread::sleep_for(1ms);
    }
  });
  auto c = client();
  constexpr std::uint64_t kSize = 8'000'000;
  auto reply = put(c, kSize);
  done = true;
  sampler.join();
  ASSERT_TRUE(reply) << reply.error().detail;
  EXPECT_EQ(seen().at(0).sha256, pattern_sha(kSize));
  // Queue cap (512 KiB = 8 chunks) + the chunk being read + the one being written.
  EXPECT_GT(max_used.load(), 0U);
  EXPECT_LE(max_used.load(), 8U + 2U);
}

TEST_F(EdgeRelayTest, StalledNextHopEndsWith503) {
  stall_after_first_read_ = 6s;
  start_edge({.stall_s = 1});
  auto c = client();
  const auto t0 = std::chrono::steady_clock::now();
  auto res = put(c, 64'000'000);  // more than every socket buffer on the way
  ASSERT_FALSE(res);
  EXPECT_EQ(res.error().code, ErrCode::unavailable);
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 6s);
  EXPECT_TRUE(eventually_freed());
}

TEST_F(EdgeRelayTest, StatusPageNeedsItsToken) {
  start_edge();
  auto c = client();
  ASSERT_TRUE(put(c, 300'000));
  auto status = HttpClient::create(
      ServerUrl{.tls = false, .host = "127.0.0.1", .port = std::to_string(management_->port())},
      {.io_timeout = 5s});
  ASSERT_TRUE(status);
  EXPECT_EQ(status->call(http::verb::get, "/status").error().code, ErrCode::auth);
  status->set_token("status-token-0123456789");
  auto body = status->call(http::verb::get, "/status");
  ASSERT_TRUE(body) << body.error().detail;
  const auto j = boost::json::parse(*body).as_object();
  EXPECT_EQ(j.at("name").as_string(), "edge1");
  EXPECT_EQ(j.at("pool").at("chunk_bytes").as_int64(), 64 * 1024);
  EXPECT_FALSE(j.at("pool").at("locked").as_bool());
  EXPECT_TRUE(j.contains("certificate_expires"));
  bool found = false;
  for (const auto& n : j.at("neighbors").as_array()) {
    if (n.at("name") == "siteB") {
      found = true;
      EXPECT_EQ(n.at("as_next_hop").at("bytes").as_int64(), 300'000);
    }
  }
  EXPECT_TRUE(found);
}
