#pragma once
// TLS contexts and the per-neighbour trust of edge_arch.md §5.3, shared by
// the server's peer listener, the forwarder and confide-edge.
//
// A neighbour is a machine on the other end of one hop (an edge, or a peer
// server), known by a name, the CA that signs its certificate and the DNS
// name that must be in that certificate. Trust is never global: a listener
// accepts certificates from every neighbour's CA so the handshake can
// complete, then identify() checks the presented chain again against only
// the CA of the neighbour whose cert_name the certificate carries. org2's
// CA can therefore not issue a certificate that passes as org1's siteA.
#include "common/error.hpp"

#include <boost/asio/ssl/context.hpp>  // also brings OpenSSL's SSL

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace confide::net {

using common::Result;

struct TrustedNeighbor {
  std::string name;            // e.g. "edge1", "siteA"
  std::filesystem::path ca;    // PEM: org root, sub-CA, or the neighbour's own certificate
  std::string cert_name;       // DNS name (SAN) that must be in its certificate
};

// Who connected, as identify() established it.
struct PeerIdentity {
  std::string neighbor;       // TrustedNeighbor::name
  std::string cert_name;      // the matching name from its certificate
};

class NeighborTrust {
public:
  // Loads every CA. `validation` on an empty list, an empty name or
  // cert_name, two neighbours with the same name or the same cert_name;
  // `io` when a CA file can't be read or holds no certificate.
  static Result<std::shared_ptr<const NeighborTrust>> create(std::vector<TrustedNeighbor> list);

  ~NeighborTrust();
  NeighborTrust(const NeighborTrust&) = delete;
  NeighborTrust& operator=(const NeighborTrust&) = delete;
  NeighborTrust(NeighborTrust&&) = delete;
  NeighborTrust& operator=(NeighborTrust&&) = delete;

  // Server side: asks every client for a certificate, refuses the handshake
  // without one, and trusts every neighbour's CA for the handshake itself.
  Result<void> require_client_certificates(boost::asio::ssl::context& ctx) const;

  // After a completed server-side handshake: which neighbour presented the
  // certificate. `auth` with a detail fit for the security log (subject
  // name, reason) when there is no certificate, its names match no
  // neighbour, or its chain does not end at that neighbour's CA.
  Result<PeerIdentity> identify(SSL* ssl) const;

  const std::vector<TrustedNeighbor>& neighbors() const;

private:
  struct Impl;
  explicit NeighborTrust(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// TLS 1.2+ server context with `cert` (chain) and `key`. `io` if a file
// can't be read, `validation` if the key does not match the certificate.
Result<std::shared_ptr<boost::asio::ssl::context>> make_server_context(
    const std::filesystem::path& cert, const std::filesystem::path& key);

// TLS 1.2+ client context that verifies the server against `ca` (system
// CAs if unset) and, if `cert`/`key` are set, presents them as client
// certificate. Errors as make_server_context; `validation` for the CA.
Result<std::unique_ptr<boost::asio::ssl::context>> make_client_context(
    const std::optional<std::filesystem::path>& ca,
    const std::optional<std::filesystem::path>& cert = std::nullopt,
    const std::optional<std::filesystem::path>& key = std::nullopt);

// Last day of validity of the first certificate in a PEM file; `io` if it
// can't be read. For the expiry warnings and the edge status page.
Result<std::chrono::system_clock::time_point> certificate_not_after(
    const std::filesystem::path& pem);

}  // namespace confide::net
