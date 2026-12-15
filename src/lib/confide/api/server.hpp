#pragma once
#include "api/authenticator.hpp"
#include "api/router.hpp"
#include "config/config.hpp"
#include "logging/tech_log.hpp"
#include "net/tls_trust.hpp"

#include <boost/asio/ssl/context.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace confide::api {

struct ServerOptions {
  std::string bind = "0.0.0.0";
  std::uint16_t port = 8080;            // 0 = any free port (tests), see HttpServer::port()
  std::uint32_t threads = 0;            // 0 = hardware_concurrency
  std::uint32_t blocking_threads = 0;   // 0 = 2 * hardware_concurrency, at least 4
  std::chrono::milliseconds request_timeout{30'000};  // idle time while reading or writing
  std::uint64_t max_upload_bytes = 0;   // 0 = no limit
  std::uint32_t max_header_bytes = 16 * 1024;
  // Reverse proxies (IPs or CIDR blocks) whose X-Forwarded-For names the
  // client; see common::client_address(). Empty = header ignored. start()
  // fails with `validation` on a bad entry.
  std::vector<std::string> trusted_proxies{};

  // nullptr = plain HTTP. Shared with nothing else; built by make_tls_context().
  std::shared_ptr<asio::ssl::context> tls{};

  // Peer listener (edge_arch.md §5.2): set together with a `tls` context on
  // which client_trust->require_client_certificates() was called. After
  // each handshake the client certificate must identify a configured
  // neighbour (per-neighbour CA, §5.3), or the connection is closed before
  // any HTTP is read.
  std::shared_ptr<const net::NeighborTrust> client_trust{};

  // bind, port, threads, blocking_threads, timeout, max_upload_bytes and
  // trusted_proxies from [rest]; TLS from
  // [tls] when enabled.
  // `io` if the certificate or key can't be loaded.
  static Result<ServerOptions> from_config(const config::Config& cfg);

  // The [peer_listener] of `cfg`: its bind/port/cert/key, [rest]'s other
  // settings, and client certificates required from the [[edge]] blocks
  // and the [[peer]] blocks with a `ca`. `internal` if there is no
  // [peer_listener]; `io` / `validation` as make_tls_context().
  static Result<ServerOptions> peer_from_config(const config::Config& cfg);
};

// Server-side TLS 1.2+ context from cert_path / key_path (FR-11). `io` if
// a file can't be read, `validation` if the key does not match the cert.
Result<std::shared_ptr<asio::ssl::context>> make_tls_context(const config::TlsCfg& cfg);

// HTTP/1.1 server on Boost.Asio/Beast (Architecture §10): one io_context
// run by a fixed thread pool, one coroutine per connection, keep-alive.
// Blocking work (authentication, file reads and writes) runs on a second
// pool, see offload(), so a slow disk or directory never stalls the network
// threads.
//
// For each request the session reads only the header, matches it in the
// Router, authenticates the caller for the route's Access, and calls the
// handler, which pulls the body through Exchange. Errors before the handler
// runs are answered here: 400 bad request line, 401 (with
// WWW-Authenticate), 404, 405, 413 header too large.
class HttpServer {
public:
  HttpServer(ServerOptions options, const Router& router, const IAuthenticator& auth,
             logging::TechLog& tlog);

  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;
  HttpServer(HttpServer&&) = delete;
  HttpServer& operator=(HttpServer&&) = delete;

  // Calls stop() and wait().
  ~HttpServer();

  // Binds, listens and starts the threads; returns once the server accepts
  // connections. `validation` if bind is neither an IP nor a resolvable host
  // name, `io` if it can't be bound, `internal` if already started or stopped.
  Result<void> start();

  // Stops accepting and closes open connections; requests in progress fail
  // at their next read or write, and unfinished uploads are dropped by
  // storage. Returns at once. Thread-safe, idempotent, callable from a
  // signal handler's strand (main, SIGINT/SIGTERM). The services the
  // handlers use must outlive wait().
  void stop();

  // Blocks until every connection has finished and every server thread has
  // exited. Without stop() it blocks for as long as the server runs. Must
  // not be called from a handler.
  void wait();

  // Port actually bound, useful with ServerOptions::port = 0. 0 before start().
  std::uint16_t port() const noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace confide::api
