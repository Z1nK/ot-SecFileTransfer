#include "api/server.hpp"
#include "api/server/io.hpp"

#include "net/tls_trust.hpp"

#include <memory>
#include <utility>

namespace confide::api {

namespace ssl = asio::ssl;
using common::ErrCode;
using detail::fail;

Result<std::shared_ptr<ssl::context>> make_tls_context(const config::TlsCfg& cfg) {
  return net::make_server_context(cfg.cert_path, cfg.key_path);
}

Result<ServerOptions> ServerOptions::from_config(const config::Config& cfg) {
  ServerOptions options{
      .bind = cfg.rest().bind,
      .port = cfg.rest().port,
      .threads = cfg.rest().threads,
      .blocking_threads = cfg.rest().blocking_threads,
      .request_timeout = std::chrono::milliseconds{cfg.rest().request_timeout_ms},
      .max_upload_bytes = cfg.rest().max_upload_bytes,
      .trusted_proxies = cfg.rest().trusted_proxies,
  };
  if (cfg.tls().enabled) {
    CFD_TRY(tls, make_tls_context(cfg.tls()));
    options.tls = std::move(tls);
  }
  return options;
}

Result<ServerOptions> ServerOptions::peer_from_config(const config::Config& cfg) {
  const auto& listener = cfg.peer_listener();
  if (!listener) {
    return fail(ErrCode::internal, "no [peer_listener] configured");
  }
  std::vector<net::TrustedNeighbor> neighbors;
  for (const auto& e : cfg.edges()) {
    neighbors.push_back({.name = e.name, .ca = e.ca, .cert_name = e.cert_name});
  }
  for (const auto& p : cfg.peers()) {
    if (!p.ca.empty()) {
      neighbors.push_back({.name = p.name, .ca = p.ca, .cert_name = p.cert_name});
    }
  }
  CFD_TRY(trust, net::NeighborTrust::create(std::move(neighbors)));
  CFD_TRY(tls, net::make_server_context(listener->cert_path, listener->key_path));
  CFD_TRYV(trust->require_client_certificates(*tls));
  return ServerOptions{
      .bind = listener->bind,
      .port = listener->port,
      .threads = listener->threads != 0 ? listener->threads : cfg.rest().threads,
      .blocking_threads = cfg.rest().blocking_threads,
      .request_timeout = std::chrono::milliseconds{cfg.rest().request_timeout_ms},
      .max_upload_bytes = cfg.rest().max_upload_bytes,
      .tls = std::move(tls),
      .client_trust = std::move(trust),
  };
}

}  // namespace confide::api
