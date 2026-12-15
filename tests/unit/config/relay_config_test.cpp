// [peer_listener], [[edge]] and a peer's via / ca / cert_name.
#include <config/config.hpp>

#include <gtest/gtest.h>

#include <string>
#include <string_view>

using confide::common::ErrCode;
using confide::config::ConfigLoader;

namespace {

constexpr std::string_view kTls = R"(
instance_name = "siteA"
[storage]
root = "/srv/confide"
[tls]
cert = "/etc/confide/tls/users.pem"
key = "/etc/confide/tls/users.key"
)";

constexpr std::string_view kPeerListener = R"(
[peer_listener]
port = 8443
cert = "/etc/confide/tls/peer.pem"
key = "/etc/confide/tls/peer.key"
)";

constexpr std::string_view kEdge = R"(
[[edge]]
name = "edge1"
host = "edge1.org1.test"
ca = "/etc/confide/trust/org1-ca.pem"
)";

constexpr std::string_view kViaPeer = R"(
[[peer]]
name = "siteB"
via = ["edge1"]
token = "out-0123456789abcdef0123456789abcdef"
accept_token = "in-0123456789abcdef0123456789abcdef"
)";

std::string cfg(std::initializer_list<std::string_view> parts) {
  std::string out{kTls};
  for (auto p : parts) {
    out += p;
  }
  return out;
}

void expect_invalid(const std::string& toml, std::string_view detail_part) {
  auto c = ConfigLoader::from_string(toml);
  ASSERT_FALSE(c.has_value()) << toml;
  EXPECT_EQ(c.error().code, ErrCode::validation);
  EXPECT_NE(c.error().detail.find(detail_part), std::string::npos) << c.error().detail;
}

}  // namespace

TEST(RelayConfig, NoneByDefault) {
  auto c = ConfigLoader::from_string(cfg({}));
  ASSERT_TRUE(c) << c.error().detail;
  EXPECT_FALSE(c->peer_listener());
  EXPECT_TRUE(c->edges().empty());
}

TEST(RelayConfig, PeerThroughAnEdge) {
  auto c = ConfigLoader::from_string(cfg({kPeerListener, kEdge, kViaPeer}));
  ASSERT_TRUE(c) << c.error().detail;
  ASSERT_TRUE(c->peer_listener());
  EXPECT_EQ(c->peer_listener()->bind, "0.0.0.0");
  EXPECT_EQ(c->peer_listener()->port, 8443);
  EXPECT_EQ(c->peer_listener()->cert_path, "/etc/confide/tls/peer.pem");

  const auto* e = c->find_edge("edge1");
  ASSERT_NE(e, nullptr);
  EXPECT_EQ(e->port, 8443);
  EXPECT_EQ(e->cert_name, "edge1.org1.test");  // defaults to host
  EXPECT_EQ(e->ca, "/etc/confide/trust/org1-ca.pem");

  const auto* p = c->find_peer("siteB");
  ASSERT_NE(p, nullptr);
  EXPECT_TRUE(p->host.empty());  // not needed through an edge
  EXPECT_EQ(p->via, std::vector<std::string>{"edge1"});
}

TEST(RelayConfig, PeerListenerDefaultsToTheTlsFiles) {
  auto c = ConfigLoader::from_string(cfg({"[peer_listener]\n", kEdge}));
  ASSERT_TRUE(c) << c.error().detail;
  EXPECT_EQ(c->peer_listener()->cert_path, "/etc/confide/tls/users.pem");
  EXPECT_EQ(c->peer_listener()->key_path, "/etc/confide/tls/users.key");
  expect_invalid(cfg({"[peer_listener]\ncert = \"/x.pem\"\n", kEdge}), "both cert and key");
}

TEST(RelayConfig, DirectMtlsPeer) {
  auto c = ConfigLoader::from_string(cfg({kPeerListener, R"(
[[peer]]
name = "siteB"
host = "siteb.org2.test"
port = 8443
ca = "/etc/confide/trust/org2-ca.pem"
token = "out-0123456789abcdef0123456789abcdef"
accept_token = "in-0123456789abcdef0123456789abcdef"
)"}));
  ASSERT_TRUE(c) << c.error().detail;
  EXPECT_EQ(c->find_peer("siteB")->cert_name, "siteb.org2.test");
}

TEST(RelayConfig, Errors) {
  expect_invalid(cfg({kEdge, kViaPeer}), "needs [peer_listener]");
  expect_invalid(cfg({kPeerListener}), "nobody could connect");
  expect_invalid(cfg({kPeerListener, kEdge,
                      R"(
[[peer]]
name = "siteB"
via = ["edge9"]
token = "out-0123456789abcdef0123456789abcdef"
accept_token = "in-0123456789abcdef0123456789abcdef"
)"}),
                 "no [[edge]]");
  expect_invalid(cfg({kPeerListener, kEdge,
                      "[[edge]]\nname = \"edge1\"\nhost = \"x\"\nca = \"/c.pem\"\n"}),
                 "duplicate edge");
  expect_invalid(cfg({kPeerListener, "[[edge]]\nname = \"edge1\"\nhost = \"x\"\n"}),
                 "edge[0].ca is required");
  expect_invalid(cfg({kPeerListener, "[[edge]]\nname = \"siteA\"\nhost = \"x\"\nca = \"/c\"\n"}),
                 "own name");
  expect_invalid(cfg({kPeerListener, kEdge,
                      R"(
[[peer]]
name = "edge1"
host = "x"
token = "out-0123456789abcdef0123456789abcdef"
accept_token = "in-0123456789abcdef0123456789abcdef"
)"}),
                 "both a [[peer]] and an [[edge]]");
  expect_invalid(R"(
instance_name = "siteA"
[storage]
root = "/srv"
[tls]
enabled = false
[peer_listener]
)" + std::string{kEdge},
                 "needs TLS");
}

TEST(RelayConfig, WarnsAboutPeersThatLoseTheirWayIn) {
  auto c = ConfigLoader::from_string(cfg({kPeerListener, kEdge, R"(
[[peer]]
name = "old"
host = "old.example"
token = "out-0123456789abcdef0123456789abcdeX"
accept_token = "in-0123456789abcdef0123456789abcdeX"
)"}));
  ASSERT_TRUE(c) << c.error().detail;
  bool warned = false;
  for (const auto& w : c->warnings()) {
    warned = warned || w.contains("peer 'old' has neither via nor ca");
  }
  EXPECT_TRUE(warned);
}
