#include "edge/config.hpp"

#include <gtest/gtest.h>

#include <string>

using confide::common::ErrCode;
using confide::edge::parse_config;

namespace {

constexpr std::string_view kBase = R"(
name = "edge1"
[tls]
cert = "tls/edge1.pem"
key = "tls/edge1.key"
[[neighbor]]
name = "siteA"
host = "sitea.org1.test"
ca = "trust/org1-ca.pem"
send_to = ["siteB"]
[[neighbor]]
name = "siteB"
host = "siteb.org2.test"
ca = "trust/org2-ca.pem"
cert_name = "siteb.example"
send_to = ["siteA"]
[[route]]
destination = "siteB"
next = ["siteB"]
[[route]]
destination = "siteA"
next = ["siteA"]
)";

std::string with(std::string_view extra) {
  return std::string{kBase} + std::string{extra};
}

void expect_invalid(const std::string& toml, std::string_view part) {
  auto c = parse_config(toml);
  ASSERT_FALSE(c) << toml;
  EXPECT_EQ(c.error().code, ErrCode::validation);
  EXPECT_NE(c.error().detail.find(part), std::string::npos) << c.error().detail;
}

bool warned(const confide::edge::EdgeConfig& c, std::string_view part) {
  for (const auto& w : c.warnings) {
    if (w.contains(part)) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST(EdgeConfig, AppendixA4LoadsWithDefaults) {
  auto c = parse_config(kBase, "/etc/confide-edge");
  ASSERT_TRUE(c) << c.error().detail;
  EXPECT_EQ(c->name, "edge1");
  EXPECT_EQ(c->listener.port, 8443);
  EXPECT_EQ(c->tls.cert, "/etc/confide-edge/tls/edge1.pem");
  EXPECT_EQ(c->management.bind, "127.0.0.1");
  EXPECT_EQ(c->management.port, 9090);
  EXPECT_EQ(c->buffer.max_bytes, 2ULL << 30);
  EXPECT_EQ(c->buffer.chunk_bytes, 1ULL << 20);
  EXPECT_EQ(c->max_hops, 4U);
  ASSERT_EQ(c->neighbors.size(), 2U);
  EXPECT_EQ(c->neighbors[0].cert_name, "sitea.org1.test");  // default host
  EXPECT_EQ(c->neighbors[1].cert_name, "siteb.example");
  EXPECT_EQ(c->neighbors[1].ca, "/etc/confide-edge/trust/org2-ca.pem");
  EXPECT_TRUE(c->warnings.empty());
}

TEST(EdgeConfig, SizesAndManagementBind) {
  auto c = parse_config(with(R"(
[buffer]
max_bytes = "256MiB"
per_conn_bytes = "64MiB"
chunk_bytes = "256KiB"
[management]
bind = "127.0.0.1:9191"
)"));
  ASSERT_TRUE(c) << c.error().detail;
  EXPECT_EQ(c->buffer.max_bytes, 256ULL << 20);
  EXPECT_EQ(c->buffer.chunk_bytes, 256ULL << 10);
  EXPECT_EQ(c->management.bind, "127.0.0.1");
  EXPECT_EQ(c->management.port, 9191);
}

TEST(EdgeConfig, SendToStar) {
  auto c = parse_config(with(R"(
[[neighbor]]
name = "core"
host = "core.test"
ca = "trust/core.pem"
send_to = ["*"]
)"));
  ASSERT_TRUE(c) << c.error().detail;
  EXPECT_TRUE(c->find_neighbor("core")->send_any);
  EXPECT_TRUE(warned(*c, "send_to = [\"*\"]"));
  expect_invalid(with(R"(
[[neighbor]]
name = "core"
host = "core.test"
ca = "trust/core.pem"
send_to = ["*", "siteA"]
)"),
                 "must be the only entry");
}

TEST(EdgeConfig, WarnsAboutSendToWithoutRoute) {
  auto c = parse_config(with(R"(
[[neighbor]]
name = "siteC"
host = "c.test"
ca = "trust/c.pem"
send_to = ["siteZ"]
)"));
  ASSERT_TRUE(c) << c.error().detail;
  EXPECT_TRUE(warned(*c, "no route leads there"));
}

TEST(EdgeConfig, BufferBudgetIsChecked) {
  expect_invalid(with(R"(
[buffer]
max_bytes = "16MiB"
chunk_bytes = "1MiB"
min_stream_chunks = 2
max_streams = 64
)"),
                 "more than max_bytes");
  expect_invalid(with("[buffer]\nlow_mark = 0.9\nhigh_mark = 0.8\n"), "low_mark < high_mark");
  expect_invalid(with("[buffer]\nack = \"buffered\"\n"), "only \"end_to_end\"");
}

TEST(EdgeConfig, WarnsWhenDrainOutlastsTheSender) {
  auto c = parse_config(with("[buffer]\nmax_drain_s = 280\nsender_io_timeout_s = 300\n"));
  ASSERT_TRUE(c) << c.error().detail;
  EXPECT_TRUE(warned(*c, "not clearly below"));
}

TEST(EdgeConfig, ManagementTokenOffLoopback) {
  expect_invalid(with("[management]\nbind = \"0.0.0.0:9090\"\n"), "management.token is required");
  auto c = parse_config(with(
      "[management]\nbind = \"0.0.0.0:9090\"\ntoken = \"0123456789abcdef0123\"\n"));
  ASSERT_TRUE(c) << c.error().detail;
}

TEST(EdgeConfig, Errors) {
  expect_invalid(with("[[route]]\ndestination = \"siteC\"\nnext = [\"nobody\"]\n"),
                 "not a [[neighbor]]");
  expect_invalid(with("[[route]]\ndestination = \"siteB\"\nnext = [\"siteA\"]\n"),
                 "duplicate route");
  expect_invalid(with("[[neighbor]]\nname = \"siteA\"\nhost = \"x\"\nca = \"c\"\n"),
                 "duplicate neighbour");
  expect_invalid(with("[[neighbor]]\nname = \"x\"\nhost = \"sitea.org1.test\"\nca = \"c\"\n"),
                 "used by another neighbour");
  expect_invalid(with("[[neighbor]]\nname = \"x\"\nhost = \"x\"\n"), "ca is required");
  expect_invalid(with("[[neighbor]]\nname = \"edge1\"\nhost = \"x\"\nca = \"c\"\n"),
                 "own name");
  expect_invalid(with("[log]\nformat = \"text\"\n"), "only \"json\"");
  expect_invalid(std::string{"name = \"edge1\"\n"}, "tls.cert and tls.key are required");
}

// config/edge.example.toml is what the package installs: it loads, with no
// warning (every key known), and says what its comments say.
TEST(EdgeConfig, ExampleConfigLoads) {
  auto cfg = confide::edge::load_config(CONFIDE_EDGE_EXAMPLE_CONFIG);
  ASSERT_TRUE(cfg) << cfg.error().detail;
  EXPECT_TRUE(cfg->warnings.empty()) << cfg->warnings.front();
  EXPECT_EQ(cfg->name, "edge1");
  EXPECT_EQ(cfg->management.bind, "127.0.0.1");
  EXPECT_EQ(cfg->management.port, 9090);
  EXPECT_EQ(cfg->buffer.max_bytes, 256ULL << 20);
  EXPECT_FALSE(cfg->buffer.allow_unlocked);
  ASSERT_EQ(cfg->neighbors.size(), 2U);
  EXPECT_EQ(cfg->routes.size(), 2U);
}
