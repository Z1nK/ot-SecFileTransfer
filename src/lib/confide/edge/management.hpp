#pragma once
// The management listener (edge_arch.md §10.1): GET /status as JSON, on its
// own address (default 127.0.0.1:9090), never on the relay port, so the
// relay stays identical to a server's /internal API (E-7). Plain HTTP;
// Bearer [management] token when one is set.
//
// Its thread also runs the periodic jobs: denial summaries (AuditLog::flush)
// every minute, certificate expiry warnings at start and once a day.

#include "edge/audit.hpp"
#include "edge/config.hpp"
#include "edge/pool.hpp"
#include "edge/router.hpp"
#include "edge/stats.hpp"
#include "logging/tech_log.hpp"

#include <chrono>
#include <memory>
#include <string>

namespace confide::edge {

// A certificate the edge depends on, and when it expires.
struct CertExpiry {
  std::string what;  // "own certificate", "CA of siteA"
  std::filesystem::path path;
  std::chrono::system_clock::time_point not_after;
};

// Reads every certificate's expiry; warns for those due within 30 days
// (or expired). Unreadable files are logged, not fatal.
std::vector<CertExpiry> check_certificates(const EdgeConfig& cfg, logging::TechLog& tlog);

class ManagementServer {
public:
  static Result<std::unique_ptr<ManagementServer>> create(const EdgeConfig& cfg,
                                                          std::shared_ptr<ChunkPool> pool,
                                                          const Router& router,
                                                          const EdgeStats& stats,
                                                          AuditLog& audit, logging::TechLog& tlog,
                                                          std::string version);
  ~ManagementServer();
  ManagementServer(const ManagementServer&) = delete;
  ManagementServer& operator=(const ManagementServer&) = delete;
  ManagementServer(ManagementServer&&) = delete;
  ManagementServer& operator=(ManagementServer&&) = delete;

  // Binds (unless management is disabled) and starts the periodic jobs.
  Result<void> start();
  void stop();
  void wait();
  std::uint16_t port() const;

  // The JSON GET /status answers.
  std::string status_json() const;

private:
  struct Impl;
  explicit ManagementServer(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace confide::edge
