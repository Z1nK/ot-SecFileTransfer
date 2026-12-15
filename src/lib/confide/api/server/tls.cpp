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

}  // namespace confide::api
