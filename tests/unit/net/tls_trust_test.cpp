#include "net/tls_trust.hpp"

#include "test_pki.hpp"

#include <gtest/gtest.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/stream.hpp>

#include <chrono>
#include <filesystem>
#include <optional>
#include <random>
#include <string>

namespace {

namespace asio = boost::asio;
namespace ssl = asio::ssl;
namespace fs = std::filesystem;
using asio::ip::tcp;
using confide::common::ErrCode;
using confide::net::NeighborTrust;
using confide::net::PeerIdentity;
using confide::net::TrustedNeighbor;
using confide::test::CertFiles;
using confide::test::TestPki;

class TlsTrustTest : public ::testing::Test {
protected:
  void SetUp() override {
    dir_ = fs::temp_directory_path()
           / ("confide-tls-" + std::to_string(std::random_device{}()));
    fs::create_directories(dir_);
    pki_.emplace(dir_);
    org1_ = pki_->make_ca("org1-ca");
    org2_ = pki_->make_ca("org2-ca");
    edge1_ = pki_->make_cert("edge1", "org1-ca", "edge1.org1.test");
    sitea_ = pki_->make_cert("sitea", "org1-ca", "sitea.org1.test");
    siteb_ = pki_->make_cert("siteb", "org2-ca", "siteb.org2.test");
  }
  void TearDown() override {
    pki_.reset();
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  // edge1's view: siteA from org1, siteB from org2.
  std::shared_ptr<const NeighborTrust> edge_trust() {
    auto trust = NeighborTrust::create({
        {.name = "siteA", .ca = org1_.cert, .cert_name = "sitea.org1.test"},
        {.name = "siteB", .ca = org2_.cert, .cert_name = "siteb.org2.test"},
    });
    EXPECT_TRUE(trust) << trust.error().detail;
    return *trust;
  }

  struct Outcome {
    boost::system::error_code server_ec;  // handshake as the server saw it
    std::optional<confide::common::Result<PeerIdentity>> id;  // set if the handshake passed
  };

  // edge1 serves with `trust`; the client presents `client` (or nothing).
  Outcome connect(const NeighborTrust& trust, const std::optional<CertFiles>& client) {
    auto server_ctx = confide::net::make_server_context(edge1_.cert, edge1_.key);
    EXPECT_TRUE(server_ctx);
    EXPECT_TRUE(trust.require_client_certificates(**server_ctx));
    auto client_ctx = confide::net::make_client_context(
        org1_.cert, client ? std::optional{client->cert} : std::nullopt,
        client ? std::optional{client->key} : std::nullopt);
    EXPECT_TRUE(client_ctx) << client_ctx.error().detail;

    asio::io_context io;
    tcp::acceptor acceptor(io, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
    ssl::stream<tcp::socket> server(io, **server_ctx);
    ssl::stream<tcp::socket> peer(io, **client_ctx);
    Outcome out;
    acceptor.async_accept(server.next_layer(), [&](boost::system::error_code ec) {
      ASSERT_FALSE(ec);
      server.async_handshake(ssl::stream_base::server, [&](boost::system::error_code hec) {
        out.server_ec = hec;
        if (!hec) {
          out.id = trust.identify(server.native_handle());
        }
        server.next_layer().close();
      });
    });
    peer.next_layer().async_connect(acceptor.local_endpoint(), [&](boost::system::error_code ec) {
      ASSERT_FALSE(ec);
      peer.async_handshake(ssl::stream_base::client, [](boost::system::error_code) {});
    });
    io.run_for(std::chrono::seconds{10});
    return out;
  }

  fs::path dir_;
  std::optional<TestPki> pki_;
  CertFiles org1_, org2_, edge1_, sitea_, siteb_;
};

TEST_F(TlsTrustTest, IdentifiesANeighbourByNameAndItsOwnCa) {
  auto trust = edge_trust();
  auto a = connect(*trust, sitea_);
  ASSERT_FALSE(a.server_ec) << a.server_ec.message();
  ASSERT_TRUE(a.id && *a.id) << a.id->error().detail;
  EXPECT_EQ((*a.id)->neighbor, "siteA");

  auto b = connect(*trust, siteb_);
  ASSERT_TRUE(b.id && *b.id);
  EXPECT_EQ((*b.id)->neighbor, "siteB");
}

// §5.3 rule 3: org2 may sign siteB, not a certificate that says siteA.
TEST_F(TlsTrustTest, AnotherNeighboursCaCannotIssueThisName) {
  auto forged = pki_->make_cert("forged", "org2-ca", "sitea.org1.test");
  auto trust = edge_trust();
  auto out = connect(*trust, forged);
  ASSERT_FALSE(out.server_ec);  // org2 is trusted for the handshake...
  ASSERT_TRUE(out.id);
  ASSERT_FALSE(*out.id);  // ...but not for siteA
  EXPECT_EQ(out.id->error().code, ErrCode::auth);
  EXPECT_NE(out.id->error().detail.find("siteA"), std::string::npos);
}

TEST_F(TlsTrustTest, UnconfiguredNameIsRefused) {
  auto laptop = pki_->make_cert("laptop", "org1-ca", "laptop42.org1.test");
  auto trust = edge_trust();
  auto out = connect(*trust, laptop);
  ASSERT_TRUE(out.id);
  ASSERT_FALSE(*out.id);
  EXPECT_NE(out.id->error().detail.find("laptop42.org1.test"), std::string::npos);
}

TEST_F(TlsTrustTest, NoClientCertificateFailsTheHandshake) {
  auto trust = edge_trust();
  auto out = connect(*trust, std::nullopt);
  EXPECT_TRUE(out.server_ec);
  EXPECT_FALSE(out.id);
}

TEST_F(TlsTrustTest, UnknownCaFailsTheHandshake) {
  pki_->make_ca("org3-ca");
  auto stranger = pki_->make_cert("stranger", "org3-ca", "sitea.org1.test");
  auto trust = edge_trust();
  EXPECT_TRUE(connect(*trust, stranger).server_ec);
}

// A user-port certificate (serverAuth only) is no client certificate.
TEST_F(TlsTrustTest, CertificateWithoutClientAuthFailsTheHandshake) {
  auto users = pki_->make_cert("sitea-users", "org1-ca", "sitea.org1.test", "serverAuth");
  auto trust = edge_trust();
  EXPECT_TRUE(connect(*trust, users).server_ec);
}

TEST_F(TlsTrustTest, SubCaAsTrustAnchor) {
  auto sub = pki_->make_sub_ca("org1-confide", "org1-ca");
  auto leaf = pki_->make_cert("sitea-sub", "org1-confide", "sitea.org1.test");
  auto trust = NeighborTrust::create({{.name = "siteA", .ca = sub.cert,
                                       .cert_name = "sitea.org1.test"}});
  ASSERT_TRUE(trust);
  auto ok = connect(**trust, leaf);
  ASSERT_TRUE(ok.id && *ok.id) << (ok.id ? ok.id->error().detail : ok.server_ec.message());
  // Signed by the org root directly, not by the sub-CA: refused.
  EXPECT_TRUE(connect(**trust, sitea_).server_ec);
}

TEST_F(TlsTrustTest, PinnedSelfSignedCertificate) {
  auto self = pki_->make_self_signed("sitea-self", "sitea.org1.test");
  auto trust = NeighborTrust::create({{.name = "siteA", .ca = self.cert,
                                       .cert_name = "sitea.org1.test"}});
  ASSERT_TRUE(trust);
  auto out = connect(**trust, self);
  ASSERT_TRUE(out.id && *out.id) << (out.id ? out.id->error().detail : out.server_ec.message());
}

TEST_F(TlsTrustTest, CreateValidates) {
  using L = std::vector<TrustedNeighbor>;
  EXPECT_FALSE(NeighborTrust::create(L{}));
  auto dup = NeighborTrust::create(L{{.name = "a", .ca = org1_.cert, .cert_name = "x.test"},
                                     {.name = "b", .ca = org2_.cert, .cert_name = "x.test"}});
  ASSERT_FALSE(dup);
  EXPECT_EQ(dup.error().code, ErrCode::validation);
  auto missing = NeighborTrust::create(
      L{{.name = "a", .ca = dir_ / "nope.pem", .cert_name = "x.test"}});
  ASSERT_FALSE(missing);
  EXPECT_EQ(missing.error().code, ErrCode::io);
  auto key_as_ca = NeighborTrust::create(L{{.name = "a", .ca = org1_.key, .cert_name = "x.test"}});
  EXPECT_FALSE(key_as_ca);
}

TEST_F(TlsTrustTest, ClientContextNeedsCertAndKeyTogether) {
  EXPECT_FALSE(confide::net::make_client_context(org1_.cert, sitea_.cert, std::nullopt));
  auto mismatch = confide::net::make_client_context(org1_.cert, sitea_.cert, siteb_.key);
  ASSERT_FALSE(mismatch);
  EXPECT_EQ(mismatch.error().code, ErrCode::validation);
}

TEST_F(TlsTrustTest, CertificateNotAfter) {
  auto t = confide::net::certificate_not_after(sitea_.cert);
  ASSERT_TRUE(t);
  const auto days = std::chrono::duration_cast<std::chrono::hours>(
                        *t - std::chrono::system_clock::now()).count() / 24;
  EXPECT_GE(days, 29);
  EXPECT_LE(days, 30);
}

}  // namespace
