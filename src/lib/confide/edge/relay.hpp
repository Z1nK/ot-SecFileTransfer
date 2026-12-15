#pragma once
// The relay listener (edge_arch.md §3, §4, §6): accepts mTLS connections
// from neighbours, checks each /internal request (endpoint, relay headers,
// send_to, Via, route), and relays it to the next hop over a second mTLS
// connection: header as received plus this edge's name in X-Confide-Via,
// body streamed through the chunk pool, answer passed back unchanged (E-7).
//
// Acknowledgement is end_to_end: every answer comes from the destination
// (or the next edge). The edge's own answers use the server's error codes
// only: 400 validation, 403 forbidden, 404 notfound, 405, 422
// unknown_destination, 429 throttled, 503 unavailable.
//
// Body flow per request: a reader fills chunks from upstream only while the
// stream is below its cap's high mark and a chunk is free; a writer drains
// them to downstream and measures the drain rate, which sets the cap
// (min(per_conn_bytes, rate x max_drain_s), §6.4). A full buffer only stops
// reading, so TCP slows the sender down. A downstream write that makes no
// progress for stall_s aborts the request with 503.

#include "edge/audit.hpp"
#include "edge/config.hpp"
#include "edge/pool.hpp"
#include "edge/router.hpp"
#include "edge/stats.hpp"
#include "logging/tech_log.hpp"

#include <cstdint>
#include <memory>

namespace confide::edge {

class RelayServer {
public:
  // Builds the TLS contexts (own certificate, per-neighbour CAs). `io` /
  // `validation` if a certificate, key or CA can't be used.
  static Result<std::unique_ptr<RelayServer>> create(const EdgeConfig& cfg,
                                                     std::shared_ptr<ChunkPool> pool,
                                                     Router& router, AuditLog& audit,
                                                     EdgeStats& stats, logging::TechLog& tlog);
  ~RelayServer();  // stop() + wait()
  RelayServer(const RelayServer&) = delete;
  RelayServer& operator=(const RelayServer&) = delete;
  RelayServer(RelayServer&&) = delete;
  RelayServer& operator=(RelayServer&&) = delete;

  // Binds and starts the threads. `io` if the port can't be bound.
  Result<void> start();
  // Closes the listener and every connection; returns at once. Thread-safe.
  void stop();
  // Until every connection and thread is gone.
  void wait();
  // Bound port (listener.port = 0 picks a free one, for tests).
  std::uint16_t port() const;

private:
  struct Impl;
  explicit RelayServer(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace confide::edge
